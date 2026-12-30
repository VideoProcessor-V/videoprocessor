"""Wave 2 Independent Adversarial Red-Team CPU Tests for stations.lit_rim_thin_lock.

Written strictly blind from upstream written specs, first-principles signal/PDE physics,
the public API contract (`lit_rim_thin_lock_api.txt`), and real `contracts.py` types.
Pure CPU execution only (`CUDA_VISIBLE_DEVICES="-1"`), zero GPU/CUDA usage, and
mandatory same-input negative controls in every protection/quality test (Rule 3).
"""

from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

from dataclasses import dataclass
import math
import sys
import unittest
from typing import Sequence, Tuple

BASE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if BASE_DIR not in sys.path:
    sys.path.insert(0, BASE_DIR)

import torch
import torch.nn.functional as F

from contracts import (
    FrameCutState,
    FrameThingMotion,
    ThingMotionOutput,
    ThingsOrderOutput,
)
from stations.lit_rim_thin_lock import (
    PATCH_CLASS_A_ONLY,
    PATCH_CLASS_B_ONLY,
    PATCH_CLASS_BOTH,
    PATCH_CLASS_NEITHER,
    RIM_DEFAULT_W_PSF_PX,
    TGV2_DEFAULT_ITERS,
    build_patch_lock_pair,
    compute_rim_ramp,
    fetch_patch_lock_single_frame,
    resolve_patch_lock_at_s,
    run_thin_guard,
    run_with_rounds,
    solve_bend_field_tgv2,
    thin_guard_tangent_strip_guess,
)


