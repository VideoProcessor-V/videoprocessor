"""test_lit_front_see_through_cpu.py: Pure-CPU unit + negative-control suite for Literature Items
1 (`front_fixed`), 3 (`fold_detect`), and 3b (`see_through` 4-way drawing).

Runs strictly on CPU (`CUDA_VISIBLE_DEVICES=-1`, ZERO GPU usage).
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["ME_DEV"] = "cpu"

import ast
import math
import re
import sys
import unittest
from typing import Dict, List, Tuple

import torch
import torch.nn.functional as Fn

# Hard CPU-only guard
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from settings import VALID_CARD_FORMS
from stations.lit_front_see_through import (
    CARD_SPECS,
    SEE_THROUGH_ACTIVE_BASE_RULES,
    SEE_THROUGH_MODES,
    SEE_THROUGH_STEPPED_BACK_RULES,
    detect_fold,
    detect_front_fixed,
    detect_see_through,
    draw_see_through,
    draw_see_through_all_modes,
    step_back_strict_rules,
)


# ==============================================================================
# Synthetic Ground-Truth Generators (10-bit BT.709 scale, pure CPU)
# ==============================================================================
def _tex_scene(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    """Rich multi-frequency 3-channel YUV scene texture with Nyquist-clean crisp outlines."""
    y_ch = (
        480.0
        + 95.0 * torch.sin(x * 0.27 + 0.3)
        + 75.0 * torch.cos(y * 0.23 - 0.5)
        + 55.0 * torch.sin((x + y) * 0.37)
        + 85.0 * torch.tanh(2.0 * torch.sin(x * 0.65 + 0.2 * y))
    ).clamp(120.0, 880.0)
    u_ch = (500.0 + 40.0 * torch.cos(x * 0.19)).clamp(120.0, 880.0)
    v_ch = (520.0 + 40.0 * torch.sin(y * 0.21)).clamp(120.0, 880.0)
    return torch.stack([y_ch, u_ch, v_ch], dim=0)


def _tex_veil(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    """Distinct orthogonal-frequency 3-channel YUV veil pattern with crisp Nyquist-clean threads."""
    y_ch = (
        500.0
        + 90.0 * torch.cos(x * 0.49 - 0.8)
        + 85.0 * torch.sin(y * 0.41 + 0.4)
        + 60.0 * torch.cos((x - y) * 0.53)
        + 85.0 * torch.tanh(2.0 * torch.cos(x * 0.72 - 0.25 * y))
    ).clamp(120.0, 880.0)
    u_ch = (530.0 + 35.0 * torch.sin(x * 0.31)).clamp(120.0, 880.0)
    v_ch = (490.0 + 35.0 * torch.cos(y * 0.29)).clamp(120.0, 880.0)
    return torch.stack([y_ch, u_ch, v_ch], dim=0)


def _tex_fence(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    """High-contrast textured fence/post pattern distinct from background & mover."""
    y_ch = (
        220.0 + 55.0 * torch.sin(y * 0.45) + 35.0 * torch.cos(x * 0.55)
    ).clamp(90.0, 420.0)
    u_ch = torch.full_like(y_ch, 430.0)
    v_ch = torch.full_like(y_ch, 590.0)
    return torch.stack([y_ch, u_ch, v_ch], dim=0)


def _tex_mover(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
    """Bright richly textured moving body distinct from both background and fence."""
    y_ch = (
        760.0
        + 75.0 * torch.cos(x * 0.39) * torch.sin(y * 0.35)
        + 45.0 * torch.sin((x - y) * 0.33)
    ).clamp(580.0, 900.0)
    u_ch = (620.0 + 25.0 * torch.sin(x * 0.25)).clamp(500.0, 740.0)
    v_ch = (400.0 + 25.0 * torch.cos(y * 0.25)).clamp(300.0, 500.0)
    return torch.stack([y_ch, u_ch, v_ch], dim=0)


def make_fence_or_wall_sequence(
    *,
    H: int = 48,
    W: int = 80,
    fence_in_front: bool = True,
    bar_width: int = 8,
    v_cam_x: float = 0.0,
    v_m_x: float = 4.0,
    corrupt_occluded_vfwd: bool = False,
    n_frames: int = 4,
    anchor_idx: int = 1,
) -> Dict[str, object]:
    """Generate a 4-frame synthetic fence-in-front OR wall-behind sequence with exact kinematics."""
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32) + 0.5,
        torch.arange(W, dtype=torch.float32) + 0.5,
        indexing="ij",
    )
    bar_cx0 = W * 0.50
    mover_cx0 = bar_cx0  # At anchor frame k (tau=0), mover straddles the bar so both del & acc occur!
    mover_half_w = 18.0
    mover_half_h = 14.0
    mover_cy0 = H * 0.50

    frames: List[torch.Tensor] = []
    bar_masks: List[torch.Tensor] = []
    mover_vis_masks: List[torch.Tensor] = []

    for i in range(n_frames):
        tau = float(i - anchor_idx)
        bg = _tex_scene(xx - v_cam_x * tau, yy)
        bar_cx = bar_cx0 + v_cam_x * tau
        bar_m = (xx - bar_cx).abs() <= (bar_width * 0.5)
        bar_tex = _tex_fence(xx - v_cam_x * tau, yy)

        m_cx = mover_cx0 + v_m_x * tau
        mover_m = ((xx - m_cx).abs() <= mover_half_w) & ((yy - mover_cy0).abs() <= mover_half_h)
        mover_tex = _tex_mover(xx - v_m_x * tau, yy)

        if fence_in_front:
            # Order: bar_tex (L_front_cam) > mover_tex (M) > bg (L_back_cam)
            img = torch.where(mover_m.unsqueeze(0), mover_tex, bg)
            img = torch.where(bar_m.unsqueeze(0), bar_tex, img)
            vis_m = mover_m & (~bar_m)
        else:
            # Order: mover_tex (M) > bar_tex (wall behind M!) == bg (L_back_cam)
            img = torch.where(bar_m.unsqueeze(0), bar_tex, bg)
            img = torch.where(mover_m.unsqueeze(0), mover_tex, img)
            vis_m = mover_m

        frames.append(img)
        bar_masks.append(bar_m)
        mover_vis_masks.append(vis_m)

    # True visible motion fields at anchor frame k (tau = 0)
    vis_k = mover_vis_masks[anchor_idx]
    v_cam_fwd = torch.zeros((2, H, W), dtype=torch.float32)
    v_cam_fwd[0] = v_cam_x
    v_cam_bwd = -v_cam_fwd

    v_fwd = v_cam_fwd.clone()
    v_bwd = v_cam_bwd.clone()
    v_fwd[0] = torch.where(vis_k, torch.full_like(v_fwd[0], v_m_x), v_cam_fwd[0])
    v_bwd[0] = torch.where(vis_k, torch.full_like(v_bwd[0], -v_m_x), v_cam_bwd[0])

    if corrupt_occluded_vfwd and fence_in_front:
        # Simulate a real matcher failing on mover pixels about to vanish behind the fence!
        u_rel = v_m_x - v_cam_x
        bar_left = bar_cx0 - bar_width * 0.5
        about_to_hide = vis_k & (xx >= bar_left - u_rel) & (xx <= bar_left)
        v_fwd[0] = torch.where(about_to_hide, v_cam_fwd[0], v_fwd[0])

    swath_y = (yy - mover_cy0).abs() <= (mover_half_h - 2.0)
    bar_overlap_mask = bar_masks[anchor_idx] & swath_y
    return {
        "frames": frames,
        "v_fwd": v_fwd,
        "v_bwd": v_bwd,
        "v_cam_fwd": v_cam_fwd,
        "v_cam_bwd": v_cam_bwd,
        "fg_mask": vis_k,
        "bar_mask": bar_masks[anchor_idx],
        "bar_overlap_mask": bar_overlap_mask,
    }


def make_see_through_sequence(
    *,
    H: int = 64,
    W: int = 80,
    veil_share: float = 0.5,
    v_scene: Tuple[float, float] = (3.0, 0.0),
    v_veil: Tuple[float, float] = (-3.0, 0.0),
    grain_sigma: float = 3.0,
    n_frames: int = 4,
    anchor_idx: int = 1,
    veil_patch_box: Tuple[int, int, int, int] | None = None,
    fold_bend_amp: float = 0.0,
    seed: int = 42,
) -> Dict[str, object]:
    """Generate a synthetic semi-transparent veil over a moving scene with known exact answer."""
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.float32) + 0.5,
        torch.arange(W, dtype=torch.float32) + 0.5,
        indexing="ij",
    )
    gen = torch.Generator(device="cpu").manual_seed(seed)

    # Spatial veil share map alpha(y, x)
    if veil_patch_box is not None:
        y0, y1, x0, x1 = veil_patch_box
        alpha = torch.zeros((H, W), dtype=torch.float32)
        alpha[y0:y1, x0:x1] = float(veil_share)
    else:
        alpha = torch.full((H, W), float(veil_share), dtype=torch.float32)

    # Optional smooth bending velocity perturbation on the veil (non-folding when small)
    vs_field = torch.zeros((2, H, W), dtype=torch.float32)
    vs_field[0] = v_scene[0]
    vs_field[1] = v_scene[1]
    vv_field = torch.zeros((2, H, W), dtype=torch.float32)
    vv_field[0] = v_veil[0] + fold_bend_amp * torch.sin(2.0 * math.pi * yy / float(H))
    vv_field[1] = v_veil[1]

    def _eval_clean(tau: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        S_t = _tex_scene(xx - vs_field[0] * tau, yy - vs_field[1] * tau)
        V_t = _tex_veil(xx - vv_field[0] * tau, yy - vv_field[1] * tau)
        L1_t = (1.0 - alpha).unsqueeze(0) * S_t
        L2_t = alpha.unsqueeze(0) * V_t
        return L1_t + L2_t, L1_t, L2_t

    frames: List[torch.Tensor] = []
    clean_frames: List[torch.Tensor] = []
    for i in range(n_frames):
        tau = float(i - anchor_idx)
        clean, _, _ = _eval_clean(tau)
        clean_frames.append(clean)
        if grain_sigma > 0.0:
            noise = torch.randn(clean.shape, generator=gen, dtype=torch.float32) * float(grain_sigma)
            frames.append((clean + noise).clamp(64.0, 935.0))
        else:
            frames.append(clean)

    return {
        "frames": frames,
        "clean_frames": clean_frames,
        "v_scene_fwd": vs_field,
        "v_veil_fwd": vv_field,
        "alpha": alpha,
        "eval_gt": _eval_clean,
    }


def _zero_mean_rmse(a: torch.Tensor, b: torch.Tensor) -> float:
    """AC (zero-mean) RMSE for evaluating per-layer reconstruction independent of global DC split."""
    ac_a = a - a.mean(dim=(-2, -1), keepdim=True)
    ac_b = b - b.mean(dim=(-2, -1), keepdim=True)
    return float(torch.sqrt(((ac_a - ac_b) ** 2).mean()).item())


# ==============================================================================
# 1. Card Metadata & AST Zero-Clip-Names / Sizes Lint Tests
# ==============================================================================
class TestCardSpecsAndASTLint(unittest.TestCase):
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

    def test_card_specs_honest_and_valid(self):
        self.assertEqual(set(CARD_SPECS.keys()), {"front_fixed", "fold_detect", "see_through"})
        self.assertEqual(CARD_SPECS["front_fixed"].card_form, "cells")
        self.assertEqual(CARD_SPECS["fold_detect"].card_form, "cells")
        for name, spec in CARD_SPECS.items():
            self.assertIn(spec.card_form, VALID_CARD_FORMS, f"{name} invalid card_form={spec.card_form!r}")
            self.assertTrue(math.isfinite(spec.card_ms_est) and spec.card_ms_est > 0.0, f"{name} bad card_ms_est")
            self.assertTrue(spec.card_ms_basis.strip(), f"{name} empty card_ms_basis")

    def test_zero_clip_names_places_or_sizes_in_production_module(self):
        # Negative control: prove the AST + regex scanner catches all 4 violation classes!
        bad_src = 'import opt6_pieces\nCLIP = "Jockey"\nPLACE = "O05"\nH = 1080\n'
        self.assertGreaterEqual(len(self._scan_source(bad_src, "<synthetic_bad>")), 4)

        prod_path = os.path.join(DJ_ROOT, "stations", "lit_front_see_through.py")
        with open(prod_path, "r", encoding="utf-8") as fh:
            src = fh.read()
        viols = self._scan_source(src, "stations/lit_front_see_through.py")
        self.assertEqual(viols, [], "AST/regex lint violations:\n" + "\n".join(viols))

    def test_zero_stray_cache_or_pyc_files_created_for_module(self):
        # Because tests run with python -B, no __pycache__ .pyc should be written for our module.
        pyc_dir = os.path.join(DJ_ROOT, "stations", "__pycache__")
        if os.path.isdir(pyc_dir):
            stray = [f for f in os.listdir(pyc_dir) if "lit_front_see_through" in f]
            self.assertEqual(stray, [], f"Stray bytecode files found: {stray}")


# ==============================================================================
# 2. Item 1 — `front_fixed`: Fence in Front vs Behind-Wall Negative Control
# ==============================================================================
class TestItem1FrontFixedCPU(unittest.TestCase):
    def test_fence_in_front_promoted_and_behind_wall_strictly_zero(self):
        # Positive case: static textured fence bar IN FRONT of moving textured body over 4 frames
        fence = make_fence_or_wall_sequence(fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        res_fence = detect_front_fixed(
            fence["frames"],
            fence["v_fwd"],
            fence["v_bwd"],
            fence["v_cam_fwd"],
            fence["v_cam_bwd"],
            fg_mask=fence["fg_mask"],
            cell_size=4,
            frame_idx=1,
        )
        self.assertEqual(res_fence.card_form, "cells")
        self.assertGreater(res_fence.card_ms_est, 0.0)
        self.assertTrue(res_fence.card_ms_basis.strip())
        self.assertEqual(res_fence.layer_order, "L_front_cam > M > L_back_cam")

        bar_ov = fence["bar_overlap_mask"]
        bar_ov_cells = Fn.avg_pool2d(bar_ov.float().unsqueeze(0).unsqueeze(0), 4, stride=4)[0, 0] > 0.5
        recall = float((res_fence.front_fixed_mask & bar_ov_cells).sum().item()) / float(bar_ov_cells.sum().item())
        self.assertGreaterEqual(recall, 0.85, f"Fence promotion recall too low: {recall:.3f}, diag={res_fence.diagnostics}")
        self.assertGreater(res_fence.diagnostics["del_hit_cells"], 0)
        self.assertGreater(res_fence.diagnostics["acc_hit_cells"], 0)

        # Far-away background cells (not on the fence bar) must NOT be falsely promoted
        bar_cells_dil = Fn.max_pool2d(
            Fn.avg_pool2d(fence["bar_mask"].float().unsqueeze(0).unsqueeze(0), 4, stride=4),
            3, stride=1, padding=1,
        )[0, 0] > 0.0
        false_bg = int((res_fence.front_fixed_mask & (~bar_cells_dil)).sum().item())
        self.assertEqual(false_bg, 0, f"Background outside fence falsely promoted: {false_bg} cells")

        # MANDATORY HARD NEGATIVE CONTROL: identical static wall BEHIND the moving body!
        wall = make_fence_or_wall_sequence(fence_in_front=False, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        res_wall = detect_front_fixed(
            wall["frames"],
            wall["v_fwd"],
            wall["v_bwd"],
            wall["v_cam_fwd"],
            wall["v_cam_bwd"],
            fg_mask=wall["fg_mask"],
            cell_size=4,
            frame_idx=1,
        )
        # In-test negative control: prove the hazard is real — naive persistence-only promotes >40% of the wall!
        naive_persist_wall_cells = int(res_wall.cam_persistent_mask.sum().item())
        self.assertGreater(naive_persist_wall_cells, 20, "Negative control failed: scene lacks persistent wall cells")

        # Hard guard: behind-mover wall MUST promote strictly 0 cells (and record explicit veto)!
        self.assertEqual(
            int(res_wall.front_fixed_mask.sum().item()),
            0,
            f"HARD GUARD VIOLATED: stationary wall BEHIND mover jumped to front! diag={res_wall.diagnostics}",
        )
        self.assertEqual(int(res_wall.front_fixed_mask_half.sum().item()), 0)
        self.assertGreater(res_wall.diagnostics["vetoed_wall_cells"], 0)

    def test_panning_camera_wide_fence_bridge_and_broken_occluded_flow(self):
        # Wide bar (16 px = 4 cells > |u_rel| = 4 px = 1 cell) + panning camera + broken occluded v_fwd
        wide = make_fence_or_wall_sequence(
            H=48,
            W=96,
            fence_in_front=True,
            bar_width=16,
            v_cam_x=1.0,
            v_m_x=5.0,
            corrupt_occluded_vfwd=True,
        )
        res = detect_front_fixed(
            wide["frames"],
            wide["v_fwd"],
            wide["v_bwd"],
            wide["v_cam_fwd"],
            wide["v_cam_bwd"],
            fg_mask=wide["fg_mask"],
            cell_size=4,
            frame_idx=2,
        )
        bar_ov_cells = Fn.avg_pool2d(wide["bar_overlap_mask"].float().unsqueeze(0).unsqueeze(0), 4, stride=4)[0, 0] > 0.5
        recall = float((res.front_fixed_mask & bar_ov_cells).sum().item()) / float(bar_ov_cells.sum().item())
        self.assertGreaterEqual(recall, 0.85, f"Wide panning fence recall too low: {recall:.3f}, diag={res.diagnostics}")
        self.assertGreater(res.diagnostics["bridge_cells"], 0, "Expected interior cells bridged between del & acc")

        # Negative control: identical panning wide wall BEHIND mover -> strictly 0 promoted!
        wall_pan = make_fence_or_wall_sequence(
            H=48,
            W=96,
            fence_in_front=False,
            bar_width=16,
            v_cam_x=1.0,
            v_m_x=5.0,
        )
        res_wp = detect_front_fixed(
            wall_pan["frames"],
            wall_pan["v_fwd"],
            wall_pan["v_bwd"],
            wall_pan["v_cam_fwd"],
            wall_pan["v_cam_bwd"],
            fg_mask=wall_pan["fg_mask"],
            cell_size=4,
            frame_idx=2,
        )
        self.assertEqual(int(res_wp.front_fixed_mask.sum().item()), 0)

    def test_cut_resets_causal_persistence_strictly_to_zero(self):
        fence = make_fence_or_wall_sequence(fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        res1 = detect_front_fixed(
            fence["frames"],
            fence["v_fwd"],
            fence["v_bwd"],
            fence["v_cam_fwd"],
            fence["v_cam_bwd"],
            fg_mask=fence["fg_mask"],
            cell_size=4,
            frame_idx=1,
        )
        self.assertGreater(int(res1.front_fixed_mask.sum().item()), 0)

        # Build a calm static 3-frame scene (same camera persistence, NO mover crossing)
        H, W = fence["frames"][1].shape[-2:]
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        calm_img = _tex_scene(xx, yy)
        zeros_v = torch.zeros((2, H, W), dtype=torch.float32)

        # Without cut: causal prior decays smoothly (0.5x) while camera persists
        res_nocut = detect_front_fixed(
            [calm_img, calm_img, calm_img],
            zeros_v,
            zeros_v,
            zeros_v,
            zeros_v,
            cell_size=4,
            prev_state=res1.state,
            is_cut=False,
            frame_idx=2,
        )
        self.assertFalse(res_nocut.was_cut_reset)
        self.assertGreater(float(res_nocut.front_fixed_conf.amax().item()), 0.25)

        # With cut (`is_cut=True`): causal persistence MUST be strictly 0.0 everywhere!
        res_cut = detect_front_fixed(
            [calm_img, calm_img, calm_img],
            zeros_v,
            zeros_v,
            zeros_v,
            zeros_v,
            cell_size=4,
            prev_state=res1.state,
            is_cut=True,
            frame_idx=2,
        )
        self.assertTrue(res_cut.was_cut_reset)
        self.assertEqual(float(res_cut.front_fixed_conf.amax().item()), 0.0)
        self.assertEqual(int(res_cut.front_fixed_mask.sum().item()), 0)
        self.assertEqual(float(res_cut.state.front_fixed_conf.amax().item()), 0.0)


# ==============================================================================
# 3. Item 3 — `fold_detect`: Colour-Blind Warp-Jacobian Self-Fold Trigger
# ==============================================================================
class TestItem3FoldDetectCPU(unittest.TestCase):
    def test_self_folding_sheet_triggers_colour_blind_and_does_not_decide_order(self):
        H, W = 48, 64
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32), torch.arange(W, dtype=torch.float32), indexing="ij")
        owner = torch.zeros((H, W), dtype=torch.long)
        owner[8:40, 8:56] = 1  # Single cloth owner (even if front & back are identical flat colour!)

        # Self-folding sheet inside owner 1: left half moves +6 px, right half moves -6 px across x=32
        u = torch.zeros((2, H, W), dtype=torch.float32)
        u[0] = torch.where(owner == 1, -6.0 * torch.tanh((xx - 31.5) / 2.0), torch.zeros_like(xx))

        # Pixel-grid detection
        res_px = detect_fold(u, owner, grid_spacing=1.0, cell_size=1)
        self.assertEqual(res_px.card_form, "cells")
        self.assertFalse(res_px.decides_order)
        self.assertEqual(res_px.order_owner, "opt6f_fold_rule")
        self.assertGreater(int(res_px.fold_trigger_mask.sum().item()), 20)
        # Triggered pixels must have rotation-invariant det <= 0 and confidence >= 0.5
        trig = res_px.fold_trigger_mask
        self.assertTrue(bool((res_px.jacobian_det[trig] <= 0.0).all()))
        self.assertGreaterEqual(float(res_px.fold_conf[trig].amin().item()), 0.5)

        # 8-px cell-grid detection (cell_size=4) on the exact same fold
        res_cell = detect_fold(u, owner, grid_spacing=1.0, cell_size=4)
        self.assertGreater(int(res_cell.fold_trigger_mask.sum().item()), 0)
        self.assertEqual(res_cell.fold_trigger_mask.shape, (H // 4, W // 4))
        self.assertEqual(res_cell.fold_trigger_mask_half.shape, (H, W))

    def test_rigid_translation_and_mild_deformation_zero_false_triggers_with_negative_control(self):
        H, W = 48, 64
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32), torch.arange(W, dtype=torch.float32), indexing="ij")
        owner = torch.zeros((H, W), dtype=torch.long)
        owner[10:38, 12:52] = 1

        # 1. Rigid moving object (+10 px/frame) over stationary background (0 px/frame)
        u_rigid = torch.zeros((2, H, W), dtype=torch.float32)
        u_rigid[0] = torch.where(owner == 1, torch.full_like(xx, 10.0), torch.zeros_like(xx))

        # IN-TEST NEGATIVE CONTROL: unmasked Jacobian (treating whole frame as one owner) triggers on outer silhouette!
        naive_unmasked = detect_fold(u_rigid, torch.ones_like(owner), grid_spacing=1.0, cell_size=1)
        self.assertGreater(
            int(naive_unmasked.fold_trigger_mask.sum().item()),
            20,
            "Negative control failed: outer silhouette velocity jump did not trigger unmasked Jacobian!",
        )

        # Properly owner-masked detect_fold MUST produce strictly 0 false fold triggers!
        res_rigid_px = detect_fold(u_rigid, owner, grid_spacing=1.0, cell_size=1)
        res_rigid_cell = detect_fold(u_rigid, owner, grid_spacing=1.0, cell_size=4)
        self.assertEqual(int(res_rigid_px.fold_trigger_mask.sum().item()), 0)
        self.assertEqual(float(res_rigid_px.fold_conf.amax().item()), 0.0)
        self.assertEqual(int(res_rigid_cell.fold_trigger_mask.sum().item()), 0)
        self.assertEqual(float(res_rigid_cell.fold_conf.amax().item()), 0.0)

        # 2. Mildly stretching (+15%) and mildly compressing (-15%) elastic object -> strictly 0 false triggers
        for strain in (0.15, -0.15):
            u_el = torch.zeros((2, H, W), dtype=torch.float32)
            u_el[0] = torch.where(owner == 1, 5.0 + strain * (xx - 32.0), torch.zeros_like(xx))
            u_el[1] = torch.where(owner == 1, strain * (yy - 24.0), torch.zeros_like(yy))
            res_el = detect_fold(u_el, owner, grid_spacing=1.0, cell_size=1)
            self.assertEqual(
                int(res_el.fold_trigger_mask.sum().item()),
                0,
                f"Mild elastic strain={strain} produced false fold trigger! diag={res_el.diagnostics}",
            )
            self.assertEqual(float(res_el.fold_conf.amax().item()), 0.0)

        # 3. Two distinct colliding owners (owner 1 moving +6 into owner 2 moving -6) -> 0 self-fold triggers!
        owner2 = torch.zeros((H, W), dtype=torch.long)
        owner2[10:38, 8:32] = 1
        owner2[10:38, 32:56] = 2
        u_two = torch.zeros((2, H, W), dtype=torch.float32)
        u_two[0] = torch.where(owner2 == 1, torch.full_like(xx, 6.0), torch.where(owner2 == 2, torch.full_like(xx, -6.0), torch.zeros_like(xx)))
        res_two = detect_fold(u_two, owner2, grid_spacing=1.0, cell_size=1)
        self.assertEqual(int(res_two.fold_trigger_mask.sum().item()), 0)


# ==============================================================================
# 4. Item 3b — `see_through`: Recognition, Rule Step-Back & 4-Way Drawing
# ==============================================================================
class TestItem3bSeeThroughCPU(unittest.TestCase):
    def test_partA_detection_across_shares_speeds_directions_grain_small_and_folded(self):
        regimes = [
            ("20pct_slow_opp", dict(veil_share=0.20, v_scene=(1.5, 0.0), v_veil=(-1.5, 0.0), grain_sigma=2.5)),
            ("50pct_fast_opp", dict(veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=3.5)),
            ("80pct_fast_same", dict(veil_share=0.80, v_scene=(2.0, 0.0), v_veil=(6.0, 0.0), grain_sigma=2.5)),
            ("50pct_slow_same", dict(veil_share=0.50, v_scene=(1.0, 0.0), v_veil=(3.5, 0.0), grain_sigma=3.0)),
            ("50pct_folded_veil", dict(veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), fold_bend_amp=1.0, grain_sigma=2.5)),
        ]
        for label, kw in regimes:
            seq = make_see_through_sequence(H=64, W=80, **kw)
            det = detect_see_through(
                seq["frames"][0],
                seq["frames"][1],
                seq["frames"][2],
                v1_fwd=seq["v_scene_fwd"],
            )
            # Check interior margin away from frame border warp-out zones
            deg_int = det.degree[14:-14, 14:-14]
            self.assertGreater(
                float(deg_int.mean().item()),
                0.35,
                f"Part A failed to detect {label}: mean_deg={float(deg_int.mean()):.3f}, diag={det.diagnostics}",
            )
            # Verify recovered second motion v2 is close to ground truth v_veil
            v2_err = (det.v2_fwd[:, 14:-14, 14:-14] - seq["v_veil_fwd"][:, 14:-14, 14:-14]).norm(dim=0).median().item()
            self.assertLess(v2_err, 0.75, f"Part A {label} v2 median error too high: {v2_err:.3f} px")

        # Small veil patch inside a single-motion scene: positive inside patch, 0 outside!
        seq_small = make_see_through_sequence(
            H=72,
            W=88,
            veil_share=0.50,
            v_scene=(2.0, 0.0),
            v_veil=(-3.0, 0.0),
            grain_sigma=2.5,
            veil_patch_box=(18, 54, 24, 64),
        )
        det_small = detect_see_through(
            seq_small["frames"][0],
            seq_small["frames"][1],
            seq_small["frames"][2],
            v1_fwd=seq_small["v_scene_fwd"],
        )
        inside_deg = float(det_small.degree[26:46, 32:56].mean().item())
        outside_deg = float(det_small.degree[0:10, 0:12].amax().item())
        self.assertGreater(inside_deg, 0.45, f"Small veil patch undetected: inside_deg={inside_deg:.3f}")
        self.assertEqual(outside_deg, 0.0, f"Single-motion region outside small veil leaked degree={outside_deg:.3f}")

        # Smooth passage check: sweeping veil share from 0% -> 50% yields smooth monotonic values, never binary!
        means = []
        for sh in (0.0, 0.05, 0.12, 0.25, 0.50):
            seq_s = make_see_through_sequence(H=64, W=80, veil_share=sh, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=3.0)
            d_s = detect_see_through(seq_s["frames"][0], seq_s["frames"][1], seq_s["frames"][2], v1_fwd=seq_s["v_scene_fwd"])
            means.append(float(d_s.degree[14:-14, 14:-14].mean().item()))
        self.assertEqual(means[0], 0.0, f"0% veil must have degree==0, got {means[0]}")
        self.assertGreater(means[-1], 0.70)
        # At least one intermediate share must sit strictly between 0.05 and 0.95 (proving non-binary smooth ramp!)
        has_intermediate = any(0.05 < m < 0.95 for m in means[1:-1])
        self.assertTrue(has_intermediate, f"Degree ramp looked binary instead of smooth: {means}")

    def test_partA_negative_controls_calm_face_solid_rims_and_stochastic_water(self):
        H, W = 64, 80
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        gen = torch.Generator(device="cpu").manual_seed(123)

        # 1. Calm face / single-motion textured scene with grain -> degree MUST be 0.0!
        v_calm = torch.zeros((2, H, W), dtype=torch.float32)
        v_calm[0] = 2.0
        calm_frames = [
            (_tex_scene(xx - 2.0 * tau, yy) + torch.randn((3, H, W), generator=gen) * 3.0).clamp(64.0, 935.0)
            for tau in (-1.0, 0.0, 1.0)
        ]
        det_calm = detect_see_through(calm_frames[0], calm_frames[1], calm_frames[2], v1_fwd=v_calm)
        self.assertEqual(float(det_calm.degree.amax().item()), 0.0, f"Calm face leaked degree: {det_calm.diagnostics}")

        # 2. Solid opaque mover with BOTH crisp AND 3-px soft motion-blurred rim!
        solid_frames = []
        fg_masks = []
        for tau in (-1.0, 0.0, 1.0):
            bg = _tex_scene(xx, yy)
            fg = _tex_mover(xx - 5.0 * tau, yy)
            cx = W * 0.5 + 5.0 * tau
            # 3-px soft antialiased rim on a solid opaque moving object
            dist_x = (xx - cx).abs() - 14.0
            dist_y = (yy - H * 0.5).abs() - 14.0
            sdf = torch.maximum(dist_x, dist_y)
            soft_m = ((1.5 - sdf) / 3.0).clamp(0.0, 1.0)
            img = (1.0 - soft_m).unsqueeze(0) * bg + soft_m.unsqueeze(0) * fg
            solid_frames.append((img + torch.randn((3, H, W), generator=gen) * 2.5).clamp(64.0, 935.0))
            fg_masks.append(soft_m > 0.5)

        # (2a) Segmented v1 (v_fg on object, 0 on bg)
        v1_seg = torch.zeros((2, H, W), dtype=torch.float32)
        v1_seg[0] = torch.where(fg_masks[1], torch.full_like(xx, 5.0), torch.zeros_like(xx))
        det_solid_seg = detect_see_through(solid_frames[0], solid_frames[1], solid_frames[2], v1_fwd=v1_seg)
        self.assertLess(float(det_solid_seg.degree.amax().item()), 0.05, f"Solid opaque rim false trigger (seg): {det_solid_seg.diagnostics}")

        # (2b) Adversarial unsegmented v1 = 0 everywhere (forces rim & body into D0, D1!)
        det_solid_unseg = detect_see_through(solid_frames[0], solid_frames[1], solid_frames[2], v1_fwd=torch.zeros((2, H, W)))
        self.assertLess(float(det_solid_unseg.degree.amax().item()), 0.05, f"Solid opaque mover false trigger (unseg): {det_solid_unseg.diagnostics}")

        # 3. Stochastic chaotic water / fluid (high residual in D0 & D1, NO steady v2!)
        water_frames = []
        for _ in range(3):
            # Smooth spatially correlated random waves changing chaotically every frame
            raw = torch.randn((3, H, W), generator=gen) * 160.0
            k_w = Fn.avg_pool2d(Fn.pad(raw.unsqueeze(0), (1, 1, 1, 1), mode="replicate"), 3, stride=1)[0]
            water_frames.append((500.0 + k_w).clamp(80.0, 920.0))
        det_water = detect_see_through(water_frames[0], water_frames[1], water_frames[2], v1_fwd=torch.zeros((2, H, W)))
        # In-test negative control: prove the stochastic water has HUGE residual energy (like a 50% veil!)
        water_d0_rms = float(torch.sqrt((det_water.D0 ** 2).mean()).item())
        self.assertGreater(water_d0_rms, 40.0, "Negative control failed: synthetic water residual too weak")
        self.assertLess(
            float(det_water.degree.mean().item()),
            0.02,
            f"Stochastic chaotic water triggered see_through! diag={det_water.diagnostics}",
        )

    def test_partB_step_back_strict_rules_proportional_and_active_base_rules(self):
        deg = torch.tensor([[0.0, 0.25, 0.50, 0.75, 1.0]], dtype=torch.float32)
        ones = torch.ones_like(deg)
        sb = step_back_strict_rules(
            deg,
            cutout_score=ones,
            owner_force_weight=ones,
            fold_cut_score=ones,
            veto_score=ones,
            borrow_weight=ones,
        )
        expected = 1.0 - deg
        for factor in (
            sb.retain_factor,
            sb.cutout_factor,
            sb.owner_forcing_factor,
            sb.fold_cut_factor,
            sb.veto_factor,
            sb.borrowing_factor,
        ):
            self.assertTrue(torch.allclose(factor, expected, atol=1e-6))
        for rname in SEE_THROUGH_STEPPED_BACK_RULES:
            self.assertIn(rname, sb.attenuated)
            self.assertTrue(torch.allclose(sb.attenuated[rname], expected, atol=1e-6))
        # Explicit base rules that remain active must include camera, continuity, bounds, and Station 7 fallback logging
        self.assertEqual(sb.active_base_rules, SEE_THROUGH_ACTIVE_BASE_RULES)
        for req_rule in (
            "station2_camera_motion",
            "station4_motion_field_continuity",
            "station6_single_moment_no_ab_blend",
            "station7_picture_bounds_and_black_bars",
            "station7_fallback_and_doubt_logging",
        ):
            self.assertIn(req_rule, sb.active_base_rules)

    def test_partC_all_four_modes_and_mode4_beats_modes_1_to_3_and_naive_ab_blend(self):
        test_cases = [
            ("20pct_fast_opp", dict(veil_share=0.20, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=2.5)),
            ("50pct_fast_opp", dict(veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=3.0)),
            ("80pct_fast_same", dict(veil_share=0.80, v_scene=(2.0, 0.0), v_veil=(6.0, 0.0), grain_sigma=2.5)),
            ("50pct_slow_opp", dict(veil_share=0.50, v_scene=(1.5, 0.0), v_veil=(-1.5, 0.0), grain_sigma=2.0)),
            ("50pct_slow_same", dict(veil_share=0.50, v_scene=(1.0, 0.0), v_veil=(3.5, 0.0), grain_sigma=2.0)),
            ("20pct_diag_2d", dict(veil_share=0.20, v_scene=(3.0, 2.0), v_veil=(-3.0, -2.0), grain_sigma=2.5)),
        ]
        s_target = 0.5
        sl = (slice(None), slice(14, -14), slice(16, -16))  # clean interior away from warp borders

        for label, kw in test_cases:
            seq = make_see_through_sequence(H=64, W=80, n_frames=4, anchor_idx=1, **kw)
            gt_s, gt_L1_s, gt_L2_s = seq["eval_gt"](s_target)

            # Bit-for-bit passthrough at s=0.0 and s=1.0
            out0 = draw_see_through(seq["frames"], 0.0, "separate", seq["v_scene_fwd"], seq["v_veil_fwd"])
            out1 = draw_see_through(seq["frames"], 1.0, "separate", seq["v_scene_fwd"], seq["v_veil_fwd"])
            self.assertTrue(torch.equal(out0.rendered, seq["frames"][1]))
            self.assertTrue(torch.equal(out1.rendered, seq["frames"][2]))

            # Execute ALL 4 drawing sub-switches side by side at s=0.5
            outs = draw_see_through_all_modes(
                seq["frames"],
                s_target,
                seq["v_scene_fwd"],
                seq["v_veil_fwd"],
                anchor_idx=1,
            )
            self.assertEqual(set(outs.keys()), set(SEE_THROUGH_MODES))
            for m, res in outs.items():
                self.assertFalse(res.uses_ab_film_blend, f"Mode {m} must NEVER use A+B film-frame blend!")
                self.assertTrue(bool(torch.isfinite(res.rendered).all()), f"Mode {m} emitted non-finite pixels!")

            # Compute combined interior RMSE against exact single-moment ground truth gt_s
            rmses: Dict[str, float] = {
                m: float(torch.sqrt(((outs[m].rendered[sl] - gt_s[sl]) ** 2).mean()).item())
                for m in SEE_THROUGH_MODES
            }

            # IN-TEST NEGATIVE CONTROL: naive A+B film-frame blend (0.5 * I_k + 0.5 * I_{k+1})
            naive_ab = 0.5 * seq["frames"][1] + 0.5 * seq["frames"][2]
            rmse_naive_ab = float(torch.sqrt(((naive_ab[sl] - gt_s[sl]) ** 2).mean()).item())
            self.assertGreater(
                rmse_naive_ab,
                rmses["separate"] * 1.8,
                f"[{label}] Naive A+B blend failed to show severe ghosting vs separate: ab={rmse_naive_ab:.2f}, sep={rmses['separate']:.2f}",
            )

            # Mode 4 ("separate") MUST measurably beat Modes 1, 2, AND 3 on combined error!
            for other_mode in ("scene", "veil", "bending_sheet"):
                self.assertLess(
                    rmses["separate"],
                    rmses[other_mode] * 0.70,
                    f"[{label}] Mode 4 separate ({rmses['separate']:.2f}) did not beat Mode {other_mode!r} ({rmses[other_mode]:.2f})! all={rmses}",
                )

            # Mode 4 per-layer separation accuracy (scene and veil apart):
            # Evaluate observable moving-axis gradient (orthogonal to aperture nullspace k·dv==0)
            # on ALL cases, PLUS full zero-mean AC RMSE on 2D non-axis-aligned motion!
            sep_res = outs["separate"]
            self.assertIsNotNone(sep_res.L1_at_s)
            self.assertIsNotNone(sep_res.L2_at_s)
            dv = (kw["v_scene"][0] - kw["v_veil"][0], kw["v_scene"][1] - kw["v_veil"][1])
            dv_norm = math.hypot(dv[0], dv[1])
            ux, uy = dv[0] / dv_norm, dv[1] / dv_norm

            def _dir_grad(z: torch.Tensor) -> torch.Tensor:
                gx = z[:, 1:-1, 2:] - z[:, 1:-1, :-2]
                gy = z[:, 2:, 1:-1] - z[:, :-2, 1:-1]
                return 0.5 * (ux * gx + uy * gy)

            l1_g_err = float(torch.sqrt(((_dir_grad(sep_res.L1_at_s[sl]) - _dir_grad(gt_L1_s[sl])) ** 2).mean()).item())
            l2_g_err = float(torch.sqrt(((_dir_grad(sep_res.L2_at_s[sl]) - _dir_grad(gt_L2_s[sl])) ** 2).mean()).item())
            unsep_l1_g_err = float(torch.sqrt(((_dir_grad(outs["scene"].rendered[sl]) - _dir_grad(gt_L1_s[sl])) ** 2).mean()).item())
            unsep_l2_g_err = float(torch.sqrt(((_dir_grad(outs["veil"].rendered[sl]) - _dir_grad(gt_L2_s[sl])) ** 2).mean()).item())
            self.assertLess(
                l1_g_err,
                unsep_l1_g_err * 0.65,
                f"[{label}] Separated L1 moving-edge err ({l1_g_err:.2f}) did not beat unseparated ({unsep_l1_g_err:.2f})",
            )
            self.assertLess(
                l2_g_err,
                unsep_l2_g_err * 0.65,
                f"[{label}] Separated L2 moving-edge err ({l2_g_err:.2f}) did not beat unseparated ({unsep_l2_g_err:.2f})",
            )
            if abs(dv[0]) > 0.5 and abs(dv[1]) > 0.5:
                l1_ac_err = _zero_mean_rmse(sep_res.L1_at_s[sl], gt_L1_s[sl])
                l2_ac_err = _zero_mean_rmse(sep_res.L2_at_s[sl], gt_L2_s[sl])
                unsep_l1_ac = _zero_mean_rmse(outs["scene"].rendered[sl], gt_L1_s[sl])
                unsep_l2_ac = _zero_mean_rmse(outs["veil"].rendered[sl], gt_L2_s[sl])
                self.assertLess(l1_ac_err, unsep_l1_ac * 0.55)
                self.assertLess(l2_ac_err, unsep_l2_ac * 0.55)
            # Clean valid linear veil must NOT spuriously trigger Mode 4 fallback
            self.assertEqual(
                int(sep_res.separate_fallback_mask[14:-14, 16:-16].sum().item()),
                0,
                f"[{label}] False fallback inside clean veil: counts={sep_res.fallback_reason_counts}",
            )

        # Also verify mirrored shift s=0.8 works cleanly on all 4 modes (single closest frame = k+1 for Modes 1-3)
        seq_m = make_see_through_sequence(H=64, W=80, veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=2.0)
        outs_08 = draw_see_through_all_modes(seq_m["frames"], 0.8, seq_m["v_scene_fwd"], seq_m["v_veil_fwd"], anchor_idx=1)
        self.assertEqual(outs_08["scene"].source_frame_idx, 2)
        self.assertEqual(outs_08["veil"].source_frame_idx, 2)
        self.assertEqual(outs_08["bending_sheet"].source_frame_idx, 2)
        gt_08, _, _ = seq_m["eval_gt"](0.8)
        rmse_sep_08 = float(torch.sqrt(((outs_08["separate"].rendered[sl] - gt_08[sl]) ** 2).mean()).item())
        rmse_sc_08 = float(torch.sqrt(((outs_08["scene"].rendered[sl] - gt_08[sl]) ** 2).mean()).item())
        self.assertLess(rmse_sep_08, rmse_sc_08 * 0.5)

    def test_partC_mode4_explicit_failure_detectors_and_fallback_to_mode3_zero_holes(self):
        H, W = 64, 80
        seq_base = make_see_through_sequence(H=H, W=W, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0)

        # 1. Equal motions (|v1 - v2| == 0 < min_sep) -> 100% fallback to Mode 3 ("bending_sheet")!
        v_eq = seq_base["v_scene_fwd"].clone()
        res_eq = draw_see_through(seq_base["frames"], 0.5, "separate", v_eq, v_eq, anchor_idx=1)
        res_m3_eq = draw_see_through(seq_base["frames"], 0.5, "bending_sheet", v_eq, v_eq, anchor_idx=1)
        self.assertEqual(res_eq.fallback_target_mode, "bending_sheet")
        self.assertEqual(res_eq.fallback_reason_counts["equal_motions"], H * W)
        self.assertAlmostEqual(res_eq.fallback_pct, 100.0, places=3)
        self.assertTrue(bool(torch.isfinite(res_eq.rendered).all()))
        self.assertTrue(torch.allclose(res_eq.rendered, res_m3_eq.rendered, atol=1e-5))

        # 2. Clipped highlights (saturated specular patch >= 940/1023) -> visible fallback on patch, Mode 3 takes over!
        frames_clip = [f.clone() for f in seq_base["frames"]]
        for f in frames_clip:
            f[0, 20:44, 28:52] = 1020.0
        res_clip = draw_see_through(frames_clip, 0.5, "separate", seq_base["v_scene_fwd"], seq_base["v_veil_fwd"], anchor_idx=1)
        res_m3_clip = draw_see_through(frames_clip, 0.5, "bending_sheet", seq_base["v_scene_fwd"], seq_base["v_veil_fwd"], anchor_idx=1)
        self.assertGreater(res_clip.fallback_reason_counts["clipped_highlights"], 200)
        self.assertTrue(bool(res_clip.separate_fallback_mask[24:40, 32:48].all()))
        self.assertTrue(bool(torch.isfinite(res_clip.rendered).all()))
        # Inside clipped fallback region, output matches Mode 3 ("bending_sheet") with zero holes!
        self.assertTrue(torch.allclose(res_clip.rendered[:, 24:40, 32:48], res_m3_clip.rendered[:, 24:40, 32:48], atol=1e-4))

        # 3. Dark absorptive / multiplicative smoke -> triggers dark_smoke fallback to Mode 3, zero holes!
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        smoke_frames = []
        for idx in range(4):
            tau = float(idx - 1)
            S_t = _tex_scene(xx - 3.0 * tau, yy)
            # Thick moving dark absorptive smoke plume (multiplicative attenuation toward black 64)
            sx = xx + 3.0 * tau
            plume = (0.95 * torch.exp(-(((sx - 40.0) / 14.0) ** 2 + ((yy - 32.0) / 14.0) ** 2))).clamp(0.0, 0.98)
            img = (1.0 - plume).unsqueeze(0) * S_t + plume.unsqueeze(0) * 64.0
            smoke_frames.append(img)
        res_smoke = draw_see_through(smoke_frames, 0.5, "separate", seq_base["v_scene_fwd"], seq_base["v_veil_fwd"], anchor_idx=1)
        self.assertGreater(res_smoke.fallback_reason_counts["dark_smoke"], 50)
        self.assertTrue(bool(torch.isfinite(res_smoke.rendered).all()))

        # 4. Strong fold / non-rigidity inside veil field (det(I + grad v_veil) <= 0) -> triggers folds_nonrigid fallback!
        v_fold = seq_base["v_veil_fwd"].clone()
        v_fold[0] = -3.0 - 5.0 * torch.tanh((xx - 40.0) / 1.5)
        res_fold = draw_see_through(seq_base["frames"], 0.5, "separate", seq_base["v_scene_fwd"], v_fold, anchor_idx=1)
        self.assertGreater(res_fold.fallback_reason_counts["folds_nonrigid"], 50)
        self.assertTrue(bool(torch.isfinite(res_fold.rendered).all()))
        fb_m = res_fold.separate_fallback_mask
        res_m3_fold = draw_see_through(seq_base["frames"], 0.5, "bending_sheet", seq_base["v_scene_fwd"], v_fold, anchor_idx=1)
        self.assertTrue(torch.allclose(res_fold.rendered[:, fb_m], res_m3_fold.rendered[:, fb_m], atol=1e-4))

    def test_auto_two_peak_v1_3frame_mode_and_2d_normalized_inputs(self):
        # 1. Auto two-peak search (v1_fwd=None) on 50/50 equal-contrast veil (Literature 4.4 start!)
        seq50 = make_see_through_sequence(H=64, W=80, veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=2.5)
        det_auto = detect_see_through(seq50["frames"][0], seq50["frames"][1], seq50["frames"][2], v1_fwd=None)
        self.assertGreater(float(det_auto.degree[14:-14, 14:-14].mean().item()), 0.50, f"Auto 2-peak failed: {det_auto.diagnostics}")

        # 2. 3-frame Mode 4 separation (exact 3-frame path [k-1, k, k+1]) on 2D [0..1] normalized luma
        frames_3_norm = [(f[0] / 1023.0) for f in seq50["frames"][:3]]
        gt_s, _, _ = seq50["eval_gt"](0.5)
        gt_luma_norm = gt_s[0] / 1023.0
        outs_3 = draw_see_through_all_modes(
            frames_3_norm,
            0.5,
            seq50["v_scene_fwd"],
            seq50["v_veil_fwd"],
            anchor_idx=1,
        )
        self.assertEqual(outs_3["separate"].rendered.ndim, 2)
        sl2 = (slice(14, -14), slice(16, -16))
        err_sep = float(torch.sqrt(((outs_3["separate"].rendered[sl2] - gt_luma_norm[sl2]) ** 2).mean()).item())
        err_sc = float(torch.sqrt(((outs_3["scene"].rendered[sl2] - gt_luma_norm[sl2]) ** 2).mean()).item())
        err_vl = float(torch.sqrt(((outs_3["veil"].rendered[sl2] - gt_luma_norm[sl2]) ** 2).mean()).item())
        self.assertLess(err_sep, min(err_sc, err_vl) * 0.55)
        self.assertEqual(int(outs_3["separate"].separate_fallback_mask[sl2].sum().item()), 0)

        # 3. 3-frame front_fixed path (len(frames) == 3)
        fence3 = make_fence_or_wall_sequence(fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0, n_frames=3, anchor_idx=1)
        res_f3 = detect_front_fixed(
            fence3["frames"],
            fence3["v_fwd"],
            fence3["v_bwd"],
            fence3["v_cam_fwd"],
            fence3["v_cam_bwd"],
            fg_mask=fence3["fg_mask"],
            cell_size=4,
        )
        self.assertGreater(int(res_f3.front_fixed_mask.sum().item()), 0)
        self.assertEqual(res_f3.diagnostics["n_frames_used"], 3)


# ==============================================================================
# 5. Adversarial Audit Regression Tests (MUST-FIX #1..#6 & SHOULD-FIX #7..#9)
# ==============================================================================
class TestAuditRegressionsCPU(unittest.TestCase):
    def test_mustfix1_and_5_scale_invariance_0_1_and_0_255_and_8bit_clip(self):
        """MUST-FIX #1 & #5: Part A see_through detection must be scale-invariant across
        [0, 1], [0, 255], and [0, 1023], and 8-bit highlights at 255 must trigger fail_clipped
        without mislabeling 8-bit midtones <= 64 as dark_smoke."""
        seq10 = make_see_through_sequence(
            H=64, W=80, veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0), grain_sigma=2.5
        )
        det10 = detect_see_through(
            seq10["frames"][0], seq10["frames"][1], seq10["frames"][2], v1_fwd=seq10["v_scene_fwd"]
        )
        deg10 = float(det10.degree[14:-14, 14:-14].mean().item())
        self.assertGreater(deg10, 0.70)

        # Normalized [0, 1] float input: previously _NUM_EPS=1e-6 crushed NCC & LK!
        f01 = [f / 1023.0 for f in seq10["frames"]]
        det01 = detect_see_through(f01[0], f01[1], f01[2], v1_fwd=seq10["v_scene_fwd"])
        deg01 = float(det01.degree[14:-14, 14:-14].mean().item())
        self.assertGreater(deg01, 0.70, f"[0, 1] scale broke Part A detection: deg01={deg01:.4f} vs deg10={deg10:.4f}")
        self.assertLess(abs(deg01 - deg10), 0.05, f"[0, 1] vs [0, 1023] degree drift: {deg01:.4f} vs {deg10:.4f}")
        ncc01 = float(det01.coherence_ncc[14:-14, 14:-14].mean().item())
        ncc10 = float(det10.coherence_ncc[14:-14, 14:-14].mean().item())
        self.assertLess(abs(ncc01 - ncc10), 0.03, f"[0, 1] NCC crushed: {ncc01:.4f} vs {ncc10:.4f}")

        # 8-bit [0, 255] input (declared bit_depth=8 on float32 or auto-inferred uint8; M-03 requires
        # unannotated float32 <= 255.5 to default safely to 10-bit): scale-invariant detection + clean veil!
        f255 = [f * (255.0 / 1023.0) for f in seq10["frames"]]
        f255_u8 = [f.round().clamp(0, 255).to(torch.uint8) for f in f255]
        for label_8, frames_8, kw_8 in (
            ("float32_bit_depth_8", f255, dict(bit_depth=8)),
            ("uint8_auto", f255_u8, dict()),
        ):
            det255 = detect_see_through(
                frames_8[0], frames_8[1], frames_8[2], v1_fwd=seq10["v_scene_fwd"], **kw_8
            )
            deg255 = float(det255.degree[14:-14, 14:-14].mean().item())
            self.assertLess(
                abs(deg255 - deg10),
                0.05,
                f"[0, 255] ({label_8}) vs [0, 1023] degree drift: {deg255:.4f} vs {deg10:.4f}",
            )

            # 8-bit dark midtones around 45..55 (<= 64!) must NOT trigger dark_smoke on valid 8-bit veil
            res255_clean = draw_see_through(
                frames_8, 0.5, "separate", seq10["v_scene_fwd"], seq10["v_veil_fwd"], anchor_idx=1, **kw_8
            )
            self.assertEqual(
                int(res255_clean.separate_fallback_mask[14:-14, 16:-16].sum().item()),
                0,
                f"8-bit valid veil ({label_8}) falsely fell back: counts={res255_clean.fallback_reason_counts}",
            )

        # 8-bit clipped highlights at 255 MUST trigger fail_clipped when declared bit_depth=8
        # or passed as uint8 (M-03: unannotated float32 <= 255.5 defaults safely to 10-bit)!
        f255_clip = [f.clone() for f in f255]
        for f in f255_clip:
            f[0, 24:36, 30:42] = 255.0
        f255_clip_u8 = [f.round().clamp(0, 255).to(torch.uint8) for f in f255_clip]
        for label_8, frames_8, kw_clip in (
            ("float32_bit_depth_8", f255_clip, dict(bit_depth=8)),
            ("uint8_auto", f255_clip_u8, dict()),
        ):
            res255_clip = draw_see_through(
                frames_8, 0.5, "separate", seq10["v_scene_fwd"], seq10["v_veil_fwd"], anchor_idx=1, **kw_clip
            )
            self.assertGreater(
                res255_clip.fallback_reason_counts["clipped_highlights"],
                50,
                f"8-bit highlight at 255 ({label_8}) missed by fail_clipped! diag={res255_clip.diagnostics}",
            )

        # Low-contrast 20% veil in [0, 1] (var^2 ~ 1e-8 << 1e-6!) must match [0, 1023] NCC & degree closely!
        seq20 = make_see_through_sequence(
            H=64, W=80, veil_share=0.20, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0
        )
        d20_10 = detect_see_through(seq20["frames"][0], seq20["frames"][1], seq20["frames"][2], v1_fwd=seq20["v_scene_fwd"])
        d20_01 = detect_see_through(
            seq20["frames"][0] / 1023.0, seq20["frames"][1] / 1023.0, seq20["frames"][2] / 1023.0, v1_fwd=seq20["v_scene_fwd"]
        )
        self.assertLess(
            abs(float(d20_01.degree[14:-14, 14:-14].mean()) - float(d20_10.degree[14:-14, 14:-14].mean())),
            0.02,
            "20% veil [0, 1] degree drifted from [0, 1023]!",
        )
        self.assertLess(
            abs(float(d20_01.coherence_ncc[14:-14, 14:-14].mean()) - float(d20_10.coherence_ncc[14:-14, 14:-14].mean())),
            0.01,
            "20% veil [0, 1] NCC crushed vs [0, 1023]!",
        )

        # Explicit unclipped dark 8-bit midtones (all luma in [26..64], <= 64!) must NOT trigger dark_smoke
        # when declared bit_depth=8 or passed as uint8 (in 10-bit, luma <= 64 is crushed studio black)!
        m_y = float(f255[1][0].mean().item())
        f255_dark_mid = [torch.stack([46.0 + 0.22 * (f[0] - m_y), f[1], f[2]], dim=0) for f in f255]
        f255_dark_mid_u8 = [f.round().clamp(0, 255).to(torch.uint8) for f in f255_dark_mid]
        self.assertLessEqual(float(f255_dark_mid[1][0].amax().item()), 64.0)
        for label_dm, frames_dm, kw_8 in (
            ("float32_bit_depth_8", f255_dark_mid, dict(bit_depth=8)),
            ("uint8_auto", f255_dark_mid_u8, dict()),
        ):
            res_dm = draw_see_through(
                frames_dm, 0.5, "separate", seq10["v_scene_fwd"], seq10["v_veil_fwd"], anchor_idx=1, **kw_8
            )
            self.assertEqual(
                int(res_dm.fallback_reasons["dark_smoke"][14:-14, 16:-16].sum().item()),
                0,
                f"8-bit dark midtones (<=64) falsely labeled dark_smoke ({label_dm})! counts={res_dm.fallback_reason_counts}",
            )

    def test_mustfix2_nan_inf_and_huge_1e20_guards_across_all_entry_points(self):
        """MUST-FIX #2: NaN, +Inf, -Inf, and huge 1e20 inputs must never propagate NaN/Inf
        through any entry point; Mode 4 must route non-finite pixels into Mode 3 fallback."""
        from stations.lit_front_see_through import estimate_noise_scale

        # 1. estimate_noise_scale with NaN / +Inf pixels
        img_bad = torch.full((3, 32, 32), 500.0)
        img_bad[0, 10, 10] = float("nan")
        img_bad[0, 12, 12] = float("inf")
        sig_bad = estimate_noise_scale(img_bad)
        self.assertTrue(math.isfinite(sig_bad) and sig_bad > 0.0, f"estimate_noise_scale returned {sig_bad}")

        # 2. detect_front_fixed with NaN/Inf in image and flow
        fence = make_fence_or_wall_sequence(fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        f_bad = [f.clone() for f in fence["frames"]]
        f_bad[1][0, 5, 5] = float("nan")
        f_bad[2][0, 6, 6] = float("inf")
        vf_bad = fence["v_fwd"].clone()
        vf_bad[0, 8, 8] = float("nan")
        res_ff = detect_front_fixed(
            f_bad, vf_bad, fence["v_bwd"], fence["v_cam_fwd"], fence["v_cam_bwd"], cell_size=4
        )
        self.assertTrue(bool(torch.isfinite(res_ff.front_fixed_conf).all()))
        self.assertTrue(bool(torch.isfinite(res_ff.deletion_evidence).all()))
        self.assertTrue(bool(torch.isfinite(res_ff.accretion_evidence).all()))
        self.assertTrue(math.isfinite(res_ff.diagnostics["sigma"]))

        # 3. detect_fold with NaN, Inf, AND huge 1e20 flow (causes float32 inf - inf = NaN if unguarded!)
        H, W = 32, 32
        own = torch.ones((H, W), dtype=torch.long)
        u_huge = torch.zeros((2, H, W), dtype=torch.float32)
        u_huge[0, 10:20, 10:20] = 1e20
        u_huge[1, 10:20, 10:20] = 1e20
        u_huge[0, 5, 5] = float("nan")
        u_huge[1, 6, 6] = float("inf")
        res_fd = detect_fold(u_huge, own, grid_spacing=1.0, cell_size=1)
        self.assertTrue(bool(torch.isfinite(res_fd.jacobian_det).all()), "detect_fold emitted non-finite jacobian_det on 1e20!")
        self.assertTrue(bool(torch.isfinite(res_fd.divergence).all()), "detect_fold emitted non-finite divergence!")
        self.assertTrue(bool(torch.isfinite(res_fd.fold_conf).all()), "detect_fold emitted non-finite fold_conf!")

        # 4. detect_see_through with NaN / Inf pixel & flow
        seq = make_see_through_sequence(H=48, W=64, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0)
        sf_bad = [f.clone() for f in seq["frames"]]
        sf_bad[1][0, 10, 10] = float("nan")
        sf_bad[2][0, 15, 15] = float("inf")
        v1_bad = seq["v_scene_fwd"].clone()
        v1_bad[0, 20, 20] = float("nan")
        det_bad = detect_see_through(sf_bad[0], sf_bad[1], sf_bad[2], v1_fwd=v1_bad)
        self.assertTrue(bool(torch.isfinite(det_bad.degree).all()), "detect_see_through emitted non-finite degree!")
        self.assertTrue(bool(torch.isfinite(det_bad.coherence_ncc).all()), "detect_see_through emitted non-finite NCC!")
        self.assertTrue(bool(torch.isfinite(det_bad.v2_fwd).all()), "detect_see_through emitted non-finite v2!")

        # 5. step_back_strict_rules with NaN / +Inf / -Inf degree
        deg_nan = torch.tensor([[float("nan"), float("inf"), float("-inf"), 0.5]])
        sb = step_back_strict_rules(deg_nan, cutout_score=torch.ones_like(deg_nan))
        self.assertTrue(bool(torch.isfinite(sb.degree).all()), "step_back_strict_rules emitted NaN degree!")
        self.assertTrue(bool(torch.isfinite(sb.retain_factor).all()), "step_back_strict_rules emitted NaN retain_factor!")
        self.assertTrue(bool(torch.isfinite(sb.attenuated["cut_out"]).all()))

        # 6. draw_see_through (all 4 modes) with NaN / Inf in frame & flow; Mode 4 must flag fallback!
        for m in SEE_THROUGH_MODES:
            res_m = draw_see_through(sf_bad, 0.5, m, v1_bad, seq["v_veil_fwd"], anchor_idx=1)
            self.assertTrue(bool(torch.isfinite(res_m.rendered).all()), f"draw_see_through mode={m} emitted NaN/Inf!")
            if m == "separate":
                self.assertTrue(
                    bool(res_m.separate_fallback_mask[10, 10].item()),
                    "Mode 4 did not mark NaN pixel in separate_fallback_mask!",
                )
                self.assertTrue(
                    bool(res_m.separate_fallback_mask[20, 20].item()),
                    "Mode 4 did not mark NaN-flow pixel in separate_fallback_mask!",
                )

    def test_mustfix3_detect_fold_rigid_rotation_65_90_180_zero_false_triggers(self):
        """MUST-FIX #3: Pure rigid 2D rotation has det(I + grad u) == +1.0 (zero fold!) even
        when div(u) = 2(cos theta - 1) < -1.0 for |theta| > 60 deg. Must emit 0 false triggers!"""
        H, W = 48, 48
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) - (H - 1) * 0.5,
            torch.arange(W, dtype=torch.float32) - (W - 1) * 0.5,
            indexing="ij",
        )
        owner = torch.zeros((H, W), dtype=torch.long)
        owner[6:42, 6:42] = 1

        for deg in (65.0, 90.0, 180.0):
            rad = math.radians(deg)
            c, s = math.cos(rad), math.sin(rad)
            # Displacement u(x) = (R(theta) - I) x -> exact rigid rotation, det(I + grad u) == +1.0
            ux = (c - 1.0) * xx - s * yy
            uy = s * xx + (c - 1.0) * yy
            u_rot = torch.stack([ux, uy], dim=0)
            res = detect_fold(u_rot, owner, grid_spacing=1.0, cell_size=1)
            self.assertEqual(
                int(res.fold_trigger_mask.sum().item()),
                0,
                f"Pure rigid rotation {deg} deg falsely triggered fold_detect! diag={res.diagnostics}",
            )
            self.assertEqual(
                float(res.fold_conf.amax().item()),
                0.0,
                f"Pure rigid rotation {deg} deg had non-zero fold_conf={float(res.fold_conf.amax().item()):.4f}",
            )

    def test_mustfix4_small_fast_moving_clipped_highlight_caught_at_shifted_destination(self):
        """MUST-FIX #4: A small 4x4 clipped highlight moving 6 px/frame in anchor frame k (tau=0)
        lands shifted by +3 px at s=0.5; Mode 4 fail_clipped MUST catch it at its shifted destination."""
        H, W = 64, 80
        seq = make_see_through_sequence(
            H=H, W=W, veil_share=0.50, v_scene=(6.0, 0.0), v_veil=(-2.0, 0.0), grain_sigma=2.0
        )
        # Inject a small 4x4 clipped highlight ONLY in anchor frame k (tau=0) at x in [30..34), y in [30..34).
        # At s=0.5 along v_scene=(+6, 0), its true destination is x in [33..37), y in [30..34)!
        frames_c = [f.clone() for f in seq["frames"]]
        frames_c[1][0, 30:34, 30:34] = 1020.0
        res = draw_see_through(frames_c, 0.5, "separate", seq["v_scene_fwd"], seq["v_veil_fwd"], anchor_idx=1)
        # Check shifted destination pixel (y=31, x=35) and (y=32, x=36) — completely OUTSIDE unshifted [30..34) + 1px!
        self.assertTrue(
            bool(res.fallback_reasons["clipped_highlights"][31:33, 35:37].all()),
            "Mode 4 fail_clipped missed small fast-moving highlight at shifted s=0.5 destination (x=35..36)!",
        )

    def test_mustfix6_accelerating_v1_bwd_ne_neg_v1_fwd_in_detect_see_through(self):
        """MUST-FIX #6: When Layer 1 accelerates so explicit v1_bwd != -v1_fwd, D1 MUST warp I_curr
        by -v1_fwd (not v1_bwd) so Layer 1 cancels in both D0 and D1."""
        H, W = 64, 80
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        gen = torch.Generator(device="cpu").manual_seed(77)
        # Layer 1 accelerates: moves +1.0 from k-1 -> k (v1_bwd = -1.0), and +5.0 from k -> k+1 (v1_fwd = +5.0)!
        # Layer 2 moves steadily at v2 = (-3.0, 0).
        a, b = 1.0, 5.0
        v2 = -3.0
        I_prev = 0.5 * _tex_scene(xx + a, yy) + 0.5 * _tex_veil(xx - v2, yy)
        I_curr = 0.5 * _tex_scene(xx, yy) + 0.5 * _tex_veil(xx, yy)
        I_next = 0.5 * _tex_scene(xx - b, yy) + 0.5 * _tex_veil(xx + v2, yy)
        frames = [
            (f + torch.randn(f.shape, generator=gen) * 2.0).clamp(64.0, 935.0)
            for f in (I_prev, I_curr, I_next)
        ]
        v1_fwd = torch.zeros((2, H, W), dtype=torch.float32)
        v1_fwd[0] = b
        v1_bwd = torch.zeros((2, H, W), dtype=torch.float32)
        v1_bwd[0] = -a

        det = detect_see_through(frames[0], frames[1], frames[2], v1_fwd=v1_fwd, v1_bwd=v1_bwd)
        deg_int = float(det.degree[14:-14, 16:-16].mean().item())
        self.assertGreater(
            deg_int,
            0.30,
            f"Accelerating Layer 1 (v1_bwd != -v1_fwd) failed nulling in D1! deg={deg_int:.4f}, diag={det.diagnostics}",
        )

    def test_shouldfix7_8_9_persistence_boundary_passthrough_dtypes_dark_smoke_m3_and_odd_sizes(self):
        """SHOULD-FIX #7, #8, #9 + additional coverage gaps."""
        # 1. SHOULD-FIX #7: front_fixed decayed prior without fresh evidence must NOT re-promote mask!
        fence = make_fence_or_wall_sequence(fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        res1 = detect_front_fixed(
            fence["frames"], fence["v_fwd"], fence["v_bwd"], fence["v_cam_fwd"], fence["v_cam_bwd"],
            fg_mask=fence["fg_mask"], cell_size=4, frame_idx=1,
        )
        H, W = fence["frames"][1].shape[-2:]
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        calm = _tex_scene(xx, yy)
        z = torch.zeros((2, H, W), dtype=torch.float32)
        res_decay = detect_front_fixed([calm, calm, calm], z, z, z, z, cell_size=4, prev_state=res1.state, is_cut=False, frame_idx=2)
        self.assertEqual(
            int(res_decay.front_fixed_mask.sum().item()),
            0,
            "Unproven decayed causal prior (conf==0.5) falsely re-promoted front_fixed_mask!",
        )

        # 2. SHOULD-FIX #8: Exact bit-for-bit AND dtype passthrough at s=0.0 and s=1.0 across ALL 4 modes & uint8/float16!
        seq = make_see_through_sequence(H=48, W=64, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0)
        for dtype_name, frames_dt in (
            ("uint8", [(f * (255.0 / 1023.0)).round().clamp(0, 255).to(torch.uint8) for f in seq["frames"]]),
            ("float16", [f.to(torch.float16) for f in seq["frames"]]),
        ):
            for m in SEE_THROUGH_MODES:
                o0 = draw_see_through(frames_dt, 0.0, m, seq["v_scene_fwd"], seq["v_veil_fwd"], anchor_idx=1)
                o1 = draw_see_through(frames_dt, 1.0, m, seq["v_scene_fwd"], seq["v_veil_fwd"], anchor_idx=1)
                self.assertEqual(o0.rendered.dtype, frames_dt[1].dtype, f"{dtype_name} s=0 mode={m} dtype mutated!")
                self.assertEqual(o1.rendered.dtype, frames_dt[2].dtype, f"{dtype_name} s=1 mode={m} dtype mutated!")
                self.assertTrue(torch.equal(o0.rendered, frames_dt[1]))
                self.assertTrue(torch.equal(o1.rendered, frames_dt[2]))

        # 3. Gap: Assert dark_smoke Mode 4 fallback equals Mode 3 ("bending_sheet") inside separate_fallback_mask!
        H2, W2 = 64, 80
        yy2, xx2 = torch.meshgrid(torch.arange(H2, dtype=torch.float32) + 0.5, torch.arange(W2, dtype=torch.float32) + 0.5, indexing="ij")
        smoke_frames = []
        for idx in range(4):
            tau = float(idx - 1)
            S_t = _tex_scene(xx2 - 3.0 * tau, yy2)
            plume = (0.95 * torch.exp(-(((xx2 + 3.0 * tau - 40.0) / 14.0) ** 2 + ((yy2 - 32.0) / 14.0) ** 2))).clamp(0.0, 0.98)
            smoke_frames.append((1.0 - plume).unsqueeze(0) * S_t + plume.unsqueeze(0) * 64.0)
        vs2 = torch.zeros((2, H2, W2)); vs2[0] = 3.0
        vv2 = torch.zeros((2, H2, W2)); vv2[0] = -3.0
        res_sm4 = draw_see_through(smoke_frames, 0.5, "separate", vs2, vv2, anchor_idx=1)
        res_sm3 = draw_see_through(smoke_frames, 0.5, "bending_sheet", vs2, vv2, anchor_idx=1)
        self.assertGreater(res_sm4.fallback_reason_counts["dark_smoke"], 50)
        fb_sm = res_sm4.separate_fallback_mask
        self.assertTrue(torch.allclose(res_sm4.rendered[:, fb_sm], res_sm3.rendered[:, fb_sm], atol=1e-4))
        self.assertIn("unmix_residual", res_sm4.fallback_reason_counts)

        # 4. SHOULD-FIX #9: Odd non-multiple-of-8 dimensions (53x71) across all 3 items with exact shapes & zero crash!
        Ho, Wo = 53, 71
        fence_odd = make_fence_or_wall_sequence(H=Ho, W=Wo, fence_in_front=True, bar_width=8, v_cam_x=0.0, v_m_x=4.0)
        r_ff_odd = detect_front_fixed(
            fence_odd["frames"], fence_odd["v_fwd"], fence_odd["v_bwd"],
            fence_odd["v_cam_fwd"], fence_odd["v_cam_bwd"], fg_mask=fence_odd["fg_mask"], cell_size=4,
        )
        self.assertEqual(r_ff_odd.front_fixed_mask_half.shape, (Ho, Wo))
        self.assertEqual(r_ff_odd.front_fixed_mask.shape, (math.ceil(Ho / 4), math.ceil(Wo / 4)))

        own_odd = torch.zeros((Ho, Wo), dtype=torch.long)
        own_odd[8:45, 8:63] = 1
        u_odd = torch.zeros((2, Ho, Wo), dtype=torch.float32)
        u_odd[0] = torch.where(own_odd == 1, -6.0 * torch.tanh((torch.arange(Wo, dtype=torch.float32)[None, :] - 35.0) / 2.0), 0.0)
        r_fd_odd = detect_fold(u_odd, own_odd, grid_spacing=1.0, cell_size=4)
        self.assertEqual(r_fd_odd.fold_trigger_mask_half.shape, (Ho, Wo))
        self.assertEqual(r_fd_odd.fold_trigger_mask.shape, (math.ceil(Ho / 4), math.ceil(Wo / 4)))
        self.assertGreater(int(r_fd_odd.fold_trigger_mask.sum().item()), 0)

        seq_odd = make_see_through_sequence(H=Ho, W=Wo, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0)
        det_odd = detect_see_through(seq_odd["frames"][0], seq_odd["frames"][1], seq_odd["frames"][2], v1_fwd=seq_odd["v_scene_fwd"])
        self.assertEqual(det_odd.degree.shape, (Ho, Wo))
        self.assertGreater(float(det_odd.degree[14:-14, 14:-14].mean().item()), 0.50)
        out_odd = draw_see_through(seq_odd["frames"], 0.5, "separate", seq_odd["v_scene_fwd"], seq_odd["v_veil_fwd"], anchor_idx=1)
        self.assertEqual(out_odd.rendered.shape, (3, Ho, Wo))
        self.assertTrue(bool(torch.isfinite(out_odd.rendered).all()))

    def test_pass2_mustfix1_anchor_idx_zero_3frame_mode4(self):
        """Pass-2 MUST-FIX #1: anchor_idx == 0 in 3-frame Mode 4 must NOT wrap to frames[-1] for d0_ref!"""
        # Build a 3-frame sequence with anchor_idx = 0: frames[0] (tau=0), frames[1] (tau=+1), frames[2] (tau=+2).
        # Make frames[2] dramatically bright/corrupted in a way that would corrupt d0_ref if frames[anchor_idx - 1] wrapped,
        # AND check clean 3-frame anchor_idx=0 reconstruction beats Modes 1-3 with 0 false fallbacks!
        seq = make_see_through_sequence(
            H=64, W=80, veil_share=0.50, v_scene=(4.0, 0.0), v_veil=(-4.0, 0.0),
            grain_sigma=2.0, n_frames=3, anchor_idx=0,
        )
        gt_s, _, _ = seq["eval_gt"](0.5)
        sl = (slice(None), slice(14, -14), slice(18, -18))
        out_sep = draw_see_through(seq["frames"], 0.5, "separate", seq["v_scene_fwd"], seq["v_veil_fwd"], anchor_idx=0)
        out_sc = draw_see_through(seq["frames"], 0.5, "scene", seq["v_scene_fwd"], seq["v_veil_fwd"], anchor_idx=0)
        self.assertTrue(bool(torch.isfinite(out_sep.rendered).all()))
        rmse_sep = float(torch.sqrt(((out_sep.rendered[sl] - gt_s[sl]) ** 2).mean()).item())
        rmse_sc = float(torch.sqrt(((out_sc.rendered[sl] - gt_s[sl]) ** 2).mean()).item())
        self.assertLess(rmse_sep, rmse_sc * 0.65)
        self.assertEqual(int(out_sep.separate_fallback_mask[14:-14, 18:-18].sum().item()), 0)

        # Direct wrap-around discriminator: when anchor_idx == 0 on 3 frames (tau = 0, +1, +2),
        # f0 and f1 are pure Layer 1 (true d0_ref(f0, f1) at X + 4 == 0), while f2 has a +50 luma
        # burst. Under opposite motions (+4, -4), the optimal linear ramp mode (a*x in L1, -a*x in L2)
        # leaves interior recon_rms ~= sqrt(1/18)*50 ~= 11.8..12.1 (> tau_unmix = 8.49).
        # With period 8 px (sin(x*pi/4)), pre-fix wrapped d0_ref sampling f2 = frames[-1] at X - 4
        # hits phase shift 12*pi/4 = 3*pi (sign flip: diff = 480*sin - 50), giving weighted
        # wrapped_d0_rms = sqrt(1/2.4) * sqrt(480^2/2 + 50^2) ~= 224.5, so 0.10 * wrapped_d0_rms
        # ~= 22.45 >> 12.1 would strictly mask nonlin_unmix_fail on pre-fix code!
        H, W = 64, 80
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        vs = torch.zeros((2, H, W)); vs[0] = 4.0
        vv = torch.zeros((2, H, W)); vv[0] = -4.0

        def _hc_scene(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
            yl = 580.0 + 240.0 * torch.sin(x * (math.pi / 4.0)) + 55.0 * torch.cos(y * 0.35)
            uv = torch.full((2, H, W), 512.0)
            return torch.cat([yl.unsqueeze(0), uv], dim=0)

        def _local_box_mean(t2d: torch.Tensor, k: int) -> torch.Tensor:
            p = k // 2
            return Fn.avg_pool2d(
                Fn.pad(t2d.unsqueeze(0).unsqueeze(0), (p, p, p, p), mode="replicate"),
                k,
                stride=1,
            )[0, 0]

        def _local_sample_bicubic(img_chw: torch.Tensor, sx: torch.Tensor, sy: torch.Tensor) -> torch.Tensor:
            gx = sx * (2.0 / float(W)) - 1.0
            gy = sy * (2.0 / float(H)) - 1.0
            grid = torch.stack([gx, gy], dim=-1).unsqueeze(0)
            return Fn.grid_sample(
                img_chw.unsqueeze(0), grid, mode="bicubic", padding_mode="border", align_corners=False
            )[0]

        f0 = _hc_scene(xx, yy)
        f1 = _hc_scene(xx - 4.0, yy)
        f2 = _hc_scene(xx - 8.0, yy) + 50.0  # max = 580 + 240 + 55 + 50 = 925 < 938 (unclipped, bright half!)
        res_a0 = draw_see_through([f0, f1, f2], 0.5, "separate", vs, vv, anchor_idx=0, noise_scale=2.0)

        # In-test negative control (pure public API + local PyTorch math): measure actual interior
        # 3-frame unmixing residual from public L1_anchor / L2_anchor and prove it sits strictly
        # between tau_unmix (~8.49) and pre-fix wrapped 0.10 * wrapped_d0_rms (~22.45).
        self.assertIsNotNone(res_a0.L1_anchor)
        self.assertIsNotNone(res_a0.L2_anchor)
        wt_c = torch.tensor([1.0, 0.7, 0.7], dtype=torch.float32)
        wt_c = (wt_c / wt_c.sum()).view(3, 1, 1)
        err_wt_acc = torch.zeros((H, W), dtype=torch.float64)
        err_y_acc = torch.zeros((H, W), dtype=torch.float64)
        for tau_i, fi in enumerate((f0, f1, f2)):
            if tau_i == 0:
                pred_i = res_a0.L1_anchor + res_a0.L2_anchor
            else:
                pred_i = (
                    _local_sample_bicubic(res_a0.L1_anchor, xx - float(tau_i) * vs[0], yy - float(tau_i) * vs[1])
                    + _local_sample_bicubic(res_a0.L2_anchor, xx - float(tau_i) * vv[0], yy - float(tau_i) * vv[1])
                )
            d2 = (fi.double() - pred_i.double()) ** 2
            err_wt_acc = err_wt_acc + (d2 * wt_c.double()).sum(dim=0)
            err_y_acc = err_y_acc + d2[0]
        recon_rms_pub = torch.maximum(torch.sqrt(err_wt_acc / 3.0), torch.sqrt(err_y_acc / 3.0)).float()
        recon_box_int = float(_local_box_mean(recon_rms_pub, 9)[16:-16, 20:-20].mean().item())
        wrapped_d0 = f0 - _local_sample_bicubic(f2, xx - vs[0], yy - vs[1])
        wrapped_d0_rms = torch.sqrt(_local_box_mean(((wrapped_d0 * wrapped_d0) * wt_c).sum(dim=0), 9))
        wrapped_gate_int = float((0.10 * wrapped_d0_rms)[16:-16, 20:-20].mean().item())
        self.assertGreater(recon_box_int, res_a0.diagnostics["tau_unmix"])
        self.assertGreater(res_a0.diagnostics["mean_recon_rms"], res_a0.diagnostics["tau_unmix"])
        self.assertLess(
            recon_box_int,
            wrapped_gate_int * 0.70,
            f"Negative control weak: recon_box={recon_box_int:.2f} vs 0.10*wrapped_d0={wrapped_gate_int:.2f}",
        )

        # Fixed anchor_idx == 0 code uses f1 (tau=+1, true d0_rms ~ 0) and cleanly flags bright unmix_residual!
        self.assertEqual(res_a0.fallback_reason_counts["dark_smoke"], 0)
        self.assertEqual(res_a0.fallback_reason_counts["clipped_highlights"], 0)
        self.assertGreater(
            res_a0.fallback_reason_counts["unmix_residual"],
            100,
            f"anchor_idx==0 did not flag unmix_residual! diag={res_a0.diagnostics}",
        )
        self.assertGreater(
            int(res_a0.fallback_reasons["unmix_residual"][16:-16, 20:-20].sum().item()),
            100,
            f"anchor_idx==0 interior unmix_residual too small! diag={res_a0.diagnostics}",
        )

    def test_pass2_mustfix2_finite_1e20_image_input_mode4_all_outputs_finite(self):
        """Pass-2 MUST-FIX #2: Finite 1e20 image values in Mode 4 CG must NOT overflow to NaN
        in rendered, L1_anchor, L2_anchor, L1_at_s, or L2_at_s!"""
        seq = make_see_through_sequence(
            H=48, W=64, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0
        )
        frames_huge = [f.clone() for f in seq["frames"]]
        frames_huge[1][0, 20:24, 28:32] = 1e20
        res = draw_see_through(
            frames_huge, 0.5, "separate", seq["v_scene_fwd"], seq["v_veil_fwd"],
            anchor_idx=1, intensity_range=1023.0,
        )
        for name, tensor in (
            ("rendered", res.rendered),
            ("L1_anchor", res.L1_anchor),
            ("L2_anchor", res.L2_anchor),
            ("L1_at_s", res.L1_at_s),
            ("L2_at_s", res.L2_at_s),
        ):
            self.assertIsNotNone(tensor)
            self.assertTrue(bool(torch.isfinite(tensor).all()), f"Mode 4 {name} leaked NaN/Inf on finite 1e20 pixel!")

    def test_pass2_bright_unmix_residual_split_and_polish_checks(self):
        """Pass-2 Polish: Bright nonlinear unmixing failure reports under 'unmix_residual' (NOT 'dark_smoke'),
        hands off to Mode 3; detect_fold rejects NaN grid_spacing & large cell_size finiteness; sequence-wide
        scale inference handles a dark/NaN anchor; local variance near black_floor distinguishes textured dark
        layers from flat crushed dark smoke (pure public API, zero private helper imports)."""

        # 1. Bright nonlinear multiplicative modulation (mean > mid-grey ~700, well below clip 938)
        H, W = 64, 80
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        vs = torch.zeros((2, H, W)); vs[0] = 3.0
        vv = torch.zeros((2, H, W)); vv[0] = -3.0
        bright_frames = []
        for idx in range(4):
            tau = float(idx - 1)
            # High-mean bright textured scene (~700 +- 110) multiplied by a moving bright haze mask (mean stays ~680!)
            s_y = 700.0 + 110.0 * torch.sin((xx - 3.0 * tau) * 0.45) * torch.cos(yy * 0.35)
            s_uv = torch.full((2, H, W), 512.0)
            S_t = torch.cat([s_y.unsqueeze(0), s_uv], dim=0)
            # Moving multiplicative attenuator pulling locally toward bright grey 620 (stays strictly in bright half > 501!)
            mod = (0.85 * torch.exp(-(((xx + 3.0 * tau - 40.0) / 14.0) ** 2 + ((yy - 32.0) / 14.0) ** 2))).clamp(0.0, 0.9)
            img = (1.0 - mod).unsqueeze(0) * S_t + mod.unsqueeze(0) * 620.0
            bright_frames.append(img.clamp(520.0, 900.0))

        res4 = draw_see_through(bright_frames, 0.5, "separate", vs, vv, anchor_idx=1, noise_scale=2.0)
        res3 = draw_see_through(bright_frames, 0.5, "bending_sheet", vs, vv, anchor_idx=1, noise_scale=2.0)
        self.assertGreater(
            res4.fallback_reason_counts["unmix_residual"],
            50,
            f"Bright nonlinear failure missed by unmix_residual! counts={res4.fallback_reason_counts}",
        )
        self.assertEqual(
            res4.fallback_reason_counts["dark_smoke"],
            0,
            f"Bright nonlinear failure wrongly labeled dark_smoke! counts={res4.fallback_reason_counts}",
        )
        fb = res4.separate_fallback_mask
        self.assertTrue(torch.allclose(res4.rendered[:, fb], res3.rendered[:, fb], atol=1e-4))

        # 2. Polish: detect_fold rejects grid_spacing=NaN and flags single NaN inside cell_size=12 (144 px!)
        own_big = torch.ones((24, 24), dtype=torch.long)
        u_big = torch.zeros((2, 24, 24), dtype=torch.float32)
        with self.assertRaises(ValueError):
            detect_fold(u_big, own_big, grid_spacing=float("nan"))
        u_big[0, 3, 3] = float("nan")  # 1 NaN in 12x12 = 144 px -> valid ratio = 143/144 = 0.993 > 0.99!
        r_cs12 = detect_fold(u_big, own_big, grid_spacing=1.0, cell_size=12)
        self.assertFalse(bool(r_cs12.interior_mask[0, 0].item()), "1 NaN inside 12x12 cell slipped past finiteness check!")

        # 3. Polish (public-API behavioral variance check): valid additive 2-layer textured dark scene
        #    with local mean near black_floor (mean=72 <= 64 + 6*2 = 76) yet strong texture variance
        #    (local std ~= 22 > 12) MUST NOT falsely trigger dark_smoke, whereas an identical-mean flat
        #    dark negative control (std == 0) MUST trigger dark_smoke!
        uv_mid = torch.full((2, H, W), 512.0)
        dark_tex_frames = []
        for idx in range(4):
            tau = float(idx - 1)
            l1_y = 36.0 + 22.0 * torch.sin((xx - 3.0 * tau) * 0.50)
            l2_y = 36.0 + 22.0 * torch.cos((yy - 3.0 * tau) * 0.50)
            dark_tex_frames.append(torch.cat([(l1_y + l2_y).unsqueeze(0), uv_mid], dim=0))
        vs_dt = torch.zeros((2, H, W)); vs_dt[0] = 3.0
        vv_dt = torch.zeros((2, H, W)); vv_dt[1] = 3.0
        res_dark_tex = draw_see_through(
            dark_tex_frames, 0.5, "separate", vs_dt, vv_dt, anchor_idx=1, noise_scale=2.0, bit_depth=10
        )
        self.assertEqual(
            int(res_dark_tex.fallback_reasons["dark_smoke"][16:-16, 16:-16].sum().item()),
            0,
            f"Textured near-black 2-layer scene falsely triggered dark_smoke (local variance collapsed): "
            f"counts={res_dark_tex.fallback_reason_counts}",
        )
        dark_flat_frames = [torch.cat([torch.full((1, H, W), 72.0), uv_mid], dim=0) for _ in range(4)]
        res_dark_flat = draw_see_through(
            dark_flat_frames, 0.5, "separate", vs_dt, vv_dt, anchor_idx=1, noise_scale=2.0, bit_depth=10
        )
        self.assertGreater(
            int(res_dark_flat.fallback_reasons["dark_smoke"][16:-16, 16:-16].sum().item()),
            1000,
            "Negative control failed: same-mean flat dark scene near black_floor must trigger dark_smoke",
        )

        # 4. Polish: sequence-wide scale inference with an all-NaN / dark anchor frame still infers 10-bit from neighbors
        seq10 = make_see_through_sequence(H=48, W=64, veil_share=0.50, v_scene=(3.0, 0.0), v_veil=(-3.0, 0.0), grain_sigma=2.0)
        f_nan_anchor = [f.clone() for f in seq10["frames"]]
        f_nan_anchor[1].fill_(float("nan"))
        out_na = draw_see_through(f_nan_anchor, 0.5, "separate", seq10["v_scene_fwd"], seq10["v_veil_fwd"], anchor_idx=1)
        self.assertEqual(out_na.diagnostics["scale_max"], 1023.0)
        self.assertTrue(bool(torch.isfinite(out_na.rendered).all()))


if __name__ == "__main__":
    unittest.main(verbosity=2)