def _render_bar_or_cylinder(
    h: int,
    w: int,
    angle_deg: float,
    width_px: float,
    bg: float,
    fg: float,
    center_xy: Tuple[float, float],
    profile: str = "flat_bar",
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Render an anti-aliased bar or smooth shaded cylinder of exact `width_px`.

    Returns `(image, signed_perp_dist)`.
    """
    ys, xs = torch.meshgrid(
        torch.arange(h, dtype=torch.float32),
        torch.arange(w, dtype=torch.float32),
        indexing="ij",
    )
    theta = math.radians(angle_deg)
    nx = -math.sin(theta)
    ny = math.cos(theta)
    signed_d = (xs - center_xy[0]) * nx + (ys - center_xy[1]) * ny
    abs_d = torch.abs(signed_d)
    half_w = 0.5 * width_px
    if profile == "flat_bar":
        cov = torch.clamp(half_w + 0.5 - abs_d, 0.0, 1.0)
    elif profile == "parabolic_cylinder":
        u = abs_d / max(half_w, 1e-6)
        cov = torch.clamp(1.0 - u * u, 0.0, 1.0)
    else:
        raise ValueError(f"Unknown profile: {profile}")
    return bg + (fg - bg) * cov, signed_d


def _naive_jacobi_inpaint(
    u_init: torch.Tensor,
    owner_mask: torch.Tensor,
    unknown_mask: torch.Tensor,
    n_iters: int,
) -> torch.Tensor:
    """Single-scale 4-neighbor Jacobi Laplace iteration (negative control for large holes)."""
    u = u_init.clone()
    hole = owner_mask & unknown_mask
    u[:, ~owner_mask] = 0.0
    u[:, hole] = 0.0
    for _ in range(n_iters):
        u_pad = F.pad(u.unsqueeze(0), (1, 1, 1, 1), mode="replicate").squeeze(0)
        avg = 0.25 * (
            u_pad[:, 1:-1, :-2]
            + u_pad[:, 1:-1, 2:]
            + u_pad[:, :-2, 1:-1]
            + u_pad[:, 2:, 1:-1]
        )
        u = torch.where(hole.unsqueeze(0), avg, u)
    return u


def _naive_unwidth_gated_steger_mask(
    luma: torch.Tensor,
    sigma: float = 1.4,
    min_curv: float = 0.02,
) -> torch.Tensor:
    """Naive 2nd-derivative ridge detector without cross-sectional width_px gate (negative control)."""
    rad = int(math.ceil(3.5 * sigma))
    coords = torch.arange(-rad, rad + 1, dtype=torch.float32)
    g = torch.exp(-0.5 * (coords / sigma) ** 2)
    g = g / g.sum()
    img4 = luma.unsqueeze(0).unsqueeze(0)
    smooth = F.conv2d(img4, g.view(1, 1, 1, -1), padding=(0, rad))
    smooth = F.conv2d(smooth, g.view(1, 1, -1, 1), padding=(rad, 0)).squeeze(0).squeeze(0)

    sp = F.pad(smooth.unsqueeze(0).unsqueeze(0), (1, 1, 1, 1), mode="replicate").squeeze(0).squeeze(0)
    ix = 0.5 * (sp[1:-1, 2:] - sp[1:-1, :-2])
    iy = 0.5 * (sp[2:, 1:-1] - sp[:-2, 1:-1])
    ixx = sp[1:-1, 2:] - 2.0 * sp[1:-1, 1:-1] + sp[1:-1, :-2]
    iyy = sp[2:, 1:-1] - 2.0 * sp[1:-1, 1:-1] + sp[:-2, 1:-1]
    ixy = 0.25 * (sp[2:, 2:] - sp[2:, :-2] - sp[:-2, 2:] + sp[:-2, :-2])

    # Dominant Hessian eigenvector (normal direction) for bright ridge (lambda < 0).
    trace = ixx + iyy
    diff = ixx - iyy
    disc = torch.sqrt(diff * diff + 4.0 * ixy * ixy + 1e-12)
    lam_min = 0.5 * (trace - disc)
    nx = 2.0 * ixy
    ny = lam_min - ixx
    norm = torch.hypot(nx, ny)
    use_fallback = norm < 1e-6
    nx = torch.where(use_fallback, torch.where(ixx <= iyy, torch.ones_like(nx), torch.zeros_like(nx)), nx / torch.clamp(norm, min=1e-6))
    ny = torch.where(use_fallback, torch.where(ixx <= iyy, torch.zeros_like(ny), torch.ones_like(ny)), ny / torch.clamp(norm, min=1e-6))

    in_n = ix * nx + iy * ny
    inn = ixx * nx * nx + 2.0 * ixy * nx * ny + iyy * ny * ny
    t_off = -in_n / torch.where(inn.abs() > 1e-9, inn, torch.full_like(inn, -1e-9))
    resp = (sigma * sigma) * (-inn)
    return (inn < 0.0) & (resp >= min_curv) & (t_off.abs() <= 0.55)


@dataclass
class _SyntheticOwnerMap:
    """Realistic Station 3 OwnerData container matching contracts.py:112."""

    va: torch.Tensor
    vb: torch.Tensor
    trust: torch.Tensor
    D: torch.Tensor
    n: int
    pairwise_order: torch.Tensor
    ej: torch.Tensor
    ek: torch.Tensor
    s: torch.Tensor
    q: torch.Tensor
    wa: torch.Tensor
    wb: torch.Tensor


@dataclass
class _SpatialOnlyOwnerMap:
    """Spatial-only subset of OwnerData (`D`, `va`, `vb`, `trust`, `wa`, `wb`) to isolate label-ID merge."""

    va: torch.Tensor
    vb: torch.Tensor
    trust: torch.Tensor
    D: torch.Tensor
    wa: torch.Tensor
    wb: torch.Tensor


class TestWave2PatchLockFastMover(unittest.TestCase):
    """Case 1 — Item 6 `patch_lock`: fast mover exceeding its own width (`|v| = 3 * width`)."""

    @staticmethod
    def _eval_analytic_fast_mover_scene(
        h: int,
        w: int,
        s: float,
        x0_center: float = 11.5,
        y_lo: int = 9,
        y_hi: int = 23,
        mover_width: float = 4.0,
        vx_fg: float = 12.0,
        vy_fg: float = 0.0,
        vx_bg: float = 0.0,
        vy_bg: float = 0.0,
    ) -> Tuple[torch.Tensor, torch.Tensor]:
        """Exact analytic ground-truth `(frame [3, H, W], fg_mask [H, W])` at moment `s`."""
        ys, xs = torch.meshgrid(
            torch.arange(h, dtype=torch.float32),
            torch.arange(w, dtype=torch.float32),
            indexing="ij",
        )
        # Contrasting textured background in [0.06, 0.28].
        xb = xs - s * vx_bg
        yb = ys - s * vy_bg
        bg0 = 0.17 + 0.06 * torch.sin(2.0 * math.pi * xb / 6.0) * torch.cos(2.0 * math.pi * yb / 6.0)
        bg1 = 0.15 + 0.05 * torch.cos(2.0 * math.pi * (xb + yb) / 7.0)
        bg2 = 0.19 - 0.05 * torch.sin(2.0 * math.pi * (xb - yb) / 8.0)
        bg = torch.stack((bg0, bg1, bg2), dim=0)

        # Bright textured foreground mover in [0.72, 0.96] at x_0 + s * v_fg.
        cx_s = x0_center + s * vx_fg
        cy_center = 0.5 * (y_lo + y_hi - 1) + s * vy_fg
        half_h = 0.5 * (y_hi - y_lo)
        fg_mask = ((xs - cx_s).abs() < 0.5 * mover_width) & ((ys - cy_center).abs() < half_h)

        xm = xs - s * vx_fg
        ym = ys - s * vy_fg
        fg0 = 0.84 + 0.07 * torch.sin(2.0 * math.pi * xm / 4.0) + 0.04 * torch.cos(2.0 * math.pi * ym / 5.0)
        fg1 = 0.80 + 0.06 * torch.cos(2.0 * math.pi * xm / 4.0) - 0.04 * torch.sin(2.0 * math.pi * ym / 5.0)
        fg2 = 0.88 - 0.06 * torch.sin(2.0 * math.pi * (xm + ym) / 5.0)
        fg = torch.stack((fg0, fg1, fg2), dim=0)

        frame = torch.where(fg_mask.unsqueeze(0), fg, bg)
        return frame, fg_mask

    @staticmethod
    def _naive_trapped_midpoint_fetch(
        frame_a: torch.Tensor,
        frame_b: torch.Tensor,
        fg_mid_mask: torch.Tensor,
        v_fg_mid_only_at_t05: torch.Tensor,
        v_bg_mid: torch.Tensor,
        fg_mask_a: torch.Tensor,
        fg_mask_b: torch.Tensor,
        s: float,
    ) -> torch.Tensor:
        """Negative control: zeroes v_fg_mid outside t=0.5 silhouette and traps fg at t=0.5."""
        _, h, w = frame_a.shape
        ys, xs = torch.meshgrid(
            torch.arange(h, dtype=torch.float32),
            torch.arange(w, dtype=torch.float32),
            indexing="ij",
        )
        # Trapped FG velocity (zeroed outside t=0.5) and static t=0.5 FG mask.
        v_fg_trapped = torch.where(fg_mid_mask.unsqueeze(0), v_fg_mid_only_at_t05, torch.zeros_like(v_fg_mid_only_at_t05))
        v_eff = torch.where(fg_mid_mask.unsqueeze(0), v_fg_trapped, v_bg_mid)

        # Background visibility at rest: occluded in A -> must pick B; occluded in B -> must pick A.
        default_choice = 0 if s <= 0.5 else 1
        bg_choice = torch.full((h, w), default_choice, dtype=torch.int64)
        bg_choice = torch.where(fg_mask_a & ~fg_mask_b, torch.ones_like(bg_choice), bg_choice)
        bg_choice = torch.where(fg_mask_b & ~fg_mask_a, torch.zeros_like(bg_choice), bg_choice)
        fg_choice = torch.full((h, w), default_choice, dtype=torch.int64)
        choice = torch.where(fg_mid_mask, fg_choice, bg_choice)

        dt = torch.where(choice == 0, torch.full((h, w), -s), torch.full((h, w), 1.0 - s))
        src_x = xs + dt * v_eff[0]
        src_y = ys + dt * v_eff[1]

        gx = 2.0 * src_x / max(w - 1, 1) - 1.0
        gy = 2.0 * src_y / max(h - 1, 1) - 1.0
        grid = torch.stack((gx, gy), dim=-1).unsqueeze(0)
        samp_a = F.grid_sample(frame_a.unsqueeze(0), grid, mode="bilinear", padding_mode="border", align_corners=True).squeeze(0)
        samp_b = F.grid_sample(frame_b.unsqueeze(0), grid, mode="bilinear", padding_mode="border", align_corners=True).squeeze(0)
        return torch.where((choice == 0).unsqueeze(0), samp_a, samp_b)

    def test_fast_mover_3x_width_preserved_all_moments_with_negative_control(self) -> None:
        h, w = 32, 48
        mover_width = 4.0
        vx_fg = 12.0  # |v| = 3 * width (12 cells/frame for a 4-cell-wide mover)

        frame_a, fg_mask_a = self._eval_analytic_fast_mover_scene(
            h, w, s=0.0, mover_width=mover_width, vx_fg=vx_fg
        )
        frame_b, fg_mask_b = self._eval_analytic_fast_mover_scene(
            h, w, s=1.0, mover_width=mover_width, vx_fg=vx_fg
        )
        _, fg_gt_mid = self._eval_analytic_fast_mover_scene(
            h, w, s=0.5, mover_width=mover_width, vx_fg=vx_fg
        )
        # Verify geometry: 4-cell mover at s=0.0 ([10..13]), s=0.5 ([16..19]), s=1.0 ([22..25]) are pairwise disjoint!
        self.assertEqual(int((fg_mask_a & fg_gt_mid).sum().item()), 0)
        self.assertEqual(int((fg_mask_b & fg_gt_mid).sum().item()), 0)

        # Real Station 4 contract: foreground motion is populated on each frame's foreground mask (0 on bg).
        v_fg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ab[0, fg_mask_a] = vx_fg
        v_fg_ba = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ba[0, fg_mask_b] = -vx_fg
        v_bg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_bg_ba = torch.zeros((2, h, w), dtype=torch.float32)

        pair = build_patch_lock_pair(
            v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_mask_a, fg_mask_b
        )

        moments_s = (0.2, 0.4, 0.5, 0.6, 0.8)
        for s in moments_s:
            gt_frame, gt_fg_mask = self._eval_analytic_fast_mover_scene(
                h, w, s=s, mover_width=mover_width, vx_fg=vx_fg
            )
            if s in (0.2, 0.8):
                # At s=0.2 ([12..15]) and s=0.8 ([20..23]), true mover has ZERO overlap with t=0.5 ([16..19])!
                self.assertEqual(
                    int((gt_fg_mask & fg_gt_mid).sum().item()),
                    0,
                    f"Geometry setup error: s={s} should be completely outside t=0.5 silhouette",
                )

            moment = resolve_patch_lock_at_s(pair, s)
            self.assertTrue(moment.zero_blend)
            drawn = fetch_patch_lock_single_frame(frame_a, frame_b, moment)

            # (a) Drawn mover area at x_0 + s * v_fg must be preserved (NOT trapped inside t=0.5 silhouette).
            gt_area = int(gt_fg_mask.sum().item())
            self.assertEqual(gt_area, 4 * 14)

            fg_shown_recall = float((moment.fg_shown & gt_fg_mask).sum().item()) / float(gt_area)
            bright_mover_mask = drawn.mean(dim=0) > 0.55
            drawn_mover_recall = float((bright_mover_mask & gt_fg_mask).sum().item()) / float(gt_area)

            self.assertGreaterEqual(
                fg_shown_recall,
                0.75,
                f"fg_shown lost fast mover at s={s}: recall={fg_shown_recall:.3f} (trapped at t=0.5?)",
            )
            self.assertGreaterEqual(
                drawn_mover_recall,
                0.75,
                f"Drawn image erased fast mover at s={s}: recall={drawn_mover_recall:.3f}",
            )

            # Ensure mover moved cleanly rather than smearing/ghosting across old positions.
            dilated_gt = (
                F.max_pool2d(gt_fg_mask.float().unsqueeze(0).unsqueeze(0), kernel_size=3, stride=1, padding=1)
                .squeeze(0)
                .squeeze(0)
                > 0.5
            )
            ghost_frac = float((bright_mover_mask & ~dilated_gt).sum().item()) / float(gt_area)
            self.assertLessEqual(
                ghost_frac,
                0.20,
                f"Fast mover left severe ghost outside true position at s={s}: ghost_frac={ghost_frac:.3f}",
            )

            # (b) Low RMSE against exact analytic shifted scene & shifted mover at ALL s.
            full_rmse = float(torch.sqrt((drawn - gt_frame).pow(2).mean()).item())
            mover_rmse = float(torch.sqrt((drawn[:, gt_fg_mask] - gt_frame[:, gt_fg_mask]).pow(2).mean()).item())
            self.assertLess(
                full_rmse,
                0.14,
                f"Full-frame RMSE too high at s={s}: {full_rmse:.4f}",
            )
            self.assertLess(
                mover_rmse,
                0.20,
                f"Mover-footprint RMSE too high at s={s}: {mover_rmse:.4f}",
            )

        # (c) Mandatory same-input negative control: zeroing v_fg_mid outside t=0.5 erases fast mover at s=0.2 & 0.8.
        v_fg_only_mid = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_only_mid[0, fg_gt_mid] = vx_fg
        for s_extreme in (0.2, 0.8):
            gt_frame_ex, gt_fg_ex = self._eval_analytic_fast_mover_scene(
                h, w, s=s_extreme, mover_width=mover_width, vx_fg=vx_fg
            )
            naive_drawn = self._naive_trapped_midpoint_fetch(
                frame_a, frame_b, fg_gt_mid, v_fg_only_mid, v_bg_ab, fg_mask_a, fg_mask_b, s_extreme
            )
            naive_bright = naive_drawn.mean(dim=0) > 0.55
            naive_recall = float((naive_bright & gt_fg_ex).sum().item()) / float(gt_fg_ex.sum().item())
            naive_mover_rmse = float(
                torch.sqrt((naive_drawn[:, gt_fg_ex] - gt_frame_ex[:, gt_fg_ex]).pow(2).mean()).item()
            )
            self.assertLess(
                naive_recall,
                0.15,
                f"Negative control should erase fast mover at s={s_extreme}, got recall={naive_recall:.3f}",
            )
            self.assertGreater(
                naive_mover_rmse,
                0.50,
                f"Negative control should suffer large mover RMSE at s={s_extreme}, got {naive_mover_rmse:.4f}",
            )

    def test_fast_mover_oblique_2d_over_panning_bg_and_mirror_symmetry(self) -> None:
        h, w = 36, 48
        vx_fg, vy_fg = 12.0, -4.0
        vx_bg, vy_bg = -2.0, 1.0

        frame_a, fg_a = self._eval_analytic_fast_mover_scene(
            h, w, s=0.0, y_lo=12, y_hi=26, mover_width=4.0, vx_fg=vx_fg, vy_fg=vy_fg, vx_bg=vx_bg, vy_bg=vy_bg
        )
        frame_b, fg_b = self._eval_analytic_fast_mover_scene(
            h, w, s=1.0, y_lo=12, y_hi=26, mover_width=4.0, vx_fg=vx_fg, vy_fg=vy_fg, vx_bg=vx_bg, vy_bg=vy_bg
        )

        v_fg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ab[0, fg_a] = vx_fg
        v_fg_ab[1, fg_a] = vy_fg
        v_fg_ba = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ba[0, fg_b] = -vx_fg
        v_fg_ba[1, fg_b] = -vy_fg

        v_bg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_bg_ab[0] = vx_bg
        v_bg_ab[1] = vy_bg
        v_bg_ba = -v_bg_ab.clone()

        pair_ab = build_patch_lock_pair(v_fg_ab, v_fg_ba, v_bg_ab, v_bg_ba, fg_a, fg_b)
        pair_ba = build_patch_lock_pair(v_fg_ba, v_fg_ab, v_bg_ba, v_bg_ab, fg_b, fg_a)

        for s in (0.2, 0.4, 0.5, 0.6, 0.8):
            _, gt_fg = self._eval_analytic_fast_mover_scene(
                h, w, s=s, y_lo=12, y_hi=26, mover_width=4.0, vx_fg=vx_fg, vy_fg=vy_fg, vx_bg=vx_bg, vy_bg=vy_bg
            )
            out_s = fetch_patch_lock_single_frame(frame_a, frame_b, resolve_patch_lock_at_s(pair_ab, s))
            recall = float(((out_s.mean(dim=0) > 0.55) & gt_fg).sum().item()) / float(gt_fg.sum().item())
            self.assertGreaterEqual(recall, 0.75, f"2D oblique fast mover lost at s={s}: recall={recall:.3f}")

        # Time-reversal mirror symmetry must remain intact on fast movers.
        for s_lo, s_hi in ((0.25, 0.75), (0.2, 0.8), (0.4, 0.6)):
            m_ab = resolve_patch_lock_at_s(pair_ab, s_lo)
            m_ba = resolve_patch_lock_at_s(pair_ba, s_hi)
            self.assertTrue(torch.equal(m_ab.fg_shown, m_ba.fg_shown))
            img_ab = fetch_patch_lock_single_frame(frame_a, frame_b, m_ab)
            img_ba = fetch_patch_lock_single_frame(frame_b, frame_a, m_ba)
            self.assertLessEqual(float((img_ab - img_ba).abs().max().item()), 1e-5)


class TestWave2RoundsContractAndRealMerge(unittest.TestCase):
    """Case 2 — Entry #5 `rounds`: strict `original_evidence` + real `contracts.py` merge."""

    def test_missing_original_evidence_raises_in_mode_2_and_doubt_only(self) -> None:
        r1 = torch.ones((2, 8, 8), dtype=torch.float32)
        doubt_nonempty = torch.zeros((8, 8), dtype=torch.bool)
        doubt_nonempty[2:5, 2:5] = True
        doubt_empty = torch.zeros((8, 8), dtype=torch.bool)

        def valid_r2(
            prev: torch.Tensor, mask: torch.Tensor, original_evidence: torch.Tensor
        ) -> torch.Tensor:
            if original_evidence is None:
                return prev
            return prev + original_evidence

        # Mode "2" / 2 without original_evidence MUST fail-closed with ValueError.
        for mode_2 in ("2", 2):
            with self.assertRaises(
                ValueError,
                msg=f"run_with_rounds(rounds_mode={mode_2!r}, original_evidence=None) must raise ValueError",
            ):
                run_with_rounds(lambda: r1.clone(), valid_r2, doubt_nonempty, mode_2, original_evidence=None)

        # Mode "doubt_only" without original_evidence MUST fail-closed with ValueError (non-empty and empty mask).
        for dm in (doubt_nonempty, doubt_empty):
            with self.assertRaises(
                ValueError,
                msg="run_with_rounds(rounds_mode='doubt_only', original_evidence=None) must raise ValueError",
            ):
                run_with_rounds(lambda: r1.clone(), valid_r2, dm, "doubt_only", original_evidence=None)

        # Mandatory negative control: rounds_mode="1" / 1 succeeds without original_evidence and never calls round2_fn.
        def forbidden_r2(*_args, **_kwargs):
            raise AssertionError("round2_fn must not run in rounds_mode='1'")

        for mode_1 in ("1", 1):
            res1 = run_with_rounds(lambda: r1.clone(), forbidden_r2, doubt_nonempty, mode_1, original_evidence=None)
            self.assertFalse(res1.round2_invoked)
            self.assertTrue(torch.equal(res1.output, r1))

    def test_round2_fn_signature_unable_to_accept_original_evidence_raises(self) -> None:
        r1 = torch.ones((2, 6, 6), dtype=torch.float32)
        orig_ev = torch.full((2, 6, 6), 3.0, dtype=torch.float32)
        doubt = torch.zeros((6, 6), dtype=torch.bool)
        doubt[1:4, 1:4] = True

        bad_r2_fns = [
            lambda prev, mask: prev,   # 2 positional args only -> silently drops original_evidence if called!
            lambda prev: prev,         # 1 positional arg only
            lambda: r1,                # 0 args
        ]
        for mode in ("2", "doubt_only"):
            for bad_fn in bad_r2_fns:
                with self.assertRaises(
                    ValueError,
                    msg=f"round2_fn without original_evidence parameter must raise ValueError in mode={mode!r}",
                ):
                    run_with_rounds(
                        lambda: r1.clone(),
                        bad_fn,
                        doubt,
                        mode,
                        original_evidence=orig_ev,
                    )

        # Positive controls: explicit 3-arg positional and keyword-only `original_evidence` both succeed.
        def r2_pos3(prev: torch.Tensor, _mask: torch.Tensor, original_evidence: torch.Tensor) -> torch.Tensor:
            return prev + original_evidence

        def r2_kwonly(prev: torch.Tensor, _mask: torch.Tensor, *, original_evidence: torch.Tensor) -> torch.Tensor:
            return prev + 2.0 * original_evidence

        res_pos = run_with_rounds(lambda: r1.clone(), r2_pos3, doubt, "2", original_evidence=orig_ev)
        self.assertTrue(torch.equal(res_pos.output, r1 + orig_ev))

        res_kw = run_with_rounds(lambda: r1.clone(), r2_kwonly, doubt, "doubt_only", original_evidence=orig_ev)
        self.assertTrue(torch.equal(res_kw.output[:, ~doubt], r1[:, ~doubt]))
        self.assertTrue(torch.equal(res_kw.output[:, doubt], (r1 + 2.0 * orig_ev)[:, doubt]))

    def _build_r1_r2_real_contracts(
        self,
    ) -> Tuple[
        Tuple[FrameCutState, FrameThingMotion],
        Tuple[FrameCutState, FrameThingMotion],
        torch.Tensor,
    ]:
        h, w = 12, 16
        h4, w4 = 2 * h, 2 * w
        doubt = torch.zeros((h, w), dtype=torch.bool)
        doubt[4:12, 8:16] = True  # Bottom-right quadrant + middle right.

        # Component topology:
        # - Thing A: [1:4, 1:5] strictly inside ~doubt -> R1 ID = 1, R2 permuted ID = 3
        # - Thing B: [1:4, 9:12] in ~doubt + [4:7, 9:12] in doubt -> R1 ID = 2, R2 permuted ID = 1
        # - Thing C: [8:11, 11:15] strictly inside doubt -> R1 missed (ID = 0), R2 discovered with ID = 2!
        d_r1 = torch.zeros((h, w), dtype=torch.int64)
        d_r1[1:4, 1:5] = 1
        d_r1[1:7, 9:12] = 2

        d_r2 = torch.zeros((h, w), dtype=torch.int64)
        d_r2[1:4, 1:5] = 3
        d_r2[1:7, 9:12] = 1
        d_r2[8:11, 11:15] = 2

        # Round 1 OwnerData: K1 = 3 components (0=bg, 1=A, 2=B), (3, 3) pairwise order matrix, E1 = 2 edges.
        owner_r1 = _SyntheticOwnerMap(
            va=torch.full((2, h, w), 1.5, dtype=torch.float32),
            vb=torch.full((2, h, w), -1.5, dtype=torch.float32),
            trust=torch.full((h, w), 0.85, dtype=torch.float32),
            D=d_r1,
            n=3,
            pairwise_order=torch.tensor(
                [[0.0, -1.0, -1.0], [1.0, 0.0, 0.5], [1.0, -0.5, 0.0]], dtype=torch.float32
            ),
            ej=torch.tensor([0, 1], dtype=torch.int64),
            ek=torch.tensor([1, 2], dtype=torch.int64),
            s=torch.tensor([0.9, 0.8, 0.7], dtype=torch.float32),
            q=torch.tensor([1.0, 0.9, 0.8], dtype=torch.float32),
            wa=torch.full((2, h, w), 0.25, dtype=torch.float32),
            wb=torch.full((2, h, w), -0.25, dtype=torch.float32),
        )

        # Round 2 OwnerData: K2 = 5 components, (5, 5) pairwise order matrix, E2 = 6 edges,
        # plus hostile NaN values on ~doubt in continuous fields to prove 0.0-ULP ~doubt protection!
        va_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        va_r2[:, doubt] = 6.25
        vb_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        vb_r2[:, doubt] = -6.25
        trust_r2 = torch.full((h, w), float("nan"), dtype=torch.float32)
        trust_r2[doubt] = 0.95
        wa_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        wa_r2[:, doubt] = 0.75
        wb_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        wb_r2[:, doubt] = -0.75

        owner_r2 = _SyntheticOwnerMap(
            va=va_r2,
            vb=vb_r2,
            trust=trust_r2,
            D=d_r2,
            n=5,
            pairwise_order=torch.ones((5, 5), dtype=torch.float32) * 0.25,
            ej=torch.tensor([0, 0, 1, 1, 2, 3], dtype=torch.int64),
            ek=torch.tensor([1, 2, 2, 3, 4, 4], dtype=torch.int64),
            s=torch.linspace(0.5, 0.9, 5),
            q=torch.linspace(0.6, 1.0, 5),
            wa=wa_r2,
            wb=wb_r2,
        )

        fg_r1 = d_r1 > 0
        fg_r2 = d_r2 > 0
        fg4_r1 = fg_r1.repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)
        fg4_r2 = ~fg4_r1  # Flipped everywhere on ~doubt_4k to verify 4K full-res mask preservation!

        mats_r1 = (
            torch.full((h, w), 1.25, dtype=torch.float16),
            torch.full((h, w), 2.5, dtype=torch.float16),
            torch.full((h, w), 0.5, dtype=torch.float16),
            torch.full((h, w), 0.75, dtype=torch.float16),
            torch.full((2, h, w), 3.0, dtype=torch.float32),
            torch.full((2, h, w), -3.0, dtype=torch.float32),
        )
        mats_r2 = (
            torch.full((h, w), -9.0, dtype=torch.float16),
            torch.full((h, w), -8.0, dtype=torch.float16),
            torch.full((h, w), -7.0, dtype=torch.float16),
            torch.full((h, w), -6.0, dtype=torch.float16),
            va_r2.clone(),
            vb_r2.clone(),
        )

        fix_y0_r1 = torch.linspace(10.0, 500.0, h4 * w4, dtype=torch.float32).reshape(h4, w4)
        fix_y0_r2 = torch.full((h4, w4), float("nan"), dtype=torch.float32)
        doubt4 = doubt.repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)
        fix_y0_r2[doubt4] = 777.0

        cut_r1 = FrameCutState(
            frame_idx=10,
            owner_map=owner_r1,
            fg=fg_r1,
            fg4_pre_pull=fg4_r1,
            zone=fg_r1.clone(),
            un=torch.zeros((h, w), dtype=torch.bool),
            bar=torch.zeros((h, w), dtype=torch.bool),
            barp=0.0,
            wa=owner_r1.wa.clone(),
            wb=owner_r1.wb.clone(),
            sc=1.25,
            unk=torch.zeros((h, w), dtype=torch.bool),
            mats=mats_r1,
            low="",
            unsure_pct=18.0,
            fix_Y0=fix_y0_r1,
        )
        cut_r2 = FrameCutState(
            frame_idx=10,
            owner_map=owner_r2,
            fg=fg_r2,
            fg4_pre_pull=fg4_r2,
            zone=fg_r2.clone(),
            un=torch.ones((h, w), dtype=torch.bool),
            bar=torch.zeros((h, w), dtype=torch.bool),
            barp=0.0,
            wa=wa_r2.clone(),
            wb=wb_r2.clone(),
            sc=1.35,
            unk=torch.ones((h, w), dtype=torch.bool),
            mats=mats_r2,
            low="",
            unsure_pct=4.0,
            fix_Y0=fix_y0_r2,
        )

        # FrameThingMotion with mismatched variable-length stiff_models lists (len=2 vs len=4)!
        ma_r1 = torch.randn((2, h, w), dtype=torch.float32)
        mb_r1 = torch.randn((2, h, w), dtype=torch.float32)
        ma_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        mb_r2 = torch.full((2, h, w), float("nan"), dtype=torch.float32)
        ma_r2[:, doubt] = 14.5
        mb_r2[:, doubt] = -14.5

        mot_r1 = FrameThingMotion(
            frame_idx=10,
            ma=ma_r1,
            mb=mb_r1,
            stiff_models=[
                torch.tensor([4.0, 0.0, 0.0, 1.0], dtype=torch.float32),
                torch.tensor([-2.0, 1.0, 0.05, 1.0], dtype=torch.float32),
            ],
            thrown_pct=3.5,
            repaired_applied=False,
            unconfirmed_mask=torch.zeros((h, w), dtype=torch.bool),
        )
        mot_r2 = FrameThingMotion(
            frame_idx=10,
            ma=ma_r2,
            mb=mb_r2,
            stiff_models=[
                torch.tensor([4.1, 0.0, 0.0, 1.0], dtype=torch.float32),
                torch.tensor([-2.1, 1.0, 0.05, 1.0], dtype=torch.float32),
                torch.tensor([8.0, -3.0, 0.0, 1.0], dtype=torch.float32),
                torch.tensor([1.0, 2.0, -0.02, 0.98], dtype=torch.float32),
            ],
            thrown_pct=1.2,
            repaired_applied=True,
            unconfirmed_mask=torch.ones((h, w), dtype=torch.bool),
        )

        return (cut_r1, mot_r1), (cut_r2, mot_r2), doubt

    def test_real_contracts_doubt_mask_merge_mismatched_stiff_models_and_pairwise_order(self) -> None:
        torch.manual_seed(20261230)
        (cut_r1, mot_r1), (cut_r2, mot_r2), doubt = self._build_r1_r2_real_contracts()
        doubt4 = doubt.repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)
        orig_evidence = {"F_raw": torch.randn((3, 12, 16)), "G_raw": torch.randn((3, 12, 16))}

        # Snapshot R1 tensors for strict 0.0-ULP checks.
        r1_ma_snap = mot_r1.ma.clone()
        r1_mb_snap = mot_r1.mb.clone()
        r1_wa_snap = cut_r1.wa.clone()
        r1_d_snap = cut_r1.owner_map.D.clone()
        r1_fg4_snap = cut_r1.fg4_pre_pull.clone()
        r1_fix_y0_snap = cut_r1.fix_Y0.clone()

        # First verify standalone `FrameThingMotion` merge via public `run_with_rounds` does not crash
        # on variable-length `stiff_models` (2 vs 4).
        res_mot_only = run_with_rounds(
            lambda: mot_r1,
            lambda _r1_c, _m, original_evidence: mot_r2,
            doubt,
            rounds_mode="doubt_only",
            original_evidence=orig_evidence,
        )
        self.assertTrue(res_mot_only.round2_invoked)
        m_mot_only = res_mot_only.output
        self.assertIsInstance(m_mot_only, FrameThingMotion)
        self.assertTrue(torch.equal(m_mot_only.ma[:, ~doubt], r1_ma_snap[:, ~doubt]))
        self.assertTrue((m_mot_only.ma[:, doubt] == 14.5).all())
        self.assertIsInstance(m_mot_only.stiff_models, list)

        # Also wrap in real station output contracts ThingsOrderOutput & ThingMotionOutput.
        order_r1 = ThingsOrderOutput(cuts_final={10: cut_r1}, cuts_round0={10: cut_r1})
        order_r2 = ThingsOrderOutput(cuts_final={10: cut_r2}, cuts_round0={10: cut_r2})
        tm_out_r1 = ThingMotionOutput(motions={10: mot_r1})
        tm_out_r2 = ThingMotionOutput(motions={10: mot_r2})

        def r2_real_contracts(_r1_bundle, _active_doubt, original_evidence):
            self.assertIsInstance(original_evidence, dict)
            self.assertTrue(torch.equal(original_evidence["F_raw"], orig_evidence["F_raw"]))
            self.assertTrue(torch.equal(original_evidence["G_raw"], orig_evidence["G_raw"]))
            return (order_r2, tm_out_r2)

        res = run_with_rounds(
            lambda: (order_r1, tm_out_r1),
            r2_real_contracts,
            doubt,
            "doubt_only",
            original_evidence=orig_evidence,
        )
        self.assertTrue(res.round2_invoked)
        merged_order, merged_tm = res.output
        self.assertIsInstance(merged_order, ThingsOrderOutput)
        self.assertIsInstance(merged_tm, ThingMotionOutput)
        m_cut = merged_order.cuts_final[10]
        m_mot = merged_tm.motions[10]

        # Direct public `run_with_rounds` on `(FrameCutState, FrameThingMotion)` tuple must also match cleanly.
        res_pair_direct = run_with_rounds(
            lambda: (cut_r1, mot_r1),
            lambda _r1_c, _m, original_evidence: (cut_r2, mot_r2),
            doubt,
            rounds_mode="doubt_only",
            original_evidence=orig_evidence,
        )
        self.assertTrue(res_pair_direct.round2_invoked)
        m_cut_direct, m_mot_direct = res_pair_direct.output
        self.assertTrue(torch.equal(m_mot_direct.ma, m_mot.ma))
        self.assertTrue(torch.equal(m_cut_direct.owner_map.D, m_cut.owner_map.D))

        # 1. ~doubt_mask MUST remain 0.0-ULP bit-for-bit identical to Round 1 (zero NaN leakage, zero 4K corruption).
        self.assertTrue(torch.equal(m_mot.ma[:, ~doubt], r1_ma_snap[:, ~doubt]))
        self.assertTrue(torch.equal(m_mot.mb[:, ~doubt], r1_mb_snap[:, ~doubt]))
        self.assertTrue(torch.equal(m_cut.wa[:, ~doubt], r1_wa_snap[:, ~doubt]))
        self.assertTrue(torch.equal(m_cut.owner_map.va[:, ~doubt], cut_r1.owner_map.va[:, ~doubt]))
        self.assertTrue(torch.equal(m_cut.fg[~doubt], cut_r1.fg[~doubt]))
        self.assertTrue(torch.equal(m_cut.fg4_pre_pull[~doubt4], r1_fg4_snap[~doubt4]))
        self.assertTrue(torch.equal(m_cut.fix_Y0[~doubt4], r1_fix_y0_snap[~doubt4]))
        self.assertEqual(m_cut.mats[0].dtype, torch.float16)
        self.assertTrue(torch.equal(m_cut.mats[0][~doubt], cut_r1.mats[0][~doubt]))

        # 2. doubt_mask MUST take Round 2 values across half-res and 4K full-res spatial maps.
        self.assertTrue((m_mot.ma[:, doubt] == 14.5).all())
        self.assertTrue((m_mot.mb[:, doubt] == -14.5).all())
        self.assertTrue((m_cut.wa[:, doubt] == 0.75).all())
        self.assertTrue((m_cut.owner_map.va[:, doubt] == 6.25).all())
        self.assertTrue(torch.equal(m_cut.fg[doubt], cut_r2.fg[doubt]))
        self.assertTrue(torch.equal(m_cut.fg4_pre_pull[doubt4], cut_r2.fg4_pre_pull[doubt4]))
        self.assertTrue((m_cut.fix_Y0[doubt4] == 777.0).all())
        self.assertIsInstance(m_mot.stiff_models, list)
        self.assertGreaterEqual(len(m_mot.stiff_models), 2)
        self.assertTrue(torch.equal(m_mot.stiff_models[0], mot_r1.stiff_models[0]))
        self.assertTrue(torch.equal(m_mot.stiff_models[1], mot_r1.stiff_models[1]))
        self.assertEqual(m_cut.owner_map.pairwise_order.ndim, 2)
        self.assertEqual(m_cut.owner_map.pairwise_order.shape[0], m_cut.owner_map.pairwise_order.shape[1])
        self.assertTrue(bool(torch.isfinite(m_cut.owner_map.pairwise_order).all()))

    def test_real_contracts_doubt_mask_merge_same_k_pairwise_order_nonspatial_shape(self) -> None:
        (cut_r1, _), (cut_r2, _), doubt = self._build_r1_r2_real_contracts()
        # Even when K1 == K2 == 4 so Round 1 and Round 2 `(K, K)` shapes match each other,
        # `(4, 4)` is a non-spatial pairwise order matrix (NOT `(H, W) = (12, 16)`) and must not crash!
        cut_r1.owner_map.n = 4
        cut_r1.owner_map.pairwise_order = torch.zeros((4, 4), dtype=torch.float32)
        cut_r1.owner_map.ej = torch.tensor([0, 1, 2], dtype=torch.int64)
        cut_r1.owner_map.ek = torch.tensor([1, 2, 3], dtype=torch.int64)
        cut_r1.owner_map.s = torch.ones(4, dtype=torch.float32)
        cut_r1.owner_map.q = torch.ones(4, dtype=torch.float32)

        cut_r2.owner_map.n = 4
        cut_r2.owner_map.pairwise_order = torch.ones((4, 4), dtype=torch.float32) * 0.5
        cut_r2.owner_map.ej = torch.tensor([0, 1, 2], dtype=torch.int64)
        cut_r2.owner_map.ek = torch.tensor([1, 2, 3], dtype=torch.int64)
        cut_r2.owner_map.s = torch.ones(4, dtype=torch.float32) * 0.5
        cut_r2.owner_map.q = torch.ones(4, dtype=torch.float32) * 0.5

        ev = {"raw": torch.ones((2, 12, 16), dtype=torch.float32)}
        res_cut = run_with_rounds(
            lambda: cut_r1,
            lambda _r1_c, _m, original_evidence: cut_r2,
            doubt,
            rounds_mode="doubt_only",
            original_evidence=ev,
        )
        self.assertTrue(res_cut.round2_invoked)
        m_cut = res_cut.output
        self.assertIsInstance(m_cut, FrameCutState)
        self.assertTrue(torch.equal(m_cut.wa[:, ~doubt], cut_r1.wa[:, ~doubt]))
        self.assertTrue((m_cut.wa[:, doubt] == 0.75).all())
        po_m = m_cut.owner_map.pairwise_order
        self.assertEqual(po_m.ndim, 2)
        self.assertEqual(po_m.shape[0], po_m.shape[1])
        self.assertGreaterEqual(po_m.shape[0], 4)
        # Non-doubt Thing A (ID=1) & Thing B (ID=2) pairwise order must stay 0.0 (from Round 1)!
        self.assertEqual(float(po_m[1, 2].item()), 0.0)
        # Remapped Round 2 component inside doubt_mask must retain Round 2's 0.5 pairwise score (not overwritten by R1 zeros!)
        new_id = int(m_cut.owner_map.D[doubt].max().item())
        self.assertGreater(new_id, 0)
        self.assertAlmostEqual(float(po_m[new_id, new_id].item()), 0.5, places=5)

    def test_real_ops_owner_data_and_nonlabel_contract_integers_clone_and_merge(self) -> None:
        """Real-seam test: real `ops.OwnerData` (plain class, 4D float32 `D (n,n,HC,WC)`) inside real
        `contracts.FrameCutState`, plus real `contracts.DrawingOutput` (`fr`, `idx`) & `RepairedFrameMotion.thing_map`."""
        import ops
        from contracts import DrawingOutput, RepairedFrameMotion

        h, w = 16, 16
        hc, wc = h // 4, w // 4
        doubt = torch.zeros((h, w), dtype=torch.bool)
        doubt[4:12, 4:12] = True
        doubt4 = doubt.repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)
        doubt_c = doubt.reshape(hc, 4, wc, 4).any(dim=(1, 3))

        def _make_real_cut(n_layers: int, fill_v: float, d_fill: float) -> FrameCutState:
            od = ops.OwnerData(
                va=torch.full((2, h, w), fill_v, dtype=torch.float32),
                vb=torch.full((2, h, w), -fill_v, dtype=torch.float32),
                trust=torch.ones((h, w), dtype=torch.float32),
                S4=torch.arange(4 * h * w, dtype=torch.int64).reshape(2 * h, 2 * w),
                D=torch.full((n_layers, n_layers, hc, wc), d_fill, dtype=torch.float32),
                a=torch.full((n_layers, 2, hc, wc), fill_v, dtype=torch.float32),
                b=torch.full((n_layers, 2, hc, wc), -fill_v, dtype=torch.float32),
                n=n_layers,
                ej=torch.full((h, w), abs(fill_v), dtype=torch.float32),
                ek=torch.full((h, w), abs(fill_v), dtype=torch.float32),
                s=6.0,
                q=torch.full((hc, wc), d_fill, dtype=torch.float32),
                wa=torch.full((2, hc, wc), fill_v * 0.5, dtype=torch.float32),
                wb=torch.full((2, hc, wc), -fill_v * 0.5, dtype=torch.float32),
            )
            fg = torch.zeros((h, w), dtype=torch.bool)
            fg[2:14, 2:14] = True
            return FrameCutState(
                frame_idx=1,
                owner_map=od,
                fg=fg,
                fg4_pre_pull=fg.repeat_interleave(2, 0).repeat_interleave(2, 1),
                zone=fg.clone(),
                un=torch.zeros((h, w), dtype=torch.bool),
                bar=torch.zeros((h, w), dtype=torch.bool),
                barp=0.0,
                wa=torch.full((2, h, w), fill_v * 0.5, dtype=torch.float32),
                wb=torch.full((2, h, w), -fill_v * 0.5, dtype=torch.float32),
                sc=6.0,
                unk=torch.zeros((h, w), dtype=torch.bool),
                mats=(
                    torch.zeros((h, w), dtype=torch.float16),
                    torch.ones((h, w), dtype=torch.float16),
                    torch.zeros((h, w), dtype=torch.float16),
                    torch.ones((h, w), dtype=torch.float16),
                    od.va.clone(),
                    od.vb.clone(),
                ),
                low="",
            )

        cut_r1 = _make_real_cut(n_layers=3, fill_v=2.0, d_fill=0.25)
        cut_r2 = _make_real_cut(n_layers=4, fill_v=9.0, d_fill=-0.75)
        ev = {"raw": torch.ones((2, h, w), dtype=torch.float32)}

        def r2_real(r1_copy: FrameCutState, m: torch.Tensor, original_evidence: Any) -> FrameCutState:
            # Hostile in-place mutation of cloned real OwnerData must NOT corrupt caller's cut_r1!
            r1_copy.owner_map.va.fill_(float("nan"))
            return cut_r2

        res = run_with_rounds(lambda: cut_r1, r2_real, doubt, "doubt_only", original_evidence=ev)
        self.assertIsInstance(res.output, FrameCutState)
        self.assertIsInstance(res.output.owner_map, ops.OwnerData)
        # Caller's cut_r1 must remain 0.0 ULP untouched despite hostile r2_real!
        self.assertTrue((cut_r1.owner_map.va == 2.0).all())
        # Merged real OwnerData keeps ~doubt exact from R1 and takes doubt from R2 (including 4D D on cells!)
        self.assertTrue((res.output.owner_map.va[:, ~doubt] == 2.0).all())
        self.assertTrue((res.output.owner_map.va[:, doubt] == 9.0).all())
        self.assertTrue((res.output.owner_map.wa[:, ~doubt_c] == 1.0).all())
        self.assertTrue((res.output.owner_map.wa[:, doubt_c] == 4.5).all())
        self.assertEqual(res.output.owner_map.D.ndim, 4)
        self.assertTrue((res.output.owner_map.D[:3, :3, ~doubt_c] == 0.25).all())
        self.assertTrue((res.output.owner_map.D[:, :, doubt_c] == -0.75).all())

        # Non-label contract 2D integer tensors (DrawingOutput.fr, idx) MUST merge elementwise (NEVER remapped!)
        dr1 = DrawingOutput(
            O=torch.zeros((2 * h, 2 * w)),
            C=torch.zeros((2, h, w)),
            fr=torch.ones((2 * h, 2 * w), dtype=torch.int64),
            idx=torch.arange(4 * h * w, dtype=torch.int64).reshape(2 * h, 2 * w),
            fg4_P=torch.zeros((2 * h, 2 * w), dtype=torch.bool),
            fg4_Q=torch.zeros((2 * h, 2 * w), dtype=torch.bool),
            pasted_fg4=torch.zeros((2 * h, 2 * w), dtype=torch.bool),
        )
        dr2 = DrawingOutput(
            O=torch.ones((2 * h, 2 * w)),
            C=torch.ones((2, h, w)),
            fr=torch.full((2 * h, 2 * w), 1, dtype=torch.int64),
            idx=torch.full((2 * h, 2 * w), 7, dtype=torch.int64),
            fg4_P=torch.ones((2 * h, 2 * w), dtype=torch.bool),
            fg4_Q=torch.ones((2 * h, 2 * w), dtype=torch.bool),
            pasted_fg4=torch.ones((2 * h, 2 * w), dtype=torch.bool),
        )
        dr2.fr[doubt4] = 1
        res_dr = run_with_rounds(
            lambda: dr1,
            lambda _r1_c, _m, original_evidence: dr2,
            doubt,
            rounds_mode="doubt_only",
            original_evidence=ev,
        )
        self.assertTrue(res_dr.round2_invoked)
        m_dr = res_dr.output
        self.assertEqual(set(m_dr.fr.unique().tolist()), {1}, f"DrawingOutput.fr was falsely remapped: {m_dr.fr.unique().tolist()}")
        self.assertTrue((m_dr.idx[doubt4] == 7).all(), "DrawingOutput.idx was falsely remapped!")
        self.assertTrue(torch.equal(m_dr.idx[~doubt4], dr1.idx[~doubt4]))

        # Real RepairedFrameMotion.thing_map MUST reconcile colliding component IDs inside doubt_mask!
        tm1 = torch.zeros((h, w), dtype=torch.int64)
        tm1[0:4, 0:4] = 1  # non-doubt Thing A = ID 1
        tm2 = torch.zeros((h, w), dtype=torch.int64)
        tm2[6:10, 6:10] = 1  # new thing inside doubt also numbered 1 in R2
        rm1 = RepairedFrameMotion(a=None, b=None, thing_map=tm1, un_scene=torch.zeros((h, w), dtype=torch.bool), source="r1")
        rm2 = RepairedFrameMotion(a=None, b=None, thing_map=tm2, un_scene=torch.zeros((h, w), dtype=torch.bool), source="r2")
        res_rm = run_with_rounds(
            lambda: rm1,
            lambda _r1_c, _m, original_evidence: rm2,
            doubt,
            rounds_mode="doubt_only",
            original_evidence=ev,
        )
        self.assertTrue(res_rm.round2_invoked)
        m_rm = res_rm.output
        self.assertTrue((m_rm.thing_map[0:4, 0:4] == 1).all())
        self.assertTrue((m_rm.thing_map[6:10, 6:10] > 1).all(), "RepairedFrameMotion.thing_map failed to remap colliding ID!")

    def test_real_contracts_doubt_mask_merge_permuted_component_ids_no_silent_collision(self) -> None:
        (cut_r1, _), (cut_r2, _), doubt = self._build_r1_r2_real_contracts()
        # Isolate spatial fields of `owner_map` (`D`, `va`, `vb`, `trust`, `wa`, `wb`) so permuted component IDs
        # in `owner_map.D` are tested independently of `(K, K)` pairwise_order shape handling!
        cut_r1.owner_map = _SpatialOnlyOwnerMap(
            va=cut_r1.owner_map.va,
            vb=cut_r1.owner_map.vb,
            trust=cut_r1.owner_map.trust,
            D=cut_r1.owner_map.D,
            wa=cut_r1.owner_map.wa,
            wb=cut_r1.owner_map.wb,
        )
        cut_r2.owner_map = _SpatialOnlyOwnerMap(
            va=cut_r2.owner_map.va,
            vb=cut_r2.owner_map.vb,
            trust=cut_r2.owner_map.trust,
            D=cut_r2.owner_map.D,
            wa=cut_r2.owner_map.wa,
            wb=cut_r2.owner_map.wb,
        )

        r1_d_snap = cut_r1.owner_map.D.clone()
        ev = {"raw": torch.ones((2, 12, 16), dtype=torch.float32)}
        res_cut = run_with_rounds(
            lambda: cut_r1,
            lambda _r1_c, _m, original_evidence: cut_r2,
            doubt,
            rounds_mode="doubt_only",
            original_evidence=ev,
        )
        self.assertTrue(res_cut.round2_invoked)
        m_cut = res_cut.output
        m_d = m_cut.owner_map.D

        # ~doubt_mask MUST remain 0.0-ULP identical to Round 1 (Thing A == 1, Thing B non-doubt == 2).
        self.assertTrue(torch.equal(m_d[~doubt], r1_d_snap[~doubt]))
        self.assertTrue((m_d[1:4, 1:5] == 1).all(), "Thing A in ~doubt_mask was corrupted!")
        self.assertTrue((m_d[1:4, 9:12] == 2).all(), "Thing B non-doubt half was corrupted!")

        # Thing B's doubt half [4:7, 9:12] had permuted R2 ID = 1; it MUST NOT collide with Thing A (ID 1),
        # and should reconcile with Thing B (ID 2)!
        self.assertFalse(
            (m_d[4:7, 9:12] == 1).any(),
            "Permuted R2 ID=1 inside doubt_mask collided with unrelated non-doubt Thing A (ID=1)!",
        )
        self.assertTrue(
            (m_d[4:7, 9:12] == 2).all(),
            f"Straddling Thing B should reconcile to ID=2 across doubt boundary, got {m_d[4:7, 9:12].unique().tolist()}",
        )

        # Newly discovered Thing C [8:11, 11:15] inside doubt_mask had R2 ID = 2; it MUST be foreground (>0)
        # and MUST NOT collide with non-doubt Thing A (ID 1) or Thing B (ID 2)!
        thing_c_ids = m_d[8:11, 11:15]
        self.assertTrue((thing_c_ids > 0).all(), "Newly discovered Thing C inside doubt_mask lost foreground label!")
        self.assertEqual(int(thing_c_ids.unique().numel()), 1, "Thing C should carry a single coherent component ID")
        c_id = int(thing_c_ids[0, 0].item())
        self.assertNotIn(
            c_id,
            (0, 1, 2),
            f"New Thing C inside doubt_mask collided with existing non-doubt component IDs {{1, 2}}: got {c_id}",
        )

        # Mandatory same-input negative control: naive `torch.where(doubt, d_r2, d_r1)` corrupts topology!
        naive_d = torch.where(doubt, cut_r2.owner_map.D, r1_d_snap)
        self.assertTrue((naive_d[4:7, 9:12] == 1).all())   # Falsely welds Thing B's bottom onto Thing A!
        self.assertTrue((naive_d[8:11, 11:15] == 2).all())  # Falsely welds new Thing C onto Thing B!


class TestWave2RimRampOwnerMaskedSymmetry(unittest.TestCase):
    """Case 3 — Item 7 `rim_ramp`: owner-masked foreground `w_opt_front` & `v_front_full` symmetry."""

    def test_owner_masked_w_opt_front_exhibits_symmetric_inner_and_outer_soft_ramp(self) -> None:
        h, w = 64, 64
        fg_mask = torch.zeros((h, w), dtype=torch.bool)
        fg_mask[:, w // 2 :] = True  # Foreground on x >= 32, background on x < 32.

        # Exact real upstream producer outputs: ONLY nonzero on fg_mask, 0.0 on background!
        w_opt_front = torch.where(
            fg_mask,
            torch.tensor(6.0, dtype=torch.float32),
            torch.tensor(0.0, dtype=torch.float32),
        )
        v_front_full = torch.zeros((2, h, w), dtype=torch.float32)
        v_front_full[0, fg_mask] = 4.0  # Zero on background (~fg_mask)!
        v_back_full = torch.zeros((2, h, w), dtype=torch.float32)

        res = compute_rim_ramp(
            fg_mask,
            v_front_full,
            v_back_full,
            tau=0.5,
            w_psf=RIM_DEFAULT_W_PSF_PX,
            w_opt_front=w_opt_front,
        )

        mid_rows = slice(12, h - 12)
        # Signed distance convention check: inner (fg_mask) > 0, outer (~fg_mask) < 0.
        self.assertGreater(float(res.signed_dist[mid_rows, w // 2 + 2].median().item()), 0.0)
        self.assertLess(float(res.signed_dist[mid_rows, w // 2 - 3].median().item()), 0.0)

        # Effective width on BOTH inner [32..36] AND outer [28..31] rim strips must reflect w_opt_front=6.0 (not 0.75!).
        inner_eff_w = float(res.effective_width[mid_rows, w // 2 : w // 2 + 4].median().item())
        outer_eff_w = float(res.effective_width[mid_rows, w // 2 - 4 : w // 2].median().item())
        self.assertAlmostEqual(inner_eff_w, 6.0, delta=0.35)
        self.assertAlmostEqual(
            outer_eff_w,
            6.0,
            delta=0.60,
            msg=f"Outer rim effective_width collapsed to {outer_eff_w:.3f} instead of front optical width 6.0!",
        )

        # Check offsets k = 1, 2, 3 (|d_n| ~ 1.5, 2.5, 3.5 px from boundary, well inside w=6.0):
        # BOTH inner (x = 32 + k) AND outer (x = 31 - k) sides MUST sit strictly in fractional ramp (0.05, 0.95)
        # and satisfy mirror anti-symmetry alpha_in + alpha_out ~= 1.0!
        for k in (1, 2, 3):
            alpha_in = float(res.alpha_ramp[mid_rows, w // 2 + k].median().item())
            alpha_out = float(res.alpha_ramp[mid_rows, w // 2 - 1 - k].median().item())
            self.assertGreater(
                alpha_in, 0.52, f"Inner side k={k} not > 0.5: alpha_in={alpha_in:.4f}"
            )
            self.assertLess(
                alpha_in, 0.95, f"Inner side k={k} saturated too early: alpha_in={alpha_in:.4f}"
            )
            self.assertGreater(
                alpha_out,
                0.05,
                f"1-sided outer cliff detected at outer offset k={k} (d_n~-{k + 0.5}): alpha_out={alpha_out:.4f}",
            )
            self.assertLess(
                alpha_out, 0.48, f"Outer side k={k} not < 0.5: alpha_out={alpha_out:.4f}"
            )
            self.assertAlmostEqual(
                alpha_in + alpha_out,
                1.0,
                delta=0.12,
                msg=f"Asymmetric inner/outer alpha ramp at k={k}: in={alpha_in:.4f}, out={alpha_out:.4f}",
            )

        # Count fractional transition pixels (0.05 < alpha < 0.95) per row on inner vs outer side.
        row_profile = res.alpha_ramp[h // 2]
        n_inner_soft = int(((row_profile[w // 2 :] > 0.05) & (row_profile[w // 2 :] < 0.95)).sum().item())
        n_outer_soft = int(((row_profile[: w // 2] > 0.05) & (row_profile[: w // 2] < 0.95)).sum().item())
        self.assertGreaterEqual(n_inner_soft, 4)
        self.assertGreaterEqual(
            n_outer_soft,
            4,
            f"Outer side has only {n_outer_soft} soft ramp pixels vs {n_inner_soft} inner pixels!",
        )
        self.assertLessEqual(abs(n_inner_soft - n_outer_soft), 1)

        # Mandatory same-input negative control: w_opt_front = 0 everywhere (with small motion/PSF baseline) is sharp!
        w_opt_zero = torch.zeros((h, w), dtype=torch.float32)
        v_zero = torch.zeros((2, h, w), dtype=torch.float32)
        res_sharp = compute_rim_ramp(
            fg_mask,
            v_zero,
            v_back_full,
            tau=0.5,
            w_psf=0.5,
            w_opt_front=w_opt_zero,
        )
        for k in (1, 2, 3):
            sharp_in = float(res_sharp.alpha_ramp[mid_rows, w // 2 + k].median().item())
            sharp_out = float(res_sharp.alpha_ramp[mid_rows, w // 2 - 1 - k].median().item())
            self.assertGreaterEqual(sharp_in, 0.95)
            self.assertLessEqual(sharp_out, 0.05)

    def test_owner_masked_diagonal_edge_and_owner_masked_v_front_motion_symmetry(self) -> None:
        h, w = 64, 64
        ys, xs = torch.meshgrid(
            torch.arange(h, dtype=torch.float32),
            torch.arange(w, dtype=torch.float32),
            indexing="ij",
        )
        # Circular foreground disc of radius 18 centered at (32, 32) tests ALL normal directions at once!
        dist_center = torch.hypot(xs - 32.0, ys - 32.0)
        fg_disc = dist_center <= 18.0
        outer_ring = (~fg_disc) & (dist_center >= 19.5) & (dist_center <= 21.5)
        inner_ring = fg_disc & (dist_center >= 14.5) & (dist_center <= 16.5)

        # (A) ISOLATED owner-masked `v_front_full = (+20, 0)` ONLY inside fg_disc, `w_opt_front = None`!
        # Left/right normal arcs (`|x - 32| >= 12`) have |dv . n| >= 13.3 -> motion width >= 4.08 px on BOTH sides,
        # while top/bottom tangential arcs (`|y - 32| >= 16`) have |dv . n| ~ 0 -> stay sharp!
        v_front = torch.zeros((2, h, w), dtype=torch.float32)
        v_front[0, fg_disc] = 20.0
        v_back = torch.zeros((2, h, w), dtype=torch.float32)
        res_mot = compute_rim_ramp(fg_disc, v_front, v_back, tau=0.5, w_psf=0.75, w_opt_front=None)

        normal_arc = (xs - 32.0).abs() >= 12.0
        tang_arc = (xs - 32.0).abs() <= 2.0
        outer_mot_frac = float(((res_mot.alpha_ramp[outer_ring & normal_arc] > 0.05) & (res_mot.alpha_ramp[outer_ring & normal_arc] < 0.95)).float().mean().item())
        inner_mot_frac = float(((res_mot.alpha_ramp[inner_ring & normal_arc] > 0.05) & (res_mot.alpha_ramp[inner_ring & normal_arc] < 0.95)).float().mean().item())
        tang_outer_frac = float(((res_mot.alpha_ramp[outer_ring & tang_arc] > 0.05) & (res_mot.alpha_ramp[outer_ring & tang_arc] < 0.95)).float().mean().item())
        self.assertGreaterEqual(inner_mot_frac, 0.85, f"Inner normal arc lost motion softness: {inner_mot_frac:.3f}")
        self.assertGreaterEqual(
            outer_mot_frac,
            0.85,
            f"Isolated owner-masked v_front_full lost outer soft rim on normal arcs: outer_frac={outer_mot_frac:.3f}",
        )
        self.assertLessEqual(
            tang_outer_frac,
            0.15,
            f"Tangential top/bottom disc arcs should stay sharp when w_opt_front=None, got {tang_outer_frac:.3f}",
        )

        # Negative control for (A): v_front = 0 everywhere keeps normal arcs sharp (< 0.10 soft)!
        res_zero = compute_rim_ramp(fg_disc, torch.zeros_like(v_front), v_back, tau=0.5, w_psf=0.75, w_opt_front=None)
        zero_outer_frac = float(((res_zero.alpha_ramp[outer_ring & normal_arc] > 0.05) & (res_zero.alpha_ramp[outer_ring & normal_arc] < 0.95)).float().mean().item())
        self.assertLessEqual(zero_outer_frac, 0.10)

        # (B) ISOLATED owner-masked `w_opt_front = 5.5` inside fg_disc (`v_front = 0` everywhere):
        # Softness MUST propagate isotropically across BOTH inner and outer rings around ALL 360 degrees!
        w_opt_disc = torch.where(fg_disc, torch.tensor(5.5), torch.tensor(0.0))
        res_opt = compute_rim_ramp(fg_disc, torch.zeros_like(v_front), v_back, tau=0.5, w_psf=0.75, w_opt_front=w_opt_disc)
        outer_opt_frac = float(((res_opt.alpha_ramp[outer_ring] > 0.05) & (res_opt.alpha_ramp[outer_ring] < 0.95)).float().mean().item())
        inner_opt_frac = float(((res_opt.alpha_ramp[inner_ring] > 0.05) & (res_opt.alpha_ramp[inner_ring] < 0.95)).float().mean().item())
        self.assertGreaterEqual(inner_opt_frac, 0.85)
        self.assertGreaterEqual(
            outer_opt_frac,
            0.85,
            f"2D circular owner-masked w_opt_front lost outer soft rim: outer_frac={outer_opt_frac:.3f}",
        )


class TestWave2BendFieldWipeoutAndFoldCrease(unittest.TestCase):
    """Case 4 — Item 4 `bend_field`: large `24x24` `unknown_mask` wipeout + 3-cell fold crease."""

    def test_large_24x24_unknown_mask_wipeout_converges_below_1px_with_negative_control(self) -> None:
        h, w = 40, 40
        owner_mask = torch.ones((h, w), dtype=torch.bool)
        unknown_mask = torch.zeros((h, w), dtype=torch.bool)
        unknown_mask[8:32, 8:32] = True  # Large 24x24 interior wipeout hole (576 cells, radius 12)!

        u_true = torch.zeros((2, h, w), dtype=torch.float32)
        u_true[0] = 30.0
        u_true[1] = -15.0

        # Matcher wipeout: u_raw is stuck at (0.0, 0.0) throughout the entire 24x24 hole.
        u_raw_zero = u_true.clone()
        u_raw_zero[:, unknown_mask] = 0.0

        res = solve_bend_field_tgv2(
            u_raw_zero,
            owner_mask,
            unknown_mask=unknown_mask,
            n_iters=TGV2_DEFAULT_ITERS,
        )
        self.assertTrue(torch.isfinite(res.u).all())

        err_map = torch.hypot(res.u[0] - u_true[0], res.u[1] - u_true[1])
        hole_errs = err_map[unknown_mask]
        mean_err = float(hole_errs.mean().item())
        p90_err = float(torch.quantile(hole_errs, 0.90).item())

        self.assertLess(
            mean_err,
            1.0,
            f"24x24 unknown_mask wipeout stuck near 0! mean error={mean_err:.3f} cell-px (expected < 1.0)",
        )
        self.assertLess(
            p90_err,
            1.0,
            f"24x24 unknown_mask wipeout center unconverged! p90 error={p90_err:.3f} cell-px (expected < 1.0)",
        )

        # Also verify NaN wipeout inside 24x24 hole on a smooth affine bend around (30, -15) converges < 1.0 cell-px!
        ys, xs = torch.meshgrid(
            torch.arange(h, dtype=torch.float32) - (h - 1) * 0.5,
            torch.arange(w, dtype=torch.float32) - (w - 1) * 0.5,
            indexing="ij",
        )
        u_affine = torch.stack((30.0 + 0.15 * xs - 0.10 * ys, -15.0 + 0.08 * xs + 0.12 * ys), dim=0)
        u_raw_nan = u_affine.clone()
        u_raw_nan[:, unknown_mask] = float("nan")
        res_aff = solve_bend_field_tgv2(
            u_raw_nan,
            owner_mask,
            unknown_mask=unknown_mask,
            n_iters=TGV2_DEFAULT_ITERS,
            enable_strain=True,
        )
        self.assertTrue(torch.isfinite(res_aff.u).all())
        aff_errs = torch.hypot(res_aff.u[0] - u_affine[0], res_aff.u[1] - u_affine[1])[unknown_mask]
        self.assertLess(float(aff_errs.mean().item()), 1.0)
        self.assertLess(float(torch.quantile(aff_errs, 0.90).item()), 1.0)

        # Also verify steeper affine bend + tau==0 wipeout + boundary-touching 24x24 wipeout surrounded by 0 bg!
        u_steep_aff = torch.stack((30.0 + 0.75 * xs - 0.50 * ys, -15.0 + 0.45 * xs + 0.65 * ys), dim=0)
        u_steep_raw = u_steep_aff.clone()
        u_steep_raw[:, unknown_mask] = 0.0
        res_steep = solve_bend_field_tgv2(
            u_steep_raw,
            owner_mask,
            unknown_mask=unknown_mask,
            n_iters=TGV2_DEFAULT_ITERS,
            enable_strain=True,
        )
        steep_errs = torch.hypot(res_steep.u[0] - u_steep_aff[0], res_steep.u[1] - u_steep_aff[1])[unknown_mask]
        self.assertLess(
            float(steep_errs.mean().item()),
            1.0,
            f"24x24 affine bend wipeout mean error too high: {float(steep_errs.mean().item()):.3f}",
        )
        self.assertLess(
            float(torch.quantile(steep_errs, 0.90).item()),
            1.0,
            f"24x24 affine bend wipeout p90 error too high: {float(torch.quantile(steep_errs, 0.90).item()):.3f}",
        )

        # Matcher-confidence wipeout passed via `tau == 0` (with unknown_mask=None) defines the exact same PDE
        # (tau_effective == 0) and must ALSO converge < 1.0 cell-px rather than staying stuck near 0!
        tau_wipe = torch.ones((h, w), dtype=torch.float32)
        tau_wipe[unknown_mask] = 0.0
        res_tau0 = solve_bend_field_tgv2(
            u_raw_zero,
            owner_mask,
            tau=tau_wipe,
            unknown_mask=None,
            n_iters=TGV2_DEFAULT_ITERS,
        )
        tau0_errs = torch.hypot(res_tau0.u[0] - u_true[0], res_tau0.u[1] - u_true[1])[unknown_mask]
        self.assertLess(
            float(tau0_errs.mean().item()),
            1.0,
            f"24x24 tau=0 wipeout stuck near 0! mean={float(tau0_errs.mean().item()):.3f} (expected < 1.0)",
        )
        self.assertLess(
            float(torch.quantile(tau0_errs, 0.90).item()),
            1.0,
            f"24x24 tau=0 wipeout center unconverged! p90={float(torch.quantile(tau0_errs, 0.90).item()):.3f}",
        )

        # Boundary-touching 24x24 unknown_mask inside an owner surrounded by 0-flow background (~owner_mask):
        # ensures coarse-to-fine / inpaint warm-start does not bleed background zeros across ~owner_mask!
        owner_sub = torch.zeros((44, 44), dtype=torch.bool)
        owner_sub[6:38, 6:38] = True  # 32x32 foreground object surrounded by 6-cell background border
        unk_edge = torch.zeros((44, 44), dtype=torch.bool)
        unk_edge[6:30, 6:30] = True   # 24x24 wipeout touching top & left boundaries of owner_sub!
        u_sub_true = torch.zeros((2, 44, 44), dtype=torch.float32)
        u_sub_true[0, owner_sub] = 30.0
        u_sub_true[1, owner_sub] = -15.0
        u_sub_raw = u_sub_true.clone()
        u_sub_raw[:, unk_edge] = 0.0
        res_edge = solve_bend_field_tgv2(
            u_sub_raw,
            owner_sub,
            unknown_mask=unk_edge,
            n_iters=TGV2_DEFAULT_ITERS,
        )
        edge_errs = torch.hypot(res_edge.u[0] - 30.0, res_edge.u[1] - (-15.0))[unk_edge]
        self.assertLess(
            float(edge_errs.mean().item()),
            1.0,
            f"Boundary-touching 24x24 unknown_mask bled background zeros: mean={float(edge_errs.mean().item()):.3f}",
        )
        self.assertLess(float(torch.quantile(edge_errs, 0.90).item()), 1.0)

        # Also verify non-centered bending object where global owner mean != local boundary flow (30, -15)
        # around the 24x24 unknown_mask hole (exposes global-mean warm-start shortcut!).
        h_rib, w_rib = 36, 80
        owner_rib = torch.zeros((h_rib, w_rib), dtype=torch.bool)
        owner_rib[2:34, 2:78] = True
        unk_rib = torch.zeros((h_rib, w_rib), dtype=torch.bool)
        unk_rib[6:30, 49:73] = True  # Exact 24x24 hole inside right lobe!

        xs_rib = torch.arange(w_rib, dtype=torch.float32).unsqueeze(0).expand(h_rib, w_rib)
        t_ramp = torch.clamp((xs_rib - 34.0) / 10.0, 0.0, 1.0)
        t_smooth = t_ramp * t_ramp * (3.0 - 2.0 * t_ramp)
        # Left lobe x<=34 has (-30, +15); right lobe x>=44 (including entire 4-5 cell collar around [6:30, 49:73])
        # has exact constant flow (+30, -15)!
        ux_rib = -30.0 + 60.0 * t_smooth
        uy_rib = 15.0 - 30.0 * t_smooth
        u_true_rib = torch.stack((ux_rib, uy_rib), dim=0)
        u_raw_rib = u_true_rib.clone()
        u_raw_rib[:, ~owner_rib] = 0.0
        u_raw_rib[:, unk_rib] = 0.0

        res_rib = solve_bend_field_tgv2(
            u_raw_rib,
            owner_rib,
            unknown_mask=unk_rib,
            n_iters=TGV2_DEFAULT_ITERS,
            enable_strain=True,
        )
        self.assertTrue(torch.isfinite(res_rib.u).all())
        rib_errs = torch.hypot(res_rib.u[0] - 30.0, res_rib.u[1] - (-15.0))[unk_rib]
        rib_mean_err = float(rib_errs.mean().item())
        rib_p90_err = float(torch.quantile(rib_errs, 0.90).item())
        self.assertLess(
            rib_mean_err,
            1.0,
            f"24x24 unknown_mask hole failed local boundary convergence (global-mean shortcut?): mean={rib_mean_err:.3f}",
        )
        self.assertLess(
            rib_p90_err,
            1.0,
            f"24x24 unknown_mask hole center unconverged: p90={rib_p90_err:.3f}",
        )

        # Mandatory same-input negative control: naive few-iteration Jacobi without coarse-to-fine / warm-start
        # leaves > 10.0 cell-px error inside the exact same 24x24 hole!
        u_naive = _naive_jacobi_inpaint(u_raw_zero, owner_mask, unknown_mask, n_iters=TGV2_DEFAULT_ITERS)
        naive_errs = torch.hypot(u_naive[0] - u_true[0], u_naive[1] - u_true[1])[unknown_mask]
        naive_mean = float(naive_errs.mean().item())
        naive_p90 = float(torch.quantile(naive_errs, 0.90).item())
        self.assertGreater(
            naive_mean,
            10.0,
            f"Negative control (single-scale {TGV2_DEFAULT_ITERS}-iter Jacobi) expected > 10.0 error, got {naive_mean:.3f}",
        )
        self.assertGreater(naive_p90, 10.0)

    def test_three_cell_fold_crease_preserves_sharp_jump_right_up_to_crease(self) -> None:
        torch.manual_seed(4042)
        h, w = 24, 31
        owner_mask = torch.ones((h, w), dtype=torch.bool)
        fold_mask = torch.zeros((h, w), dtype=torch.bool)
        fold_mask[:, 14:17] = True  # 3-cell-wide fold crease at columns {14, 15, 16}.

        u_true = torch.zeros((2, h, w), dtype=torch.float32)
        u_true[0, :, :14] = 10.0
        u_true[0, :, 17:] = -10.0

        # Add zero-mean noise on both sheets + ambiguous 0 flow inside the 3-cell fold crease,
        # with moderate data weight tau so smoothing regularization is strongly exercised.
        u_raw = u_true + 0.35 * torch.randn_like(u_true)
        u_raw[:, fold_mask] = 0.0
        tau = torch.full((h, w), 0.35, dtype=torch.float32)

        res_fold = solve_bend_field_tgv2(
            u_raw,
            owner_mask,
            tau=tau,
            fold_mask=fold_mask,
            alpha1=1.5,
            n_iters=48,
            enable_strain=True,
        )
        # Mandatory same-input negative control: unconstrained TGV^2 smoothing across the 3-cell crease (fold_mask=None).
        res_unconstrained = solve_bend_field_tgv2(
            u_raw,
            owner_mask,
            tau=tau,
            fold_mask=None,
            alpha1=1.5,
            n_iters=48,
            enable_strain=True,
        )

        self.assertTrue(torch.isfinite(res_fold.u).all())
        self.assertEqual(float(res_fold.tau_effective[fold_mask].abs().max().item()), 0.0)

        # Evaluate RIGHT UP TO BOTH SIDES of the 3-cell fold crease: column 13 (left edge) & column 17 (right edge)!
        left_adj = res_fold.u[0, :, 13]
        right_adj = res_fold.u[0, :, 17]
        left_adj_mean = float(left_adj.mean().item())
        right_adj_mean = float(right_adj.mean().item())
        jump_with_fold = left_adj_mean - right_adj_mean

        self.assertGreater(
            left_adj_mean,
            9.0,
            f"Left sheet smeared across 3-cell fold crease at col 13: got {left_adj_mean:.3f} (expected ~+10.0)",
        )
        self.assertLess(
            right_adj_mean,
            -9.0,
            f"Right sheet smeared across 3-cell fold crease at col 17: got {right_adj_mean:.3f} (expected ~-10.0)",
        )
        self.assertGreater(
            jump_with_fold,
            18.0,
            f"Sharp +10/-10 jump collapsed across 3-cell fold_mask: jump={jump_with_fold:.3f}",
        )

        # Both sheets should also be denoised relative to u_raw.
        sheets_mask = ~fold_mask
        raw_sheet_rmse = float((u_raw[:, sheets_mask] - u_true[:, sheets_mask]).pow(2).mean().sqrt().item())
        fold_sheet_rmse = float((res_fold.u[:, sheets_mask] - u_true[:, sheets_mask]).pow(2).mean().sqrt().item())
        self.assertLess(fold_sheet_rmse, raw_sheet_rmse)

        # Negative control check: unconstrained smoothing smears heavily across columns 13 and 17!
        unc_left_adj = float(res_unconstrained.u[0, :, 13].mean().item())
        unc_right_adj = float(res_unconstrained.u[0, :, 17].mean().item())
        jump_unconstrained = unc_left_adj - unc_right_adj
        self.assertLess(
            jump_unconstrained,
            14.5,
            f"Unconstrained negative control expected heavy smearing across crease, got jump={jump_unconstrained:.3f}",
        )
        self.assertGreater(jump_with_fold - jump_unconstrained, 4.0)


class TestWave2ThinGuardWidthGate(unittest.TestCase):
    """Case 5 — Item 5 `thin_guard`: measured `width_px` gate (`2–3 px` whip vs `10–12 px` cylinder/bar)."""

    def _run_whip_vs_wide_cylinder_case(self, angle_deg: float) -> None:
        h = w = 96
        bg = 0.15
        fg = 0.80
        whip_w = 2.5
        wide_w = 11.0  # Inside 10-12 px cylinder/bar range.
        vel_xy = (0.0, 4.0) if abs(angle_deg) < 1e-3 else (3.0, -3.0)

        # Place 2.5-px whip, 11-px shaded parabolic cylinder, and 11-px flat-top bar with >=22 px separation.
        theta = math.radians(angle_deg)
        nx, ny = -math.sin(theta), math.cos(theta)
        cx0, cy0 = 47.5, 47.5
        c_whip = (cx0 - 26.0 * nx, cy0 - 26.0 * ny)
        c_cyl = (cx0, cy0)
        c_bar = (cx0 + 27.0 * nx, cy0 + 27.0 * ny)

        def build_frame(shift_xy: Tuple[float, float]) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
            sx, sy = shift_xy
            img_whip, d_whip = _render_bar_or_cylinder(
                h, w, angle_deg, whip_w, bg, fg, (c_whip[0] + sx, c_whip[1] + sy), profile="flat_bar"
            )
            img_cyl, d_cyl = _render_bar_or_cylinder(
                h, w, angle_deg, wide_w, bg, fg, (c_cyl[0] + sx, c_cyl[1] + sy), profile="parabolic_cylinder"
            )
            img_bar, d_bar = _render_bar_or_cylinder(
                h, w, angle_deg, wide_w, bg, fg, (c_bar[0] + sx, c_bar[1] + sy), profile="flat_bar"
            )
            combined = torch.maximum(torch.maximum(img_whip, img_cyl), img_bar)
            return combined, d_whip, d_cyl, d_bar

        luma_a, d_whip, d_cyl, d_bar = build_frame((0.0, 0.0))
        luma_b, _, _, _ = build_frame(vel_xy)

        res = run_thin_guard(luma_a, sigma_grain=0.0, min_contrast=0.02)
        self.assertFalse(res.creates_layer)

        # Interior longitudinal coordinate `s_along` away from image borders.
        ys, xs = torch.meshgrid(
            torch.arange(h, dtype=torch.float32),
            torch.arange(w, dtype=torch.float32),
            indexing="ij",
        )
        tx, ty = math.cos(theta), math.sin(theta)
        s_along = (xs - cx0) * tx + (ys - cy0) * ty
        interior = (xs >= 12) & (xs < w - 12) & (ys >= 12) & (ys < h - 12) & (s_along.abs() <= 22.0)

        # Evaluate longitudinal 1-px bins along `s_along` in [-20, 20] so recall/rejection is invariant to angle!
        n_bins = 40
        bin_edges = torch.linspace(-20.0, 20.0, n_bins + 1)
        whip_hits = 0
        cyl_hits = 0
        bar_hits = 0
        for b_idx in range(n_bins):
            in_bin = interior & (s_along >= bin_edges[b_idx]) & (s_along < bin_edges[b_idx + 1])
            if (res.thin_guard_mask & in_bin & (d_whip.abs() <= 1.8)).any():
                whip_hits += 1
            if (res.thin_guard_mask & in_bin & (d_cyl.abs() <= 0.5 * wide_w + 0.5)).any():
                cyl_hits += 1
            if (res.thin_guard_mask & in_bin & (d_bar.abs() <= 0.5 * wide_w + 0.5)).any():
                bar_hits += 1

        thin_whip_guard_frac = whip_hits / float(n_bins)
        wide_cyl_guard_frac = cyl_hits / float(n_bins)
        wide_bar_guard_frac = bar_hits / float(n_bins)

        # Also compute pixel-level spine & interior body fractions on the wide cylinder and wide bar.
        cyl_spine_mask = interior & (d_cyl.abs() <= 1.0)
        cyl_body_mask = interior & (d_cyl.abs() <= 0.5 * wide_w)
        bar_body_mask = interior & (d_bar.abs() <= 0.5 * wide_w)
        wide_cyl_spine_frac = float(res.thin_guard_mask[cyl_spine_mask].float().mean().item())
        wide_cyl_body_frac = float(res.thin_guard_mask[cyl_body_mask].float().mean().item())
        wide_bar_body_frac = float(res.thin_guard_mask[bar_body_mask].float().mean().item())

        self.assertGreater(
            thin_whip_guard_frac,
            0.70,
            f"Thin 2.5px whip recall too low at angle={angle_deg}deg: frac={thin_whip_guard_frac:.3f}",
        )
        self.assertLess(
            wide_cyl_guard_frac,
            0.25,
            f"Wide 11px shaded cylinder NOT rejected by width_px gate at angle={angle_deg}deg: "
            f"longitudinal_frac={wide_cyl_guard_frac:.3f}, spine_frac={wide_cyl_spine_frac:.3f}",
        )
        self.assertLess(
            wide_cyl_spine_frac,
            0.25,
            f"Wide 11px cylinder spine falsely accepted at angle={angle_deg}deg: spine_frac={wide_cyl_spine_frac:.3f}",
        )
        self.assertLess(wide_cyl_body_frac, 0.25)
        self.assertLess(
            wide_bar_guard_frac,
            0.25,
            f"Wide 11px flat-top bar NOT rejected by width_px gate at angle={angle_deg}deg: "
            f"longitudinal_frac={wide_bar_guard_frac:.3f}, body_frac={wide_bar_body_frac:.3f}",
        )
        self.assertLess(wide_bar_body_frac, 0.25)

        # Verify measured width_px on the detected thin whip is genuinely in the 2-4 px range.
        whip_det = res.thin_guard_mask & interior & (d_whip.abs() <= 1.8)
        w_med = float(res.width_px[whip_det].median().item())
        self.assertGreaterEqual(w_med, 1.4)
        self.assertLessEqual(w_med, 4.5)

        # Verify moving whip motion guess still succeeds on the two-frame moving pair.
        cand_zero = torch.zeros((2, h, w), dtype=torch.float32)
        cand_move = torch.zeros((2, h, w), dtype=torch.float32)
        cand_move[0] = vel_xy[0]
        cand_move[1] = vel_xy[1]
        guess = thin_guard_tangent_strip_guess(luma_a, luma_b, res, [cand_zero, cand_move])
        valid_whip = whip_det & guess.valid_mask
        self.assertGreaterEqual(
            float((guess.best_candidate_idx[valid_whip] == 1).float().mean().item()),
            0.85,
        )

        # Mandatory same-input negative control: un-width-gated curvature detector fires heavily along 11px cylinder!
        naive_mask = _naive_unwidth_gated_steger_mask(luma_a, sigma=1.4, min_curv=0.02)
        naive_cyl_hits = sum(
            1
            for b_idx in range(n_bins)
            if (
                naive_mask
                & interior
                & (s_along >= bin_edges[b_idx])
                & (s_along < bin_edges[b_idx + 1])
                & (d_cyl.abs() <= 1.0)
            ).any()
        )
        naive_cyl_longitudinal_frac = naive_cyl_hits / float(n_bins)
        self.assertGreater(
            naive_cyl_longitudinal_frac,
            0.70,
            f"Negative control (no width_px gate) should fire along 11px cylinder spine at angle={angle_deg}deg, "
            f"got {naive_cyl_longitudinal_frac:.3f}",
        )

    def test_thin_whip_preserved_while_wide_10_12px_cylinder_and_bar_rejected_horizontal_and_oblique(self) -> None:
        self._run_whip_vs_wide_cylinder_case(0.0)
        self._run_whip_vs_wide_cylinder_case(35.0)


class TestWave3FourFunnelAuditRemediation(unittest.TestCase):
    """4-Funnel Audit Remediation adversarial CPU tests (H-03, M-01, L-02)."""

    @staticmethod
    def _chi2_3_survival(z: float) -> float:
        """Exact closed-form survival function P(chi^2_3 > z^2) for z >= 0."""
        return math.erfc(z / math.sqrt(2.0)) + math.sqrt(2.0 / math.pi) * z * math.exp(-0.5 * z * z)

    @classmethod
    def _solve_exact_chi2_3_bonf_z(cls, n_px: int, alpha: float = 0.01) -> float:
        target = alpha / float(max(n_px, 1))
        lo, hi = 0.0, 20.0
        for _ in range(90):
            mid = 0.5 * (lo + hi)
            if cls._chi2_3_survival(mid) > target:
                lo = mid
            else:
                hi = mid
        return hi

    @staticmethod
    def _gaussian_k2_norm(sigma: float) -> float:
        r = max(2, int(math.ceil(3.0 * sigma)))
        x = torch.arange(-r, r + 1, dtype=torch.float32)
        s2 = sigma * sigma
        g0 = torch.exp(-0.5 * (x * x) / s2)
        g0 = g0 / g0.sum()
        g2 = ((x * x - s2) / (s2 * s2)) * g0
        g2 = g2 - g2.mean()
        return float(torch.sqrt((g2 * g2).sum() * (g0 * g0).sum()).item())

    def test_h03a_bg_newton_steep_compressive_fold_demotes_nonconverged(self) -> None:
        """H-03 (a): Steep non-invertible compressive background shear/fold (du/dx=-4 -> 1+0.5*du/dx=-1)
        must demote non-converged cells to PATCH_CLASS_NEITHER and surface in diagnostics while clean bg stays BOTH."""
        h, w = 32, 64
        yy, xx = torch.meshgrid(
            torch.arange(h, dtype=torch.float32) + 0.5,
            torch.arange(w, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        # Localized Gaussian-derivative compressive fold centered at x = 32.0:
        #   vx(x) = -24 * u * exp(-0.5 * u^2), u = (x - 32) / 6
        #   exact dvx/dx(32) = -24 / 6 = -4.0 -> 1 + 0.5 * du/dx = -1.0 (non-invertible compressive fold).
        # Decays smoothly (< 0.02 px) on clean outer strips x in [2, 10] and x in [54, 62].
        u = (xx - 32.0) / 6.0
        vx_fold = -24.0 * u * torch.exp(-0.5 * u * u)
        v_bg_fold = torch.stack((vx_fold, torch.zeros_like(xx)), dim=0)
        fg_empty = torch.zeros((h, w), dtype=torch.bool)
        v_fg_zero = torch.zeros((2, h, w), dtype=torch.float32)

        pair_fold = build_patch_lock_pair(
            v_fg_zero, v_fg_zero, v_bg_fold, v_bg_fold.clone(), fg_empty, fg_empty
        )
        self.assertTrue(torch.isfinite(pair_fold.v_bg_mid).all(), "Non-finite v_bg_mid on steep compressive fold")

        clean_bg = ((xx >= 2.0) & (xx <= 10.0)) | ((xx >= 54.0) & (xx <= 62.0))
        fold_zone = (xx >= 22.0) & (xx <= 42.0)

        # Clean smooth background regions MUST stay 100% valid PATCH_CLASS_BOTH.
        self.assertTrue(
            bool((pair_fold.cls_bg[clean_bg] == PATCH_CLASS_BOTH).all().item()),
            "Clean smooth background regions outside fold were wrongly demoted from PATCH_CLASS_BOTH",
        )

        # Non-converged compressive fold cells MUST NOT remain silently marked PATCH_CLASS_BOTH;
        # when both A->mid and B->mid fail convergence they demote to PATCH_CLASS_NEITHER and surface in diagnostics.
        n_neither_fold = int((pair_fold.cls_bg[fold_zone] == PATCH_CLASS_NEITHER).sum().item())
        self.assertGreaterEqual(
            n_neither_fold,
            h,
            f"Steep compressive fold (du/dx=-4.0) failed to demote non-converged cells to PATCH_CLASS_NEITHER: "
            f"got {n_neither_fold} NEITHER cells (expected >= {h}; all fold cells marked BOTH?)",
        )
        self.assertGreaterEqual(
            int(pair_fold.diagnostics.get("bg_neither_cells", 0)),
            h,
            "Non-converged fold demotions were not surfaced in diagnostics['bg_neither_cells']",
        )
        neither_mask_bg = pair_fold.cls_bg == PATCH_CLASS_NEITHER
        self.assertEqual(
            float(pair_fold.v_bg_mid[:, neither_mask_bg].abs().max().item()),
            0.0,
            "Demoted PATCH_CLASS_NEITHER background cells must not carry stray non-zero velocity",
        )
        for s_val in (0.2, 0.5, 0.8):
            m_fold = resolve_patch_lock_at_s(pair_fold, s_val)
            self.assertTrue(torch.isfinite(m_fold.src_coords).all(), f"Non-finite src_coords at s={s_val}")
        m_mid = resolve_patch_lock_at_s(pair_fold, 0.5)
        self.assertGreaterEqual(int(m_mid.neither_mask.sum().item()), h)

        # Exact 0.0-ULP mirror symmetry must still hold when fold sits atop an asymmetric pan (+2 / -2).
        v_bg_asym_a = torch.stack((2.0 + vx_fold, torch.zeros_like(xx)), dim=0)
        v_bg_asym_b = torch.stack((-2.0 + vx_fold, torch.zeros_like(xx)), dim=0)
        pair_ab = build_patch_lock_pair(v_fg_zero, v_fg_zero, v_bg_asym_a, v_bg_asym_b, fg_empty, fg_empty)
        pair_ba = build_patch_lock_pair(v_fg_zero, v_fg_zero, v_bg_asym_b, v_bg_asym_a, fg_empty, fg_empty)
        self.assertTrue(torch.equal(pair_ab.cls_bg == PATCH_CLASS_BOTH, pair_ba.cls_bg == PATCH_CLASS_BOTH))
        self.assertTrue(torch.equal(pair_ab.cls_bg == PATCH_CLASS_NEITHER, pair_ba.cls_bg == PATCH_CLASS_NEITHER))
        self.assertTrue(torch.equal(pair_ab.cls_bg == PATCH_CLASS_A_ONLY, pair_ba.cls_bg == PATCH_CLASS_B_ONLY))
        self.assertTrue(torch.equal(pair_ab.cls_bg == PATCH_CLASS_B_ONLY, pair_ba.cls_bg == PATCH_CLASS_A_ONLY))
        self.assertEqual(float((pair_ab.v_bg_mid + pair_ba.v_bg_mid).abs().max().item()), 0.0)

        # Mandatory same-input negative control (Rule 3): mild invertible compressive shear (du/dx = -0.5 -> det = +0.75)
        # on the exact same grid converges everywhere and stays 100% PATCH_CLASS_BOTH with 0 NEITHER cells!
        vx_mild = -3.0 * u * torch.exp(-0.5 * u * u)
        v_bg_mild_a = torch.stack((vx_mild, torch.zeros_like(xx)), dim=0)
        v_bg_mild_b = torch.stack((-vx_mild, torch.zeros_like(xx)), dim=0)
        pair_mild = build_patch_lock_pair(v_fg_zero, v_fg_zero, v_bg_mild_a, v_bg_mild_b, fg_empty, fg_empty)
        self.assertTrue(bool((pair_mild.cls_bg[fold_zone] == PATCH_CLASS_BOTH).all().item()))
        self.assertEqual(int(pair_mild.diagnostics.get("bg_neither_cells", 0)), 0)

    def test_h03b_bg_newton_localized_nan_inf_no_silent_garbage_or_both(self) -> None:
        """H-03 (b): Localized NaN/Inf in v_bg_a (and 2-sided) must never produce silent garbage
        velocities or false PATCH_CLASS_BOTH while clean background regions stay unaffected."""
        hn, wn = 32, 48
        v_fg_z2 = torch.zeros((2, hn, wn), dtype=torch.float32)
        fg_e2 = torch.zeros((hn, wn), dtype=torch.bool)
        v_bg_a_clean = torch.zeros((2, hn, wn), dtype=torch.float32)
        v_bg_a_clean[0] = 6.0
        v_bg_b_clean = torch.zeros((2, hn, wn), dtype=torch.float32)
        v_bg_b_clean[0] = -6.0

        v_bg_a_nan = v_bg_a_clean.clone()
        v_bg_a_nan[0, 12:18, 12:18] = float("nan")
        v_bg_a_nan[1, 14:16, 14:16] = float("inf")

        pair_nan = build_patch_lock_pair(v_fg_z2, v_fg_z2, v_bg_a_nan, v_bg_b_clean, fg_e2, fg_e2)
        self.assertTrue(torch.isfinite(pair_nan.v_bg_mid).all(), "Non-finite v_bg_mid leaked from localized NaN/Inf")
        self.assertGreaterEqual(int(pair_nan.diagnostics.get("n_nonfinite_v_bg_a", 0)), 36)

        # Under v_bg_a = (+6, 0), frame-A patch [12:18, 12:18] advects +3 cells right to midpoint [12:18, 15:21].
        # ZERO cells in that advected NaN shadow may be falsely marked PATCH_CLASS_BOTH!
        n_both_in_shadow = int((pair_nan.cls_bg[12:18, 15:21] == PATCH_CLASS_BOTH).sum().item())
        self.assertEqual(
            n_both_in_shadow,
            0,
            f"Advected NaN/Inf background shadow [12:18, 15:21] leaked {n_both_in_shadow} false PATCH_CLASS_BOTH cells!",
        )

        # Across EVERY cell still marked PATCH_CLASS_BOTH anywhere in the frame, v_bg_mid must match (+6.0, 0.0)
        # with zero silent NaN->0 bilinear corruption!
        both_mask = pair_nan.cls_bg == PATCH_CLASS_BOTH
        self.assertTrue(bool(both_mask.any().item()))
        max_vx_err_both = float((pair_nan.v_bg_mid[0, both_mask] - 6.0).abs().max().item())
        max_vy_err_both = float(pair_nan.v_bg_mid[1, both_mask].abs().max().item())
        self.assertLess(
            max_vx_err_both,
            0.05,
            f"Localized NaN/Inf silently corrupted v_bg_mid[0] on PATCH_CLASS_BOTH cell by {max_vx_err_both:.3f} px/frame!",
        )
        self.assertLess(
            max_vy_err_both,
            0.05,
            f"Localized NaN/Inf silently corrupted v_bg_mid[1] on PATCH_CLASS_BOTH cell by {max_vy_err_both:.3f} px/frame!",
        )

        # Clean regions far from the localized NaN/Inf patch stay 100% unaffected (PATCH_CLASS_BOTH, exact (+6, 0)).
        clean_far = torch.zeros((hn, wn), dtype=torch.bool)
        clean_far[:8, 6 : wn - 6] = True
        clean_far[24:, 6 : wn - 6] = True
        self.assertTrue(bool((pair_nan.cls_bg[clean_far] == PATCH_CLASS_BOTH).all().item()))
        self.assertLess(float((pair_nan.v_bg_mid[0, clean_far] - 6.0).abs().max().item()), 1e-5)
        self.assertLess(float(pair_nan.v_bg_mid[1, clean_far].abs().max().item()), 1e-5)

        # 2-sided localized NaN/Inf matching the exact same midpoint shadow [12:18, 15:21]:
        # frame-B [12:18, 18:24] under (-6, 0) advects -3 cells left to [12:18, 15:21] -> MUST all be NEITHER!
        v_bg_b_nan = v_bg_b_clean.clone()
        v_bg_b_nan[0, 12:18, 18:24] = float("nan")
        v_bg_b_nan[1, 14:16, 20:22] = float("-inf")
        pair_nan2 = build_patch_lock_pair(v_fg_z2, v_fg_z2, v_bg_a_nan, v_bg_b_nan, fg_e2, fg_e2)
        self.assertTrue(torch.isfinite(pair_nan2.v_bg_mid).all())
        self.assertTrue(
            bool((pair_nan2.cls_bg[12:18, 15:21] == PATCH_CLASS_NEITHER).all().item()),
            "2-sided advected NaN/Inf background shadow must demote 100% to PATCH_CLASS_NEITHER",
        )
        self.assertTrue(bool((pair_nan2.cls_bg[clean_far] == PATCH_CLASS_BOTH).all().item()))

        # Mandatory same-input negative control (Rule 3): clean unpoisoned uniform pan marks [12:18, 15:21] 100% BOTH.
        pair_clean = build_patch_lock_pair(v_fg_z2, v_fg_z2, v_bg_a_clean, v_bg_b_clean, fg_e2, fg_e2)
        self.assertTrue(bool((pair_clean.cls_bg[12:18, 15:21] == PATCH_CLASS_BOTH).all().item()))
        self.assertLess(float((pair_clean.v_bg_mid[0, 12:18, 15:21] - 6.0).abs().max().item()), 1e-5)

    def test_m01_crossing_collision_fg_fb_check_demotes_to_neither(self) -> None:
        """M-01: Opposite-velocity foreground crossing collision with use_fb_check=True must demote
        disagreeing cells out of PATCH_CLASS_BOTH to PATCH_CLASS_NEITHER (never collapse v_fg_mid to 0 under BOTH)."""
        h, w = 32, 48
        fg_a = torch.zeros((h, w), dtype=torch.bool)
        fg_b = torch.zeros((h, w), dtype=torch.bool)
        v_fg_ab = torch.zeros((2, h, w), dtype=torch.float32)
        v_fg_ba = torch.zeros((2, h, w), dtype=torch.float32)
        v_bg_zero = torch.zeros((2, h, w), dtype=torch.float32)

        # Crossing collision colliding at t = 0.5 on [6:16, 12:20]:
        #   - Object A in frame A at [6:16, 8:16] moves right (+8, 0) -> midpoint [6:16, 12:20].
        #   - Object B in frame B at [6:16, 8:16] moves left (-8, 0) in A->B (i.e. v_fg_ba = (+8, 0)) -> midpoint [6:16, 12:20].
        # Both claim foreground at t = 0.5 (ok_fg_a & ok_fg_b == True), while fb_err = 8.0 >> tol = 1.48 (fg_agree == False).
        fg_a[6:16, 8:16] = True
        fg_b[6:16, 8:16] = True
        v_fg_ab[0, 6:16, 8:16] = 8.0
        v_fg_ba[0, 6:16, 8:16] = 8.0

        # Coherent single moving object in the same scene (positive control):
        #   - Object C moves right (+6, 0) from [20:28, 8:16] in A to [20:28, 14:22] in B -> midpoint [20:28, 11:19].
        fg_a[20:28, 8:16] = True
        fg_b[20:28, 14:22] = True
        v_fg_ab[0, 20:28, 8:16] = 6.0
        v_fg_ba[0, 20:28, 14:22] = -6.0

        cross_interior = torch.zeros((h, w), dtype=torch.bool)
        cross_interior[7:15, 13:19] = True
        coh_interior = torch.zeros((h, w), dtype=torch.bool)
        coh_interior[21:27, 12:18] = True

        pair_fb_on = build_patch_lock_pair(
            v_fg_ab, v_fg_ba, v_bg_zero, v_bg_zero, fg_a, fg_b, use_fb_check=True
        )
        # 1. Disagreeing crossing cells MUST demote out of PATCH_CLASS_BOTH to PATCH_CLASS_NEITHER.
        n_cross_both = int((pair_fb_on.cls_fg[cross_interior] == PATCH_CLASS_BOTH).sum().item())
        self.assertEqual(
            n_cross_both,
            0,
            f"use_fb_check=True kept {n_cross_both} colliding crossing cells as PATCH_CLASS_BOTH (collapsed to v=0)!",
        )
        self.assertTrue(
            bool((pair_fb_on.cls_fg[cross_interior] == PATCH_CLASS_NEITHER).all().item()),
            "Colliding crossing cells with fg_agree==False must demote to PATCH_CLASS_NEITHER",
        )
        self.assertFalse(
            bool(pair_fb_on.fg_mid_mask[cross_interior].any().item()),
            "Demoted PATCH_CLASS_NEITHER crossing cells must not remain active in fg_mid_mask",
        )
        n_fg_disagree = int(
            pair_fb_on.diagnostics.get(
                "fg_fb_disagree_cells", pair_fb_on.diagnostics.get("n_fg_disagree", 0)
            )
        )
        self.assertGreaterEqual(
            n_fg_disagree,
            int(cross_interior.sum().item()),
            f"Expected diagnostics fg disagreement count >= {int(cross_interior.sum().item())}, got {n_fg_disagree}",
        )

        # 2. Coherent Object C MUST remain 100% PATCH_CLASS_BOTH with exact v_fg_mid == (+6.0, 0.0).
        self.assertTrue(bool((pair_fb_on.cls_fg[coh_interior] == PATCH_CLASS_BOTH).all().item()))
        self.assertLess(float((pair_fb_on.v_fg_mid[0, coh_interior] - 6.0).abs().max().item()), 1e-5)
        self.assertLess(float(pair_fb_on.v_fg_mid[1, coh_interior].abs().max().item()), 1e-5)

        # 3. Exact 0.0-ULP mirror symmetry under (A <-> B) stays intact with use_fb_check=True.
        pair_fb_rev = build_patch_lock_pair(
            v_fg_ba, v_fg_ab, v_bg_zero, v_bg_zero, fg_b, fg_a, use_fb_check=True
        )
        self.assertTrue(torch.equal(pair_fb_on.cls_fg == PATCH_CLASS_NEITHER, pair_fb_rev.cls_fg == PATCH_CLASS_NEITHER))
        self.assertTrue(torch.equal(pair_fb_on.cls_fg == PATCH_CLASS_BOTH, pair_fb_rev.cls_fg == PATCH_CLASS_BOTH))
        self.assertEqual(float((pair_fb_on.v_fg_mid + pair_fb_rev.v_fg_mid).abs().max().item()), 0.0)

        # 4. Mandatory same-input negative control (Rule 3): use_fb_check=False disables the gate, so the EXACT
        #    same crossing collision cells stay PATCH_CLASS_BOTH and collapse to v_fg_mid == (0.0, 0.0)!
        pair_fb_off = build_patch_lock_pair(
            v_fg_ab, v_fg_ba, v_bg_zero, v_bg_zero, fg_a, fg_b, use_fb_check=False
        )
        self.assertTrue(
            bool((pair_fb_off.cls_fg[cross_interior] == PATCH_CLASS_BOTH).all().item()),
            "Negative control (use_fb_check=False) expected crossing region to remain PATCH_CLASS_BOTH",
        )
        self.assertEqual(
            float(pair_fb_off.v_fg_mid[:, cross_interior].abs().max().item()),
            0.0,
            "Negative control (use_fb_check=False) expected opposite crossing velocities to average to 0.0",
        )
        self.assertEqual(int(pair_fb_off.diagnostics.get("fg_fb_disagree_cells", 0)), 0)

    def test_l02_thin_guard_bonferroni_chi2_3_threshold_accuracy(self) -> None:
        """L-02: run_thin_guard z_bonf must satisfy exact P(chi^2_3 > z_bonf^2) * n_px <= 0.01
        both in diagnostics and in actual runtime gating, while still detecting 2-4 px bars cleanly."""
        sigma_grain = 0.05
        for sz in (256, 512):
            n_px = sz * sz
            gen = torch.Generator().manual_seed(202600 + sz)
            grain_only = 0.5 + sigma_grain * torch.randn((sz, sz), generator=gen, dtype=torch.float32)

            res_grain = run_thin_guard(grain_only, sigma_grain=sigma_grain)
            self.assertFalse(res_grain.creates_layer)
            self.assertEqual(
                int(res_grain.thin_guard_mask.sum().item()),
                0,
                f"{sz}x{sz} pure Gaussian grain produced false ridges",
            )
            self.assertIn("z_bonferroni_chi2_3", res_grain.diagnostics)
            z_bonf = float(res_grain.diagnostics["z_bonferroni_chi2_3"])
            z_exact = self._solve_exact_chi2_3_bonf_z(n_px, alpha=0.01)
            fwer = self._chi2_3_survival(z_bonf) * float(n_px)

            # Exact Bonferroni chi^2_3 inequality: P(chi^2_3 > z_bonf^2) * n_px <= 0.01!
            with self.subTest(check="bonferroni_survival_bound", size=sz):
                self.assertLessEqual(
                    fwer,
                    0.01 * (1.0 + 1e-6),
                    f"{sz}x{sz}: z_bonf={z_bonf:.6f} violates Bonferroni chi^2_3 bound: "
                    f"P(chi^2_3 > z^2)*n_px = {fwer:.6f} > 0.01 (need z >= {z_exact:.6f})",
                )
            # Threshold must stay tight/physically derived (not absurdly over-inflated).
            self.assertLessEqual(
                z_bonf,
                z_exact + 1.25,
                f"{sz}x{sz}: z_bonf={z_bonf:.6f} is excessively inflated above exact chi^2_3 root {z_exact:.6f}",
            )

            # Verify legacy formula z_old = sqrt(2*ln(100*n_px) + 2) genuinely violates the bound (>1.7x permissive).
            z_old = math.sqrt(2.0 * math.log(100.0 * float(n_px)) + 2.0)
            fwer_old = self._chi2_3_survival(z_old) * float(n_px)
            self.assertGreater(
                fwer_old,
                0.017,
                f"Legacy formula negative control sanity check failed at {sz}x{sz}: fwer_old={fwer_old:.6f}",
            )

            # Runtime gating enforcement: construct a clean 3-px bar whose peak |lambda1|/(sigma_grain*k2_norm)
            # sits strictly at z_mid = 0.5 * (z_old + z_exact) — ABOVE buggy z_old, BELOW true z_exact!
            # Any valid Bonferroni gate MUST reject it (0 detections), proving z_bonf is genuinely enforced!
            bar_unit, _ = _render_bar_or_cylinder(
                sz, sz, angle_deg=0.0, width_px=3.0, bg=0.0, fg=1.0, center_xy=(sz * 0.5, sz * 0.5)
            )
            r_ref = run_thin_guard(bar_unit, sigma_grain=0.0)
            on_ref = r_ref.thin_guard_mask
            self.assertTrue(bool(on_ref.any().item()))
            k2_08 = self._gaussian_k2_norm(0.8)
            k2_14 = self._gaussian_k2_norm(1.4)
            lam1_ref = r_ref.response[on_ref] / (r_ref.scale_sigma[on_ref] ** 2)
            k2_ref = torch.where(
                r_ref.scale_sigma[on_ref] < 1.0,
                torch.full_like(lam1_ref, k2_08),
                torch.full_like(lam1_ref, k2_14),
            )
            z_unit_peak = float((lam1_ref / k2_ref).max().item())
            z_mid = 0.5 * (z_old + z_exact)
            sigma_sub = z_unit_peak / z_mid
            res_sub = run_thin_guard(bar_unit, sigma_grain=sigma_sub)
            with self.subTest(check="runtime_sub_bonferroni_gate", size=sz):
                self.assertEqual(
                    int(res_sub.thin_guard_mask.sum().item()),
                    0,
                    f"{sz}x{sz}: sub-Bonferroni ridge at z={z_mid:.4f} (< exact {z_exact:.4f}) was falsely accepted "
                    f"({int(res_sub.thin_guard_mask.sum().item())} px) — grain floor still using permissive z_old={z_old:.4f}!",
                )

        # Verify 2, 3, and 4 px bars embedded in 256x256 Gaussian grain (sigma_grain=0.05) remain cleanly detected
        # with zero off-bar false alarms, AND verify same-input un-gated negative control explodes with false ridges!
        sz_bar = 256
        gen_b = torch.Generator().manual_seed(202699)
        grain_256 = sigma_grain * torch.randn((sz_bar, sz_bar), generator=gen_b, dtype=torch.float32)

        # Mandatory same-input negative control (Rule 3): sigma_grain=0 on exact same 256x256 grain explodes!
        res_ungated = run_thin_guard(0.5 + grain_256, sigma_grain=0.0)
        self.assertGreater(
            int(res_ungated.thin_guard_mask.sum().item()),
            500,
            "Negative control (sigma_grain=0.0 on 256x256 grain) should fire > 500 false ridges",
        )

        interior = torch.zeros((sz_bar, sz_bar), dtype=torch.bool)
        interior[16:-16, 16:-16] = True
        for w_px in (2.0, 3.0, 4.0):
            bar_img, signed_d = _render_bar_or_cylinder(
                sz_bar, sz_bar, angle_deg=0.0, width_px=w_px, bg=0.20, fg=0.80, center_xy=(127.5, 127.5)
            )
            res_bar = run_thin_guard(bar_img + grain_256, sigma_grain=sigma_grain)
            on_bar = res_bar.thin_guard_mask & interior & (signed_d.abs() <= 1.5)
            off_bar = res_bar.thin_guard_mask & interior & (signed_d.abs() > 0.5 * w_px + 2.0)
            self.assertGreaterEqual(
                int(on_bar.sum().item()),
                150,
                f"256x256 {w_px}px bar lost under tightened Bonferroni floor: got {int(on_bar.sum().item())} px",
            )
            self.assertEqual(
                int(off_bar.sum().item()),
                0,
                f"256x256 {w_px}px bar leaked {int(off_bar.sum().item())} off-bar grain false alarms!",
            )


if __name__ == "__main__":
    unittest.main()
