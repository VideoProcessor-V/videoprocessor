"""Cross-Model Independent Adversarial Red-Team Tests (Wave 2) for stations.lit_front_see_through.

Strictly CPU-only, deterministic, zero GPU/CUDA, zero bytecode emission, authored
blindly from the public API contract and upstream literature specs (Items 1 and 3b).

Covers Wave 2 adversarial failure modes:
1. Item 1 `front_fixed`: stationary textured wall/strips BEHIND a foreground mover
   (`fence_in_front=False`) under (a) corrupted `v_fwd` and (b) stopping / sharply
   turning mover must NEVER false-promote (`front_fixed_mask.sum() == 0`), paired
   with same-input `fence_in_front=True` positive controls (`recall > 0.70`).
2. Item 3b-A `detect_see_through`: wide `8-10 px` motion-blurred (box shutter
   integration of binary opaque mask) and `8-10 px` optical defocus-blurred
   (`sigma = 3.8 px` Gaussian PSF) solid opaque rims must stay suppressed
   (`degree.max() < 0.10`, `degree.mean() < 0.02`), paired with same-input 50%
   see-through veil positive control (`degree > 0.35`).
3. Item 3b-A/C `detect_see_through`: coherent 50% veil over a person walking
   behind it must NOT punch a 5-px zero-degree cutout ring around the person's
   silhouette (`min > 0.25`, `p10 > 0.25`), paired with no-veil opaque negative
   control (`< 0.10`).
4. Item 3b-C Mode 4 (`separate`):
   - Smooth dark coat (`Y ~ 100..160` in 10-bit and normalized `[0, 1]`) moving
     cleanly over a bright scene (both solid and blended through a clean neutral
     veil) must NOT falsely trigger `dark_smoke` fallback, paired with true
     Beer-Lambert multiplicative/absorptive dark-smoke control where background
     texture visibly attenuates behind smoke.
   - Smooth monotonic transition across `s in (0.05, 0.25, 0.50, 0.75, 0.95, 0.99, 1.0)`
     with zero blowup/jump near `s = 1.0`, accurate match to analytic frame `k+1`
     at `s = 1.0`, and time-reversal mirror symmetry `draw(I0, I1, s)` vs
     `draw(I1, I0, 1 - s)` under negated velocities.
5. Public-API coarse/anisotropic flow-resolution scaling (`M-25`, zero private imports):
   proportional `(W / w_f, H / h_f)` pixel-unit scaling across isotropic (`2x`, `0.5x`) and
   anisotropic (`(2x H, 3x W)`, `(0.5x H, 0.25x W)`) flow inputs driven strictly through
   `detect_see_through`, `draw_see_through`, and `detect_front_fixed` with unscaled negative controls.
6. 4-Funnel Audit Wave 3 Red-Team proofs:
   - `H-05`: Bounded tiled working-set memory (`<= 512` 32x32 tiles per materialized batch) in
     public `detect_see_through` over `> 600` overlapping tiles (`384 x 512`, 713 tiles) via
     deterministic `TorchFunctionMode` allocation tracking + two-layer veil & opaque control.
   - `H-03`: Fixed-point lookback steep non-invertible shear (`du/dx < -2.0` at `s = 0.5`) and
     localized NaN/Inf flow injection through public `draw_see_through_all_modes` — finite output,
     zero non-finite leakage to clean pixels, and explicit divergence / non-finite diagnostics.
   - `M-03`: Dark 10-bit night float32 frames (`Y in [64, 220]`, `max <= 255.5`) across
     `estimate_noise_scale`, `detect_front_fixed`, `detect_see_through`, `draw_see_through`, and
     `draw_see_through_all_modes` — explicit `bit_depth=10` / `intensity_range=1023.0` support,
     Rule-4 `scale_inferred` diagnostics, zero silent `4.01x` 8-bit misclassification on float32,
     and same-input `uint8` 8-bit negative control.
"""

from __future__ import annotations

import os
import sys

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
sys.dont_write_bytecode = True

import math
import unittest
from typing import Any, Dict, List, Optional, Sequence, Tuple

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

import torch
import torch.nn.functional as F
from torch.overrides import TorchFunctionMode

from stations.lit_front_see_through import (
    FrontFixedOutput,
    SeeThroughDetectOutput,
    SeeThroughDrawOutput,
    detect_front_fixed,
    detect_see_through,
    draw_see_through,
    draw_see_through_all_modes,
    estimate_noise_scale,
)

DEVICE = torch.device("cpu")


# ---------------------------------------------------------------------------
# Deterministic analytic synthetic scene & optics helpers (CPU only)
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
) -> torch.Tensor:
    """Smooth non-separable 3-channel background texture strictly inside [lo, hi]."""
    f0 = (
        0.38 * torch.sin(2.0 * math.pi * xx / 17.0 + 0.4 * torch.cos(2.0 * math.pi * yy / 23.0))
        + 0.34 * torch.cos(2.0 * math.pi * yy / 15.0 - 0.3 * torch.sin(2.0 * math.pi * xx / 19.0))
        + 0.28 * torch.sin(2.0 * math.pi * (xx * 0.7 + yy * 0.7) / 13.0)
    )
    f1 = (
        0.36 * torch.sin(2.0 * math.pi * (xx * 0.8 - yy * 0.6) / 16.0 + 0.7)
        + 0.36 * torch.cos(2.0 * math.pi * (xx * 0.3 + yy * 0.9) / 21.0 - 0.5)
        + 0.28 * torch.sin(2.0 * math.pi * xx / 11.0)
    )
    f2 = (
        0.35 * torch.cos(2.0 * math.pi * (xx * 0.5 + yy * 0.85) / 14.0 + 1.1)
        + 0.35 * torch.sin(2.0 * math.pi * (xx * 0.9 - yy * 0.4) / 18.0 - 0.3)
        + 0.30 * torch.cos(2.0 * math.pi * yy / 12.0 + 0.2)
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
    """Distinct second-layer 3-channel veil texture."""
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
    """High-contrast textured vertical strip / fence bar distinct from background and mover."""
    b0 = 0.50 + 0.35 * torch.sin(2.0 * math.pi * yy / 9.0) * torch.cos(2.0 * math.pi * xx / 7.0)
    b1 = 0.32 + 0.30 * torch.cos(2.0 * math.pi * yy / 11.0 + 0.8)
    b2 = 0.20 + 0.24 * torch.sin(2.0 * math.pi * (xx + yy) / 8.0)
    return torch.stack([b0, b1, b2], dim=0).clamp(0.05, 0.95)


def _tex_mover(xx: torch.Tensor, yy: torch.Tensor) -> torch.Tensor:
    """High-contrast textured moving foreground body distinct from background and strips."""
    m0 = 0.22 + 0.25 * torch.cos(2.0 * math.pi * xx / 8.0 + 0.5)
    m1 = 0.72 + 0.22 * torch.sin(2.0 * math.pi * (xx - yy) / 9.0)
    m2 = 0.68 + 0.24 * torch.cos(2.0 * math.pi * yy / 7.0 - 0.4)
    return torch.stack([m0, m1, m2], dim=0).clamp(0.05, 0.95)


def _const_flow(h: int, w: int, vx: float, vy: float) -> torch.Tensor:
    flow = torch.empty((2, h, w), device=DEVICE, dtype=torch.float32)
    flow[0] = vx
    flow[1] = vy
    return flow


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


def _gaussian_blur_2d(t_chw: torch.Tensor, sigma: float) -> torch.Tensor:
    """Exact separable 2D Gaussian PSF convolution with replicate border padding."""
    radius = int(math.ceil(4.0 * sigma))
    coords = torch.arange(-radius, radius + 1, device=DEVICE, dtype=t_chw.dtype)
    k1d = torch.exp(-0.5 * (coords / sigma) ** 2)
    k1d = k1d / k1d.sum()

    c = t_chw.shape[0]
    x = t_chw.unsqueeze(0)
    x = F.pad(x, (radius, radius, 0, 0), mode="replicate")
    kx = k1d.view(1, 1, 1, -1).expand(c, 1, 1, -1)
    x = F.conv2d(x, kx, groups=c)

    x = F.pad(x, (0, 0, radius, radius), mode="replicate")
    ky = k1d.view(1, 1, -1, 1).expand(c, 1, -1, 1)
    x = F.conv2d(x, ky, groups=c)
    return x.squeeze(0)


def _resize_mask_nearest(mask_hw: torch.Tensor, target_hw: Tuple[int, int]) -> torch.Tensor:
    if tuple(mask_hw.shape) == tuple(target_hw):
        return mask_hw
    resized = F.interpolate(
        mask_hw.to(torch.float32).unsqueeze(0).unsqueeze(0),
        size=target_hw,
        mode="nearest",
    ).squeeze(0).squeeze(0)
    return resized > 0.5


def _dilate_bool(mask_hw: torch.Tensor, radius: int) -> torch.Tensor:
    if radius <= 0:
        return mask_hw
    k = 2 * radius + 1
    x = mask_hw.to(torch.float32).unsqueeze(0).unsqueeze(0)
    y = F.max_pool2d(x, kernel_size=k, stride=1, padding=radius)
    return y.squeeze(0).squeeze(0) > 0.5


def _erode_bool(mask_hw: torch.Tensor, radius: int) -> torch.Tensor:
    if radius <= 0:
        return mask_hw
    return ~_dilate_bool(~mask_hw, radius)


def _build_fence_vs_wall_sequence(
    *,
    h: int,
    w: int,
    fence_in_front: bool,
    strips_x: Sequence[Tuple[float, float]],
    mover_positions: Sequence[Tuple[float, float]],
    mover_w: float,
    mover_h: float,
    v_cam: Tuple[float, float] = (0.0, 0.0),
    anchor_idx: int = 1,
) -> Tuple[
    List[torch.Tensor],
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
]:
    """Render 4-frame camera-motion strips + arbitrary-trajectory foreground mover.

    mover_positions[t] gives the mover's top-left (x0, y0) in camera-compensated
    scene coordinates at frame index t; camera pan shifts the whole scene by
    (t - anchor_idx) * v_cam.
    """
    xx, yy = _coord_grid(h, w)
    vcx, vcy = v_cam

    frames: List[torch.Tensor] = []
    strip_masks: List[torch.Tensor] = []
    mover_masks: List[torch.Tensor] = []

    ax0, ay0 = mover_positions[anchor_idx]
    for t, (mx0, my0) in enumerate(mover_positions):
        dt = float(t - anchor_idx)
        cx_shift = dt * vcx
        cy_shift = dt * vcy

        mdx = (mx0 - ax0) + cx_shift
        mdy = (my0 - ay0) + cy_shift

        bg = _tex_scene(xx - cx_shift, yy - cy_shift, lo=0.14, hi=0.62)
        bar_tex = _tex_bar(xx - cx_shift, yy - cy_shift)
        mov_tex = _tex_mover(xx - mdx, yy - mdy)

        strip_mask = torch.zeros((h, w), device=DEVICE, dtype=torch.bool)
        for sx0, sx1 in strips_x:
            strip_mask = strip_mask | ((xx >= sx0 + cx_shift) & (xx < sx1 + cx_shift))

        mover_mask = (
            (xx >= mx0 + cx_shift)
            & (xx < mx0 + mover_w + cx_shift)
            & (yy >= my0 + cy_shift)
            & (yy < my0 + mover_h + cy_shift)
        )

        img = bg.clone()
        if fence_in_front:
            img[:, mover_mask] = mov_tex[:, mover_mask]
            img[:, strip_mask] = bar_tex[:, strip_mask]
        else:
            img[:, strip_mask] = bar_tex[:, strip_mask]
            img[:, mover_mask] = mov_tex[:, mover_mask]

        frames.append(img)
        strip_masks.append(strip_mask)
        mover_masks.append(mover_mask)

    v_cam_fwd = _const_flow(h, w, vcx, vcy)
    v_cam_bwd = _const_flow(h, w, -vcx, -vcy)
    v_cam_next_fwd = _const_flow(h, w, vcx, vcy)

    nx0, ny0 = mover_positions[anchor_idx + 1]
    px0, py0 = mover_positions[anchor_idx - 1]
    vx_fwd_mov = (nx0 - ax0) + vcx
    vy_fwd_mov = (ny0 - ay0) + vcy
    vx_bwd_mov = (px0 - ax0) - vcx
    vy_bwd_mov = (py0 - ay0) - vcy

    vis_mov_k = mover_masks[anchor_idx] & (
        ~strip_masks[anchor_idx] if fence_in_front else torch.ones_like(mover_masks[anchor_idx])
    )
    v_fwd = v_cam_fwd.clone()
    v_bwd = v_cam_bwd.clone()
    v_fwd[0, vis_mov_k] = vx_fwd_mov
    v_fwd[1, vis_mov_k] = vy_fwd_mov
    v_bwd[0, vis_mov_k] = vx_bwd_mov
    v_bwd[1, vis_mov_k] = vy_bwd_mov

    return (
        frames,
        v_fwd,
        v_bwd,
        v_cam_fwd,
        v_cam_bwd,
        v_cam_next_fwd,
        strip_masks[anchor_idx],
        vis_mov_k,
    )


# ---------------------------------------------------------------------------
# Case 1: Item 1 `front_fixed` — Behind-Mover Stationary Wall Under Hostile Flow & Motion
# ---------------------------------------------------------------------------


class TestWave2FrontFixedBehindMoverHostile(unittest.TestCase):
    def test_1a_behind_mover_wall_corrupted_vfwd_never_promotes(self):
        h, w = 64, 96
        # Cell-aligned 8-px fence/wall strips (2 cells wide at cell_size=4) so positive control
        # measures true occlusion detection rather than half-cell quantization.
        strips = [(32.0, 40.0), (48.0, 56.0)]
        mover_pos = [(12.0, 8.0), (20.0, 8.0), (28.0, 8.0), (36.0, 8.0)]
        mover_w, mover_h = 44.0, 48.0
        xx, yy = _coord_grid(h, w)

        def _corrupt_vfwd(
            v_fwd_clean: torch.Tensor, mov_mask: torch.Tensor, bias_xy: Tuple[float, float]
        ) -> torch.Tensor:
            corrupted = v_fwd_clean.clone()
            rim = _dilate_bool(mov_mask, 2) & (~_erode_bool(mov_mask, 3))
            halo = _dilate_bool(mov_mask, 2) & (~mov_mask)
            jitter_x = 1.1 * torch.sin(2.0 * math.pi * xx / 7.0 + 0.3 * yy)
            jitter_y = 1.1 * torch.cos(2.0 * math.pi * yy / 6.0 - 0.2 * xx)

            corrupted[0, mov_mask] += 0.5 * bias_xy[0] + jitter_x[mov_mask]
            corrupted[1, mov_mask] += 0.5 * bias_xy[1] + jitter_y[mov_mask]
            corrupted[0, rim] += 0.5 * bias_xy[0]
            corrupted[1, rim] += 0.5 * bias_xy[1]
            corrupted[0, halo] = v_fwd_clean[0, mov_mask].median() * 0.65 + bias_xy[0] * 0.5
            corrupted[1, halo] = v_fwd_clean[1, mov_mask].median() * 0.65 + bias_xy[1] * 0.5
            return corrupted

        # 1. Mandatory same-input positive control FIRST: fence strips strictly IN FRONT of mover!
        (
            frames_front,
            vf_f,
            vb_f,
            vcf_f,
            vcb_f,
            vcn_f,
            strip_mask_f,
            _,
        ) = _build_fence_vs_wall_sequence(
            h=h,
            w=w,
            fence_in_front=True,
            strips_x=strips,
            mover_positions=mover_pos,
            mover_w=mover_w,
            mover_h=mover_h,
            v_cam=(0.0, 0.0),
        )
        out_front = detect_front_fixed(
            frames_front,
            vf_f,
            vb_f,
            vcf_f,
            vcb_f,
            anchor_idx=1,
            v_cam_next_fwd=vcn_f,
            cell_size=4,
        )
        self.assertIsInstance(out_front, FrontFixedOutput)
        gt_fence_crossed = strip_mask_f & (yy >= 12) & (yy < 52)
        gt_eval = _resize_mask_nearest(gt_fence_crossed, out_front.front_fixed_mask.shape)
        recall = float((out_front.front_fixed_mask & gt_eval).sum().item()) / max(
            float(gt_eval.sum().item()), 1.0
        )
        self.assertGreater(
            recall,
            0.70,
            f"Positive control failed: true foreground fence strips recall={recall:.3f} must exceed 0.70",
        )

        # 2. Hostile behind-mover case (fence_in_front=False) with overshooting & undershooting corrupted v_fwd.
        for label, v_cam, bias in (
            ("static_cam_overshoot_vfwd", (0.0, 0.0), (3.5, 2.5)),
            ("panning_cam_undershoot_vfwd", (-2.0, 0.5), (-3.0, -2.0)),
        ):
            (
                frames_behind,
                vf_b,
                vb_b,
                vcf_b,
                vcb_b,
                vcn_b,
                _,
                mov_k_b,
            ) = _build_fence_vs_wall_sequence(
                h=h,
                w=w,
                fence_in_front=False,
                strips_x=strips,
                mover_positions=mover_pos,
                mover_w=mover_w,
                mover_h=mover_h,
                v_cam=v_cam,
            )
            vf_corrupt = _corrupt_vfwd(vf_b, mov_k_b, bias_xy=bias)
            out_behind = detect_front_fixed(
                frames_behind,
                vf_corrupt,
                vb_b,
                vcf_b,
                vcb_b,
                anchor_idx=1,
                v_cam_next_fwd=vcn_b,
                cell_size=4,
            )
            false_px = int(out_behind.front_fixed_mask.sum().item())
            self.assertEqual(
                false_px,
                0,
                f"Behind-mover wall ({label}, fence_in_front=False) falsely promoted {false_px} pixels!",
            )

    def test_1b_behind_mover_wall_stopping_and_turning_mover_never_promotes(self):
        h, w = 64, 96
        strips = [(32.0, 40.0), (48.0, 56.0)]
        _, yy = _coord_grid(h, w)

        # 1. Mandatory same-input positive control FIRST: exact same 8-px textured fence strips
        #    placed strictly IN FRONT of a sharply turning foreground mover!
        #    k-1 -> k: (+8, -4); k -> k+1: sharp vertical turn (+8, +8); k+1 -> k+2: (+8, +8).
        fwd_turn_pos = [(12.0, 12.0), (20.0, 8.0), (28.0, 16.0), (36.0, 24.0)]
        (
            frames_turn_front,
            vf_tf,
            vb_tf,
            vcf_tf,
            vcb_tf,
            vcn_tf,
            strip_mask_tf,
            _,
        ) = _build_fence_vs_wall_sequence(
            h=h,
            w=w,
            fence_in_front=True,
            strips_x=strips,
            mover_positions=fwd_turn_pos,
            mover_w=44.0,
            mover_h=40.0,
            v_cam=(0.0, 0.0),
        )
        out_turn_front = detect_front_fixed(
            frames_turn_front,
            vf_tf,
            vb_tf,
            vcf_tf,
            vcb_tf,
            anchor_idx=1,
            v_cam_next_fwd=vcn_tf,
            cell_size=4,
        )
        gt_turn_fence = strip_mask_tf & (yy >= 16) & (yy < 44)
        gt_turn_eval = _resize_mask_nearest(gt_turn_fence, out_turn_front.front_fixed_mask.shape)
        recall_turn = float((out_turn_front.front_fixed_mask & gt_turn_eval).sum().item()) / max(
            float(gt_turn_eval.sum().item()), 1.0
        )
        self.assertGreater(
            recall_turn,
            0.70,
            f"Positive control failed: foreground fence in front of turning mover recall={recall_turn:.3f} <= 0.70",
        )

        # 2. Hostile behind-mover trajectories (fence_in_front=False):
        #    - stopping_mover: (+10, 0) from k-1->k, then complete stop (0, 0) at k->k+1->k+2
        #    - reversing_uturn_mover: (+10, 0) from k-1->k, then reverses/turns (-8, +8)
        #    - right_angle_turn_mover: (+10, 0) from k-1->k, then 90-deg turn (0, +10)
        #    - forward_turning_mover: exact same fwd_turn_pos trajectory as positive control above!
        stop_pos = [(14.0, 8.0), (24.0, 8.0), (24.0, 8.0), (24.0, 8.0)]
        uturn_pos = [(14.0, 6.0), (24.0, 6.0), (16.0, 14.0), (8.0, 22.0)]
        ortho_turn_pos = [(14.0, 6.0), (24.0, 6.0), (24.0, 16.0), (24.0, 26.0)]

        failures = []
        for label, pos, mw, mh in (
            ("stopping_mover", stop_pos, 36.0, 48.0),
            ("reversing_uturn_mover", uturn_pos, 38.0, 42.0),
            ("right_angle_turn_mover", ortho_turn_pos, 38.0, 38.0),
            ("forward_turning_mover", fwd_turn_pos, 44.0, 40.0),
        ):
            (
                frames_b,
                vf_b,
                vb_b,
                vcf_b,
                vcb_b,
                vcn_b,
                _,
                _,
            ) = _build_fence_vs_wall_sequence(
                h=h,
                w=w,
                fence_in_front=False,
                strips_x=strips,
                mover_positions=pos,
                mover_w=mw,
                mover_h=mh,
                v_cam=(0.0, 0.0),
            )
            out_b = detect_front_fixed(
                frames_b,
                vf_b,
                vb_b,
                vcf_b,
                vcb_b,
                anchor_idx=1,
                v_cam_next_fwd=vcn_b,
                cell_size=4,
            )
            false_px = int(out_b.front_fixed_mask.sum().item())
            if false_px != 0:
                failures.append(f"{label}: falsely promoted {false_px} pixels")

        self.assertEqual(
            failures,
            [],
            "Behind-mover stationary wall falsely promoted under stopping/turning mover: "
            + "; ".join(failures),
        )


# ---------------------------------------------------------------------------
# Case 2: Item 3b-A `detect_see_through` — Wide 8-10 px Motion- & Defocus-Blurred Solid Rims
# ---------------------------------------------------------------------------


class TestWave2SeeThroughWideBlurredOpaqueRims(unittest.TestCase):
    def _assert_same_scene_50pct_veil_positive_control(
        self,
        h: int,
        w: int,
        v_scene: Tuple[float, float],
        v_fg: Tuple[float, float],
        fg_box: Tuple[float, float, float, float],
    ) -> None:
        xx, yy = _coord_grid(h, w)
        fg_x0, fg_x1, fg_y0, fg_y1 = fg_box
        veil_frames: List[torch.Tensor] = []
        for t in (-1.0, 0.0, +1.0):
            bg_t = _tex_scene(xx - v_scene[0] * t, yy - v_scene[1] * t)
            fg_t = _tex_mover(xx - v_fg[0] * t, yy - v_fg[1] * t)
            patch_t = (
                (xx >= fg_x0 + v_fg[0] * t)
                & (xx < fg_x1 + v_fg[0] * t)
                & (yy >= fg_y0 + v_fg[1] * t)
                & (yy < fg_y1 + v_fg[1] * t)
            ).to(torch.float32).unsqueeze(0)
            a_t = 0.50 * patch_t
            veil_frames.append((1.0 - a_t) * bg_t + a_t * fg_t)

        v_sc_fwd = _const_flow(h, w, v_scene[0], v_scene[1])
        v_sc_bwd = _const_flow(h, w, -v_scene[0], -v_scene[1])
        out_veil = detect_see_through(
            veil_frames[0], veil_frames[1], veil_frames[2], v_sc_fwd, v1_bwd=v_sc_bwd
        )
        self.assertIsInstance(out_veil, SeeThroughDetectOutput)
        veil_core_full = (
            (xx >= fg_x0 + 14.0)
            & (xx < fg_x1 - 14.0)
            & (yy >= fg_y0 + 12.0)
            & (yy < fg_y1 - 12.0)
        )
        veil_core_deg = _resize_mask_nearest(veil_core_full, out_veil.degree.shape)
        veil_deg_mean = float(out_veil.degree[veil_core_deg].mean().item())
        self.assertGreater(
            veil_deg_mean,
            0.35,
            f"Positive control failed: true 50% veil over identical scene/motion got degree={veil_deg_mean:.4f} <= 0.35",
        )

    def test_2a_wide_9px_motion_blurred_opaque_rim_rejected(self):
        h, w = 96, 128
        xx, yy = _coord_grid(h, w)
        v_scene = (0.0, 0.5)
        v_fg = (9.0, 0.5)  # 9.0 px/frame speed -> exact 9.0 px physical open-shutter blur
        fg_box = (34.0, 94.0, 20.0, 76.0)
        fg_x0, fg_x1, fg_y0, fg_y1 = fg_box

        # 1. Mandatory same-input positive control FIRST.
        self._assert_same_scene_50pct_veil_positive_control(h, w, v_scene, v_fg, fg_box)

        # 2. Physical box-shutter integration over 33 sub-exposures of a strictly binary {0, 1} opaque object.
        n_sub = 33
        shutter_offsets = torch.linspace(-0.5, 0.5, n_sub, device=DEVICE, dtype=torch.float32)
        mblur_frames: List[torch.Tensor] = []
        mblur_alphas: List[torch.Tensor] = []
        for t in (-1.0, 0.0, +1.0):
            acc = torch.zeros((3, h, w), device=DEVICE, dtype=torch.float32)
            acc_alpha = torch.zeros((h, w), device=DEVICE, dtype=torch.float32)
            for u in shutter_offsets.tolist():
                tau = t + u
                bg_u = _tex_scene(xx - v_scene[0] * tau, yy - v_scene[1] * tau)
                fg_u = _tex_mover(xx - v_fg[0] * tau, yy - v_fg[1] * tau)
                mask_u = (
                    (xx >= fg_x0 + v_fg[0] * tau)
                    & (xx < fg_x1 + v_fg[0] * tau)
                    & (yy >= fg_y0 + v_fg[1] * tau)
                    & (yy < fg_y1 + v_fg[1] * tau)
                )
                acc = acc + torch.where(mask_u.unsqueeze(0), fg_u, bg_u)
                acc_alpha = acc_alpha + mask_u.to(torch.float32)
            mblur_frames.append(acc / float(n_sub))
            mblur_alphas.append(acc_alpha / float(n_sub))

        mid_row_alpha = mblur_alphas[1][h // 2, :]
        ramp_width = int(((mid_row_alpha > 0.08) & (mid_row_alpha < 0.92)).sum().item()) // 2
        self.assertGreaterEqual(ramp_width, 7)
        self.assertLessEqual(ramp_width, 11)

        v_sc_fwd = _const_flow(h, w, v_scene[0], v_scene[1])
        v_sc_bwd = _const_flow(h, w, -v_scene[0], -v_scene[1])
        v_fg_fwd = _const_flow(h, w, v_fg[0], v_fg[1])
        v_fg_bwd = _const_flow(h, w, -v_fg[0], -v_fg[1])

        # Realistic blur-ramped primary optical flow across the 9 px shutter-blurred rim,
        # plus camera/background global motion flow.
        a_k = mblur_alphas[1].unsqueeze(0)
        v1_ramped_fwd = (1.0 - a_k) * v_sc_fwd + a_k * v_fg_fwd
        v1_ramped_bwd = (1.0 - a_k) * v_sc_bwd + a_k * v_fg_bwd

        violations = []
        for label, vf, vb in (
            ("blur_ramped_flow", v1_ramped_fwd, v1_ramped_bwd),
            ("scene_global_flow", v_sc_fwd, v_sc_bwd),
        ):
            out = detect_see_through(mblur_frames[0], mblur_frames[1], mblur_frames[2], vf, v1_bwd=vb)
            self.assertTrue(torch.isfinite(out.degree).all())
            d_max = float(out.degree.max().item())
            d_mean = float(out.degree.mean().item())
            if d_max >= 0.10 or d_mean >= 0.02:
                violations.append(f"{label}: max={d_max:.4f} (<0.10), mean={d_mean:.4f} (<0.02)")

        self.assertEqual(
            violations,
            [],
            "Wide 9px motion-blurred solid opaque rim falsely detected as see_through: "
            + "; ".join(violations),
        )

    def test_2b_wide_10px_defocus_blurred_opaque_rim_rejected(self):
        h, w = 96, 128
        xx, yy = _coord_grid(h, w)
        v_scene = (0.0, 0.5)
        v_fg = (9.0, 0.5)
        fg_box = (34.0, 94.0, 20.0, 76.0)
        fg_x0, fg_x1, fg_y0, fg_y1 = fg_box

        # 1. Mandatory same-input positive control FIRST.
        self._assert_same_scene_50pct_veil_positive_control(h, w, v_scene, v_fg, fg_box)

        # 2. Optical defocus blur: sigma = 3.8 px Gaussian PSF (10%-90% edge width = 9.74 px in [8, 10] px).
        sigma_opt = 3.8
        defocus_frames: List[torch.Tensor] = []
        defocus_alphas: List[torch.Tensor] = []
        for t in (-1.0, 0.0, +1.0):
            bg_t = _tex_scene(xx - v_scene[0] * t, yy - v_scene[1] * t)
            fg_t = _tex_mover(xx - v_fg[0] * t, yy - v_fg[1] * t)
            sharp_mask = (
                (xx >= fg_x0 + v_fg[0] * t)
                & (xx < fg_x1 + v_fg[0] * t)
                & (yy >= fg_y0 + v_fg[1] * t)
                & (yy < fg_y1 + v_fg[1] * t)
            ).to(torch.float32).unsqueeze(0)
            alpha_opt = _gaussian_blur_2d(sharp_mask, sigma_opt)
            fg_premult_opt = _gaussian_blur_2d(sharp_mask * fg_t, sigma_opt)
            defocus_frames.append((1.0 - alpha_opt) * bg_t + fg_premult_opt)
            defocus_alphas.append(alpha_opt.squeeze(0))

        mid_row_opt = defocus_alphas[1][h // 2, :]
        ramp_width_opt = int(((mid_row_opt > 0.10) & (mid_row_opt < 0.90)).sum().item()) // 2
        self.assertGreaterEqual(ramp_width_opt, 8)
        self.assertLessEqual(ramp_width_opt, 11)

        v_sc_fwd = _const_flow(h, w, v_scene[0], v_scene[1])
        v_sc_bwd = _const_flow(h, w, -v_scene[0], -v_scene[1])
        v_fg_fwd = _const_flow(h, w, v_fg[0], v_fg[1])
        v_fg_bwd = _const_flow(h, w, -v_fg[0], -v_fg[1])

        a_k = defocus_alphas[1].unsqueeze(0)
        v1_ramped_fwd = (1.0 - a_k) * v_sc_fwd + a_k * v_fg_fwd
        v1_ramped_bwd = (1.0 - a_k) * v_sc_bwd + a_k * v_fg_bwd

        violations = []
        for label, vf, vb in (
            ("blur_ramped_flow", v1_ramped_fwd, v1_ramped_bwd),
            ("scene_global_flow", v_sc_fwd, v_sc_bwd),
        ):
            out = detect_see_through(
                defocus_frames[0], defocus_frames[1], defocus_frames[2], vf, v1_bwd=vb
            )
            self.assertTrue(torch.isfinite(out.degree).all())
            d_max = float(out.degree.max().item())
            d_mean = float(out.degree.mean().item())
            if d_max >= 0.10 or d_mean >= 0.02:
                violations.append(f"{label}: max={d_max:.4f} (<0.10), mean={d_mean:.4f} (<0.02)")

        self.assertEqual(
            violations,
            [],
            "Wide ~10px defocus-blurred solid opaque rim falsely detected as see_through: "
            + "; ".join(violations),
        )


# ---------------------------------------------------------------------------
# Case 3: Item 3b-A/C — Coherent 50% Veil Over Person Walking Behind It (NO 5-px Hole!)
# ---------------------------------------------------------------------------


class TestWave2VeilOverWalkingPersonNoHole(unittest.TestCase):
    def test_3_coherent_50pct_veil_over_walking_person_has_no_zero_degree_cutout_ring(self):
        h, w = 112, 128
        xx, yy = _coord_grid(h, w)
        v_bg = (-1.5, 0.0)
        v_person = (4.5, 0.0)
        v_veil = (-3.5, 2.5)
        px0, px1 = 44.0, 84.0
        py0, py1 = 26.0, 86.0

        frames_with_veil: List[torch.Tensor] = []
        frames_no_veil: List[torch.Tensor] = []
        person_masks: List[torch.Tensor] = []

        for t in (-1.0, 0.0, +1.0):
            bg_t = _tex_scene(xx - v_bg[0] * t, yy - v_bg[1] * t, lo=0.15, hi=0.68)
            person_t = _tex_mover(xx - v_person[0] * t, yy - v_person[1] * t)
            veil_t = _tex_veil(xx - v_veil[0] * t, yy - v_veil[1] * t, lo=0.22, hi=0.84)
            p_mask = (
                (xx >= px0 + v_person[0] * t)
                & (xx < px1 + v_person[0] * t)
                & (yy >= py0 + v_person[1] * t)
                & (yy < py1 + v_person[1] * t)
            )
            behind_scene = torch.where(p_mask.unsqueeze(0), person_t, bg_t)
            frames_no_veil.append(behind_scene)
            frames_with_veil.append(0.50 * behind_scene + 0.50 * veil_t)
            person_masks.append(p_mask)

        person_k = person_masks[1]
        person_rim_full = _dilate_bool(person_k, 3) & (~_erode_bool(person_k, 3))
        # Inner unoccluded rim on the person (neither person nor veil is occluded across k-1..k+1).
        person_inner_rim_full = person_k & (~_erode_bool(person_k, 3))
        vert_occlusion_rims_full = (
            (((xx - px0).abs() <= 3.0) | ((xx - px1).abs() <= 3.0))
            & (yy >= py0 + 4.0)
            & (yy < py1 - 4.0)
        )

        v_scene_person_fwd = _const_flow(h, w, v_bg[0], v_bg[1])
        v_scene_person_bwd = _const_flow(h, w, -v_bg[0], -v_bg[1])
        v_scene_person_fwd[0, person_k] = v_person[0]
        v_scene_person_fwd[1, person_k] = v_person[1]
        v_scene_person_bwd[0, person_k] = -v_person[0]
        v_scene_person_bwd[1, person_k] = -v_person[1]

        # 1. Mandatory same-input negative control FIRST: opaque person walking with NO veil stays < 0.10.
        out_no_veil = detect_see_through(
            frames_no_veil[0],
            frames_no_veil[1],
            frames_no_veil[2],
            v_scene_person_fwd,
            v1_bwd=v_scene_person_bwd,
        )
        rim_no_veil_mask = _resize_mask_nearest(person_rim_full, out_no_veil.degree.shape)
        self.assertLess(
            float(out_no_veil.degree[rim_no_veil_mask].max().item()),
            0.10,
            "Negative control failed: opaque walking person with NO veil must stay < 0.10 along rim",
        )
        self.assertLess(
            float(out_no_veil.degree.max().item()),
            0.10,
            "Negative control failed: opaque walking person with NO veil must stay < 0.10 everywhere",
        )

        # 2. Positive adversarial check: 50% coherent veil over walking person MUST NOT have a 5-px cutout hole!
        v_veil_fwd = _const_flow(h, w, v_veil[0], v_veil[1])
        v_veil_bwd = _const_flow(h, w, -v_veil[0], -v_veil[1])

        hole_failures = []
        for label, vf, vb in (
            ("behind_veil_piecewise_flow", v_scene_person_fwd, v_scene_person_bwd),
            ("veil_primary_flow", v_veil_fwd, v_veil_bwd),
        ):
            out = detect_see_through(
                frames_with_veil[0], frames_with_veil[1], frames_with_veil[2], vf, v1_bwd=vb
            )
            self.assertTrue(torch.isfinite(out.degree).all())
            rim_deg_mask = _resize_mask_nearest(person_rim_full, out.degree.shape)
            inner_deg_mask = _resize_mask_nearest(person_inner_rim_full, out.degree.shape)
            vert_deg_mask = _resize_mask_nearest(vert_occlusion_rims_full, out.degree.shape)

            rim_vals = out.degree[rim_deg_mask]
            inner_vals = out.degree[inner_deg_mask]
            vert_vals = out.degree[vert_deg_mask]
            rim_min = float(rim_vals.min().item())
            rim_p10 = float(torch.quantile(rim_vals, 0.10).item())
            inner_min = float(inner_vals.min().item())
            vert_min = float(vert_vals.min().item())
            vert_p10 = float(torch.quantile(vert_vals, 0.10).item())

            if (
                rim_p10 <= 0.25
                or vert_p10 <= 0.25
                or inner_min <= 0.25
                or rim_min <= 0.12
                or vert_min <= 0.12
            ):
                hole_failures.append(
                    f"{label}: rim(min={rim_min:.4f}, p10={rim_p10:.4f}), "
                    f"inner_min={inner_min:.4f}, vert_rim(min={vert_min:.4f}, p10={vert_p10:.4f})"
                )

        self.assertEqual(
            hole_failures,
            [],
            "5-px zero-degree cutout ring punched around person walking behind coherent 50% veil: "
            + "; ".join(hole_failures),
        )


# ---------------------------------------------------------------------------
# Case 4: Item 3b-C Mode 4 (`separate`) — Smooth Dark Coat vs Dark Smoke & Mirror Symmetry
# ---------------------------------------------------------------------------


class TestWave2SeparateDarkCoatAndSymmetry(unittest.TestCase):
    def test_4a_smooth_dark_coat_no_false_dark_smoke_vs_true_multiplicative_dark_smoke(self):
        h, w = 88, 96
        xx, yy = _coord_grid(h, w)
        v_bg = (-2.0, 0.0)
        v_coat = (6.0, 0.0)
        v_veil = (-4.0, 1.0)

        for full_scale, bd in ((1023.0, 10), (1.0, 10)):
            # --- Part 1: True Beer-Lambert Multiplicative / Absorptive Dark Smoke Control ---
            # Background texture visibly attenuates behind semi-transparent dark smoke
            # (alpha_smoke in [0.55, 0.85], composite Y ~ 100..360 in 10-bit — brighter than dark coat!).
            smoke_core = (xx >= 32.0) & (xx < 64.0) & (yy >= 24.0) & (yy < 64.0)
            v1f_sm = _const_flow(h, w, v_bg[0], v_bg[1])
            v1b_sm = _const_flow(h, w, -v_bg[0], -v_bg[1])
            v2f_sm = _const_flow(h, w, v_veil[0], v_veil[1])
            v2b_sm = _const_flow(h, w, -v_veil[0], -v_veil[1])

            smoke_frames: List[torch.Tensor] = []
            for t in range(4):
                tau = float(t - 1)
                bx = xx - v_bg[0] * tau
                by = yy - v_bg[1] * tau
                bright_bg = _tex_scene(bx, by, lo=480.0 / 1023.0, hi=850.0 / 1023.0)

                qx = xx - v_veil[0] * tau
                qy = yy - v_veil[1] * tau
                env = torch.exp(-(((qx - 48.0) / 26.0) ** 2 + ((qy - 44.0) / 24.0) ** 2))
                billow = 0.5 + 0.5 * (
                    0.6 * torch.sin(2.0 * math.pi * qx / 14.0 + 0.5 * torch.cos(2.0 * math.pi * qy / 12.0))
                    + 0.4 * torch.cos(2.0 * math.pi * (qx - qy) / 10.0)
                )
                alpha_smoke = torch.clamp(env * (0.55 + 0.35 * billow), 0.0, 0.86).unsqueeze(0)
                c_smoke = 28.0 / 1023.0
                comp_smoke = ((1.0 - alpha_smoke) * bright_bg + alpha_smoke * c_smoke) * full_scale
                smoke_frames.append(comp_smoke)

            smoke_10bit = smoke_frames[1][:, smoke_core] * (1023.0 / full_scale)
            self.assertGreater(float(smoke_10bit.min().item()), 80.0)
            self.assertGreater(float(smoke_10bit.mean().item()), 155.0)

            outs_smoke = draw_see_through_all_modes(
                smoke_frames,
                0.5,
                v1f_sm,
                v2f_sm,
                anchor_idx=1,
                v_scene_bwd=v1b_sm,
                v_veil_bwd=v2b_sm,
                intensity_range=full_scale,
                bit_depth=bd,
            )
            sep_smoke = outs_smoke["separate"]
            sheet_smoke = outs_smoke["bending_sheet"]
            self.assertIn("dark_smoke", sep_smoke.fallback_reasons)
            true_smoke_px = int(sep_smoke.fallback_reasons["dark_smoke"][smoke_core].sum().item())
            min_expected_smoke_px = int(0.40 * float(smoke_core.sum().item()))

            # --- Part 2A: Solid Smooth Dark Coat (Y ~ 100..160 in 10-bit) Moving Over Bright Scene ---
            # Opaque smooth dark wool coat (width 28 px) moving at v_coat over bright room at v_bg:
            # 0% background texture attenuates through the coat; it is a solid dark object, NOT dark smoke!
            coat_x0_k, coat_x1_k = 34.0, 62.0
            coat_y0_k, coat_y1_k = 20.0, 68.0
            coat_interior_k = (
                (xx >= coat_x0_k + 4.0)
                & (xx < coat_x1_k - 4.0)
                & (yy >= coat_y0_k + 4.0)
                & (yy < coat_y1_k - 4.0)
            )
            solid_coat_frames: List[torch.Tensor] = []
            for t in range(4):
                tau = float(t - 1)
                bx = xx - v_bg[0] * tau
                by = yy - v_bg[1] * tau
                bright_bg = _tex_scene(bx, by, lo=520.0 / 1023.0, hi=860.0 / 1023.0)

                cx = xx - v_coat[0] * tau
                cy = yy - v_coat[1] * tau
                # Low-contrast dark shaded/textured coat strictly in Y ~ 100..160 (10-bit).
                dark_coat = _tex_mover(cx, cy) * ((154.0 - 102.0) / 1023.0) + (100.0 / 1023.0)
                c_mask = (
                    (xx >= coat_x0_k + v_coat[0] * tau)
                    & (xx < coat_x1_k + v_coat[0] * tau)
                    & (yy >= coat_y0_k + v_coat[1] * tau)
                    & (yy < coat_y1_k + v_coat[1] * tau)
                )
                frame_t = torch.where(c_mask.unsqueeze(0), dark_coat, bright_bg) * full_scale
                solid_coat_frames.append(frame_t)

            solid_coat_10bit = solid_coat_frames[1][:, coat_interior_k] * (1023.0 / full_scale)
            self.assertGreaterEqual(float(solid_coat_10bit.min().item()), 100.0)
            self.assertLessEqual(float(solid_coat_10bit.max().item()), 160.0)

            v_coat_f = _const_flow(h, w, v_coat[0], v_coat[1])
            v_coat_b = _const_flow(h, w, -v_coat[0], -v_coat[1])
            out_solid_coat = draw_see_through(
                solid_coat_frames,
                0.5,
                "separate",
                v1f_sm,
                v_coat_f,
                anchor_idx=1,
                v_scene_bwd=v1b_sm,
                v_veil_bwd=v_coat_b,
                intensity_range=full_scale,
                bit_depth=bd,
            )
            false_solid_coat_px = int(
                out_solid_coat.fallback_reasons.get(
                    "dark_smoke", torch.zeros((h, w), dtype=torch.bool)
                )[coat_interior_k].sum().item()
            )

            # --- Part 2B: Smooth Dark Coat Moving Over Bright Scene Blended Through Clean Neutral Veil ---
            # 26-px wide dark coat (Y ~ 100..150) over bright background (Y ~ 550..850) moving at v_coat,
            # blended additively through a clean 25% neutral veil moving at v_veil (10 px/frame relative shift
            # so veil trajectories cross from bright background onto the dark coat across the 4 frames!).
            veiled_coat_frames: List[torch.Tensor] = []
            for t in range(4):
                tau = float(t - 1)
                cx = xx - v_coat[0] * tau
                cy = yy - v_coat[1] * tau
                bright_room = _tex_scene(cx, cy, lo=550.0 / 1023.0, hi=860.0 / 1023.0)
                dark_coat = _tex_mover(cx, cy) * ((148.0 - 100.0) / 1023.0) + (100.0 / 1023.0)
                dx_edge = torch.minimum(cx - coat_x0_k, coat_x1_k - cx)
                dy_edge = torch.minimum(cy - coat_y0_k, coat_y1_k - cy)
                c_alpha = torch.clamp(torch.minimum(dx_edge, dy_edge) / 2.0, 0.0, 1.0).unsqueeze(0)
                l_scene_coat = (1.0 - c_alpha) * bright_room + c_alpha * dark_coat

                vx = xx - v_veil[0] * tau
                vy = yy - v_veil[1] * tau
                l_clean_veil = _tex_veil(vx, vy, lo=160.0 / 1023.0, hi=220.0 / 1023.0)
                veiled_coat_frames.append((0.75 * l_scene_coat + 0.25 * l_clean_veil) * full_scale)

            out_veiled_coat = draw_see_through(
                veiled_coat_frames,
                0.5,
                "separate",
                v_coat_f,
                v2f_sm,
                anchor_idx=1,
                v_scene_bwd=v_coat_b,
                v_veil_bwd=v2b_sm,
                intensity_range=full_scale,
                bit_depth=bd,
            )
            false_veiled_coat_px = int(
                out_veiled_coat.fallback_reasons.get(
                    "dark_smoke", torch.zeros((h, w), dtype=torch.bool)
                )[coat_interior_k].sum().item()
            )

            self.assertEqual(
                false_solid_coat_px,
                0,
                f"scale={full_scale}: solid smooth dark coat (Y~100..160) moving over bright scene "
                f"falsely triggered dark_smoke on {false_solid_coat_px} coat-interior pixels!",
            )
            self.assertEqual(
                false_veiled_coat_px,
                0,
                f"scale={full_scale}: smooth dark coat behind clean 25% neutral veil "
                f"falsely triggered dark_smoke on {false_veiled_coat_px} coat-interior pixels!",
            )
            self.assertGreater(
                true_smoke_px,
                min_expected_smoke_px,
                f"scale={full_scale}: true multiplicative dark smoke (Y~100..360) under-detected! "
                f"Got {true_smoke_px}/{int(smoke_core.sum().item())} smoke_core pixels (need > {min_expected_smoke_px})",
            )
            fb = sep_smoke.separate_fallback_mask
            self.assertTrue(fb.any())
            self.assertTrue(
                torch.allclose(sep_smoke.rendered[:, fb], sheet_smoke.rendered[:, fb], atol=1e-3 * full_scale),
                f"scale={full_scale}: dark_smoke fallback pixels must hand off cleanly to Mode 3 bending_sheet",
            )

    def test_4b_mode4_separate_s_sweep_smoothness_near_1_and_mirror_symmetry(self):
        h, w = 80, 80
        xx, yy = _coord_grid(h, w)
        # Non-integer constant velocities: ||v|| = 3.86 px < 4.25 px half-wavelength (true monotonic)
        # while fractional pixel shifts expose any anchor-only warp asymmetry across s in [0, 1].
        v_scene = (3.6, -1.4)
        v_veil = (-3.6, 1.4)

        def _gt_at(tau: float) -> torch.Tensor:
            l1 = _tex_scene(xx - v_scene[0] * tau, yy - v_scene[1] * tau)
            l2 = _tex_veil(xx - v_veil[0] * tau, yy - v_veil[1] * tau)
            return 0.50 * l1 + 0.50 * l2

        frames_fwd = [_gt_at(float(t - 1)) for t in range(4)]
        v1f = _const_flow(h, w, v_scene[0], v_scene[1])
        v1b = _const_flow(h, w, -v_scene[0], -v_scene[1])
        v2f = _const_flow(h, w, v_veil[0], v_veil[1])
        v2b = _const_flow(h, w, -v_veil[0], -v_veil[1])

        interior = _interior_mask(h, w, 16)
        s_sweep = (0.05, 0.25, 0.50, 0.75, 0.95, 0.99, 1.0)
        all_s = (0.0,) + s_sweep

        rendered_fwd = {}
        for s in all_s:
            out_s = draw_see_through(
                frames_fwd,
                s,
                "separate",
                v1f,
                v2f,
                anchor_idx=1,
                v_scene_bwd=v1b,
                v_veil_bwd=v2b,
            )
            self.assertIsInstance(out_s, SeeThroughDrawOutput)
            self.assertFalse(out_s.uses_ab_film_blend)
            self.assertTrue(torch.isfinite(out_s.rendered).all(), f"Non-finite output at s={s}")
            rendered_fwd[s] = out_s.rendered

        # 1. Mandatory same-input negative control FIRST: naive A+B film blend fails badly at s = 0.50.
        naive_ab_05 = 0.50 * frames_fwd[1] + 0.50 * frames_fwd[2]
        err_ab_05 = _rmse(naive_ab_05, _gt_at(0.50), interior)
        err_sep_05 = _rmse(rendered_fwd[0.50], _gt_at(0.50), interior)
        self.assertGreater(err_ab_05, 0.02)
        self.assertGreater(err_ab_05, 1.5 * err_sep_05)

        # 2. (a) Smooth monotonic transition toward analytic frame k+1 (frames_fwd[2]),
        #    zero blowup/jump between s=0.95, 0.99, 1.0, and accurate match at s=1.0.
        target_k1 = frames_fwd[2]
        dists_to_k1 = [(_rmse(rendered_fwd[s], target_k1, interior), s) for s in s_sweep]
        for (d_prev, s_prev), (d_next, s_next) in zip(dists_to_k1[:-1], dists_to_k1[1:]):
            self.assertLess(
                d_next,
                d_prev,
                f"Non-monotonic transition toward frame k+1: RMSE(s={s_next})={d_next:.5f} >= RMSE(s={s_prev})={d_prev:.5f}",
            )

        err_at_1 = _rmse(rendered_fwd[1.0], target_k1, interior)
        self.assertLess(
            err_at_1,
            0.006,
            f"At s=1.0, Mode 4 separate must accurately match analytic frame k+1 (got RMSE={err_at_1:.5f})",
        )

        step_95_99 = _rmse(rendered_fwd[0.95], rendered_fwd[0.99], interior)
        step_99_100 = _rmse(rendered_fwd[0.99], rendered_fwd[1.0], interior)
        gt_95_99 = _rmse(_gt_at(0.95), _gt_at(0.99), interior)
        gt_99_100 = _rmse(_gt_at(0.99), _gt_at(1.0), interior)
        self.assertLess(
            step_95_99,
            2.0 * gt_95_99 + 0.003,
            f"Abrupt jump/blowup between s=0.95 and s=0.99: step={step_95_99:.5f} vs gt={gt_95_99:.5f}",
        )
        self.assertLess(
            step_99_100,
            2.0 * gt_99_100 + 0.003,
            f"Abrupt jump/discontinuity between s=0.99 and s=1.0: step={step_99_100:.5f} vs gt={gt_99_100:.5f}",
        )
        max_jump_99_100 = float((rendered_fwd[0.99] - rendered_fwd[1.0]).abs()[:, interior].max().item())
        self.assertLess(
            max_jump_99_100,
            0.025,
            f"Pixel-wise jump between s=0.99 and s=1.0 too large: max_abs={max_jump_99_100:.5f}",
        )

        # 3. (b) Time-reversal mirror symmetry across all s in [0..1] under reversed stencil & negated velocities.
        frames_rev = list(reversed(frames_fwd))
        v1f_rev, v1b_rev = -v1f, -v1b
        v2f_rev, v2b_rev = -v2f, -v2b

        asym_violations = []
        for s in all_s:
            out_rev = draw_see_through(
                frames_rev,
                1.0 - s,
                "separate",
                v1f_rev,
                v2f_rev,
                anchor_idx=1,
                v_scene_bwd=v1b_rev,
                v_veil_bwd=v2b_rev,
            )
            sym_rmse = _rmse(rendered_fwd[s], out_rev.rendered, interior)
            sym_max = float((rendered_fwd[s] - out_rev.rendered).abs()[:, interior].max().item())
            if sym_rmse >= 0.003 or sym_max >= 0.015:
                asym_violations.append(
                    f"s={s:.2f} vs {1.0 - s:.2f}: RMSE={sym_rmse:.5f} (<0.003), max={sym_max:.5f} (<0.015)"
                )

        self.assertEqual(
            asym_violations,
            [],
            "Mode 4 separate broke time-reversal mirror symmetry: " + "; ".join(asym_violations),
        )


# ---------------------------------------------------------------------------
# Case 5 (M-25): Public-API Flow-Resolution Unit Scaling (Zero Private Imports)
# ---------------------------------------------------------------------------


class TestWave2ResizeFlowUnitScaling(unittest.TestCase):
    def test_5_public_api_flow_unit_scaling_isotropic_anisotropic_and_warp(self):
        """Drive isotropic (2x, 0.5x) and anisotropic ((2x H, 3x W), (0.5x H, 0.25x W))
        flow-resolution scaling strictly through public APIs (`detect_see_through`,
        `draw_see_through`, `detect_front_fixed`) with same-input unscaled negative controls.
        """
        h, w = 96, 120
        xx, yy = _coord_grid(h, w)
        v1_true = (6.0, -4.0)
        v2_true = (-6.0, 2.0)

        single_frames = [_tex_scene(xx - v1_true[0] * t, yy - v1_true[1] * t) for t in (-1.0, 0.0, 1.0, 2.0)]
        veil_frames = [
            0.50 * _tex_scene(xx - v1_true[0] * t, yy - v1_true[1] * t)
            + 0.50 * _tex_veil(xx - v2_true[0] * t, yy - v2_true[1] * t)
            for t in (-1.0, 0.0, 1.0, 2.0)
        ]
        interior = _interior_mask(h, w, 16)

        # 1. Mandatory same-input unscaled negative control FIRST:
        #    Resizing coarse anisotropic flow (2, 48, 40) via naive F.interpolate WITHOUT scaling
        #    its displacement components leaves (2.0, -2.0) instead of (6.0, -4.0) and breaks BOTH
        #    detect_see_through Layer-1 nulling AND draw_see_through motion warp alignment!
        hf_aniso, wf_aniso = 48, 40  # target (96, 120) -> sy=2.0, sx=3.0
        v1_aniso_lo = _const_flow(hf_aniso, wf_aniso, v1_true[0] / 3.0, v1_true[1] / 2.0)
        v1_aniso_bwd_lo = -v1_aniso_lo
        v2_aniso_lo = _const_flow(hf_aniso, wf_aniso, v2_true[0] / 3.0, v2_true[1] / 2.0)
        v2_aniso_bwd_lo = -v2_aniso_lo

        v1_naive_unscaled = F.interpolate(
            v1_aniso_lo.unsqueeze(0), size=(h, w), mode="bilinear", align_corners=False
        )[0]
        v2_naive_unscaled = F.interpolate(
            v2_aniso_lo.unsqueeze(0), size=(h, w), mode="bilinear", align_corners=False
        )[0]

        det_naive = detect_see_through(
            single_frames[0], single_frames[1], single_frames[2], v1_naive_unscaled, v1_bwd=-v1_naive_unscaled
        )
        d0_rms_naive = float(torch.sqrt((det_naive.D0[:, interior] ** 2).mean()).item())
        self.assertGreater(
            d0_rms_naive,
            0.06,
            f"Negative control failed: naive unscaled flow must leave huge D0 nulling residual (got {d0_rms_naive:.4f})",
        )

        gt_single_05 = _tex_scene(xx - 0.5 * v1_true[0], yy - 0.5 * v1_true[1])
        draw_naive = draw_see_through(
            single_frames, 0.5, "scene", v1_naive_unscaled, v2_naive_unscaled, anchor_idx=1
        )
        err_draw_naive = _rmse(draw_naive.rendered, gt_single_05, interior)
        self.assertGreater(
            err_draw_naive,
            0.04,
            f"Negative control failed: naive unscaled flow must break draw_see_through warp (got RMSE={err_draw_naive:.4f})",
        )

        # 2. Public detect_see_through across identity (1x), isotropic (2x up, 0.5x down),
        #    and anisotropic (2x H x 3x W up) flow resolutions:
        failures = []
        ref_v1_id = _const_flow(h, w, v1_true[0], v1_true[1])
        det_id = detect_see_through(single_frames[0], single_frames[1], single_frames[2], ref_v1_id, v1_bwd=-ref_v1_id)
        self.assertTrue(torch.allclose(det_id.v1_fwd, ref_v1_id, atol=1e-5))

        for label, hf, wf in (
            ("iso_2x_up", 48, 60),
            ("iso_0.5x_down", 192, 240),
            ("aniso_2xH_3xW_up", 48, 40),
        ):
            sx = float(w) / float(wf)
            sy = float(h) / float(hf)
            vf_in = _const_flow(hf, wf, v1_true[0] / sx, v1_true[1] / sy)
            det_r = detect_see_through(single_frames[0], single_frames[1], single_frames[2], vf_in, v1_bwd=-vf_in)
            if tuple(det_r.v1_fwd.shape) != (2, h, w):
                failures.append(f"{label}: v1_fwd shape {tuple(det_r.v1_fwd.shape)} != {(2, h, w)}")
            if not torch.allclose(det_r.v1_fwd[0], torch.full((h, w), v1_true[0], device=DEVICE), atol=1e-4):
                failures.append(f"{label} dx: expected {v1_true[0]}, got {float(det_r.v1_fwd[0].mean().item()):.4f}")
            if not torch.allclose(det_r.v1_fwd[1], torch.full((h, w), v1_true[1], device=DEVICE), atol=1e-4):
                failures.append(f"{label} dy: expected {v1_true[1]}, got {float(det_r.v1_fwd[1].mean().item()):.4f}")
            d0_rms = float(torch.sqrt((det_r.D0[:, interior] ** 2).mean()).item())
            if d0_rms >= 0.015:
                failures.append(f"{label}: D0 nulling RMS={d0_rms:.4f} >= 0.015 (naive={d0_rms_naive:.4f})")

        # Anisotropic downsample (0.5x H, 0.25x W): frames (64, 64), flow (2, 128, 256)
        h_dn, w_dn = 64, 64
        xx_dn, yy_dn = _coord_grid(h_dn, w_dn)
        v_dn_true = (4.0, -3.0)
        dn_frames = [_tex_scene(xx_dn - v_dn_true[0] * t, yy_dn - v_dn_true[1] * t) for t in (-1.0, 0.0, 1.0)]
        vf_aniso_hi = _const_flow(128, 256, v_dn_true[0] * 4.0, v_dn_true[1] * 2.0)  # dx*0.25=4.0, dy*0.5=-3.0
        det_dn = detect_see_through(dn_frames[0], dn_frames[1], dn_frames[2], vf_aniso_hi, v1_bwd=-vf_aniso_hi)
        if not torch.allclose(det_dn.v1_fwd[0], torch.full((h_dn, w_dn), v_dn_true[0], device=DEVICE), atol=1e-4):
            failures.append(f"aniso_0.5xH_0.25xW dx: expected 4.0, got {float(det_dn.v1_fwd[0].mean().item()):.4f}")
        if not torch.allclose(det_dn.v1_fwd[1], torch.full((h_dn, w_dn), v_dn_true[1], device=DEVICE), atol=1e-4):
            failures.append(f"aniso_0.5xH_0.25xW dy: expected -3.0, got {float(det_dn.v1_fwd[1].mean().item()):.4f}")
        d0_dn_rms = float(torch.sqrt((det_dn.D0[:, _interior_mask(h_dn, w_dn, 12)] ** 2).mean()).item())
        if d0_dn_rms >= 0.015:
            failures.append(f"aniso_0.5xH_0.25xW D0 RMS={d0_dn_rms:.4f} >= 0.015")

        # 3. Public detect_see_through on 2-layer veil with anisotropic coarse flow (2, 48, 40):
        det_veil_aniso = detect_see_through(
            veil_frames[0], veil_frames[1], veil_frames[2], v1_aniso_lo, v1_bwd=v1_aniso_bwd_lo
        )
        veil_deg_mean = float(det_veil_aniso.degree[interior].mean().item())
        if veil_deg_mean <= 0.45:
            failures.append(f"aniso_veil detect degree={veil_deg_mean:.4f} <= 0.45")

        # 4. Public draw_see_through ("scene" & "separate") with anisotropic coarse flow (2, 48, 40):
        draw_scene_aniso = draw_see_through(
            single_frames,
            0.5,
            "scene",
            v1_aniso_lo,
            v2_aniso_lo,
            anchor_idx=1,
            v_scene_bwd=v1_aniso_bwd_lo,
            v_veil_bwd=v2_aniso_bwd_lo,
        )
        err_scene_aniso = _rmse(draw_scene_aniso.rendered, gt_single_05, interior)
        if err_scene_aniso >= 0.015:
            failures.append(f"draw_scene aniso RMSE={err_scene_aniso:.4f} >= 0.015 (naive={err_draw_naive:.4f})")

        gt_veil_05 = (
            0.50 * _tex_scene(xx - 0.5 * v1_true[0], yy - 0.5 * v1_true[1])
            + 0.50 * _tex_veil(xx - 0.5 * v2_true[0], yy - 0.5 * v2_true[1])
        )
        draw_sep_aniso = draw_see_through(
            veil_frames,
            0.5,
            "separate",
            v1_aniso_lo,
            v2_aniso_lo,
            anchor_idx=1,
            v_scene_bwd=v1_aniso_bwd_lo,
            v_veil_bwd=v2_aniso_bwd_lo,
        )
        draw_sep_full = draw_see_through(
            veil_frames,
            0.5,
            "separate",
            _const_flow(h, w, v1_true[0], v1_true[1]),
            _const_flow(h, w, v2_true[0], v2_true[1]),
            anchor_idx=1,
        )
        err_sep_aniso = _rmse(draw_sep_aniso.rendered, gt_veil_05, interior)
        err_sep_vs_full = _rmse(draw_sep_aniso.rendered, draw_sep_full.rendered, interior)
        if err_sep_vs_full >= 1e-3 or err_sep_aniso >= 0.025:
            failures.append(
                f"draw_separate aniso RMSE={err_sep_aniso:.4f}, vs_full={err_sep_vs_full:.5f}"
            )

        # 5. Public detect_front_fixed with coarse anisotropic panning flows (2, 32, 32) on (64, 96) frames:
        #    Use a 16-px (4-cell) bar so 3x horizontal downsampling + bilinear upsampling of piecewise
        #    mover flow preserves the bar core cleanly, plus verify 2x/3x panning v_cam scaling.
        ff_h, ff_w = 64, 96
        strips = [(40.0, 56.0)]
        mover_pos = [(16.0, 8.0), (24.0, 8.0), (32.0, 8.0), (40.0, 8.0)]
        ff_frames, ff_vf, ff_vb, ff_vcf, ff_vcb, ff_vcn, ff_strip, _ = _build_fence_vs_wall_sequence(
            h=ff_h,
            w=ff_w,
            fence_in_front=True,
            strips_x=strips,
            mover_positions=mover_pos,
            mover_w=48.0,
            mover_h=48.0,
            v_cam=(-3.0, 2.0),
        )

        def _downsample_flow_aniso(v_full: torch.Tensor, h_lo: int, w_lo: int) -> torch.Tensor:
            v_lo = F.interpolate(v_full.unsqueeze(0), size=(h_lo, w_lo), mode="nearest")[0]
            sx = float(w_lo) / float(v_full.shape[-1])
            sy = float(h_lo) / float(v_full.shape[-2])
            return torch.stack([v_lo[0] * sx, v_lo[1] * sy], dim=0)

        # Target (64, 96) <- coarse (32, 32) has sy=2.0, sx=3.0!
        ff_out_aniso = detect_front_fixed(
            ff_frames,
            _downsample_flow_aniso(ff_vf, 32, 32),
            _downsample_flow_aniso(ff_vb, 32, 32),
            _downsample_flow_aniso(ff_vcf, 32, 32),
            _downsample_flow_aniso(ff_vcb, 32, 32),
            anchor_idx=1,
            v_cam_next_fwd=_downsample_flow_aniso(ff_vcn, 32, 32),
            cell_size=4,
        )
        _, yy_ff = _coord_grid(ff_h, ff_w)
        gt_ff = _resize_mask_nearest(ff_strip & (yy_ff >= 12) & (yy_ff < 52), ff_out_aniso.front_fixed_mask.shape)
        ff_recall = float((ff_out_aniso.front_fixed_mask & gt_ff).sum().item()) / max(float(gt_ff.sum().item()), 1.0)
        if ff_recall <= 0.70:
            failures.append(f"detect_front_fixed aniso (32,32)->(64,96) recall={ff_recall:.3f} <= 0.70")

        # Same-input unscaled negative control for detect_front_fixed: omitting (sx, sy) scaling breaks camera persistence!
        ff_vcf_unscaled = F.interpolate(
            _downsample_flow_aniso(ff_vcf, 32, 32).unsqueeze(0), size=(ff_h, ff_w), mode="nearest"
        )[0]
        ff_vcb_unscaled = F.interpolate(
            _downsample_flow_aniso(ff_vcb, 32, 32).unsqueeze(0), size=(ff_h, ff_w), mode="nearest"
        )[0]
        ff_out_unscaled = detect_front_fixed(
            ff_frames,
            ff_vf,
            ff_vb,
            ff_vcf_unscaled,
            ff_vcb_unscaled,
            anchor_idx=1,
            v_cam_next_fwd=ff_vcf_unscaled,
            cell_size=4,
        )
        ff_unscaled_recall = float((ff_out_unscaled.front_fixed_mask & gt_ff).sum().item()) / max(
            float(gt_ff.sum().item()), 1.0
        )
        self.assertLess(
            ff_unscaled_recall,
            0.25,
            f"Negative control failed: unscaled coarse v_cam must break front_fixed recall (got {ff_unscaled_recall:.3f})",
        )

        self.assertEqual(
            failures,
            [],
            "Public APIs failed proportional (W/w_f, H/h_f) flow-resolution scaling: "
            + "; ".join(failures),
        )


# ---------------------------------------------------------------------------
# Case 6 (H-05): Bounded Tiled Working-Set Memory in `detect_see_through`
# ---------------------------------------------------------------------------


class _MaterializedTensorTracker(TorchFunctionMode):
    """Deterministic PyTorch TorchFunctionMode recording materialized (newly-allocated)
    tensor element counts and bytes while ignoring zero-copy views (`unfold`, `expand`, etc.).
    """

    def __init__(self) -> None:
        super().__init__()
        self.max_alloc_numel: int = 0
        self.max_alloc_nbytes: int = 0
        self.max_alloc_info: Optional[Tuple[str, Tuple[int, ...], str]] = None
        self.max_grid_sample_numel: int = 0
        self.max_grid_sample_info: Optional[Tuple[Tuple[int, ...], str]] = None

    @staticmethod
    def _collect_storage_ptrs(obj: Any, out: set) -> None:
        if torch.is_tensor(obj):
            try:
                out.add(obj.untyped_storage().data_ptr())
            except Exception:
                pass
        elif isinstance(obj, (tuple, list)):
            for item in obj:
                _MaterializedTensorTracker._collect_storage_ptrs(item, out)
        elif isinstance(obj, dict):
            for item in obj.values():
                _MaterializedTensorTracker._collect_storage_ptrs(item, out)

    def _record_output(self, func: Any, obj: Any, in_ptrs: set) -> None:
        if torch.is_tensor(obj):
            try:
                ptr = obj.untyped_storage().data_ptr()
            except Exception:
                ptr = None
            if ptr not in in_ptrs:
                n = int(obj.numel())
                nb = n * int(obj.element_size())
                fname = getattr(func, "__name__", str(func))
                if n > self.max_alloc_numel:
                    self.max_alloc_numel = n
                    self.max_alloc_info = (fname, tuple(obj.shape), str(obj.dtype))
                if nb > self.max_alloc_nbytes:
                    self.max_alloc_nbytes = nb
                if func is F.grid_sample or fname == "grid_sample":
                    if n > self.max_grid_sample_numel:
                        self.max_grid_sample_numel = n
                        self.max_grid_sample_info = (tuple(obj.shape), str(obj.dtype))
        elif isinstance(obj, (tuple, list)):
            for item in obj:
                self._record_output(func, item, in_ptrs)

    def __torch_function__(self, func: Any, types: Any, args: Any = (), kwargs: Any = None) -> Any:
        kwargs = kwargs or {}
        in_ptrs: set = set()
        self._collect_storage_ptrs(args, in_ptrs)
        self._collect_storage_ptrs(kwargs, in_ptrs)
        res = func(*args, **kwargs)
        self._record_output(func, res, in_ptrs)
        return res


class TestFourFunnelH05TileWorkingSetMemory(unittest.TestCase):
    def test_h05_detect_see_through_chunks_over_512_tiles_with_accuracy_and_opaque_control(self):
        """H-05: On a 384 x 512 frame (23 x 31 = 713 overlapping 32x32 tiles > 600 > 512),
        public `detect_see_through(v1_fwd=None)` must chunk tile batches so NO materialized
        working-set tensor holds > 512 32x32 tiles at once, while preserving accurate 2-layer
        veil detection and rejecting an identical-size single-layer opaque control.
        """
        h, w = 384, 512
        tile_px = 32 * 32
        ny = (h - 32) // 16 + 1  # 23
        nx = (w - 32) // 16 + 1  # 31
        n_tiles = ny * nx  # 713 > 600 > 512
        self.assertGreater(n_tiles, 600)

        max_chunk_tiles = 512
        # Hard working-set ceilings for <= 512 32x32 tiles (3-ch grid_sample & 4-ch fold cols)
        cap_grid_sample_numel = 3 * max_chunk_tiles * tile_px       # 1,572,864
        cap_any_alloc_numel = 4 * max_chunk_tiles * tile_px         # 2,097,152
        cap_any_alloc_nbytes = cap_any_alloc_numel * 4              # 8,388,608 bytes (8 MiB)

        # 1. In-test negative control on the memory tracker itself (proves tracker is non-vacuous!):
        #    An unchunked batch of all 713 32x32 tiles MUST exceed BOTH caps!
        neg_tracker = _MaterializedTensorTracker()
        with neg_tracker:
            _unchunked = torch.ones((3, n_tiles, 32, 32), device=DEVICE, dtype=torch.float32) * 2.0
            del _unchunked
        self.assertGreater(
            neg_tracker.max_alloc_numel,
            cap_any_alloc_numel,
            "Negative control failed: TorchFunctionMode tracker failed to observe unchunked >512-tile allocation",
        )

        # 2. Construct deterministic 384 x 512 two-layer veil (v1_fwd=None exercises full tiled FFT + score + fold)
        xx, yy = _coord_grid(h, w)
        v1 = (4.0, 0.0)
        v2 = (-4.0, 0.0)
        veil_frames = [
            0.50 * _tex_scene(xx - v1[0] * t, yy - v1[1] * t)
            + 0.50 * _tex_veil(xx - v2[0] * t, yy - v2[1] * t)
            for t in (-1.0, 0.0, 1.0)
        ]

        tracker_veil = _MaterializedTensorTracker()
        with tracker_veil:
            out_veil = detect_see_through(veil_frames[0], veil_frames[1], veil_frames[2], v1_fwd=None)

        self.assertIsInstance(out_veil, SeeThroughDetectOutput)
        self.assertTrue(torch.isfinite(out_veil.degree).all())
        interior = _interior_mask(h, w, 24)
        deg_mean = float(out_veil.degree[interior].mean().item())
        self.assertGreater(
            deg_mean,
            0.50,
            f"H-05 veil accuracy regressed on {h}x{w}: interior degree mean={deg_mean:.4f} <= 0.50",
        )
        # Recovered {v1_fwd, v2_fwd} must match ground truth {v1, v2} in either order
        v1_t = _const_flow(h, w, v1[0], v1[1])
        v2_t = _const_flow(h, w, v2[0], v2[1])
        err_direct = max(
            float((out_veil.v1_fwd[:, interior] - v1_t[:, interior]).norm(dim=0).median().item()),
            float((out_veil.v2_fwd[:, interior] - v2_t[:, interior]).norm(dim=0).median().item()),
        )
        err_swapped = max(
            float((out_veil.v1_fwd[:, interior] - v2_t[:, interior]).norm(dim=0).median().item()),
            float((out_veil.v2_fwd[:, interior] - v1_t[:, interior]).norm(dim=0).median().item()),
        )
        self.assertLess(
            min(err_direct, err_swapped),
            0.75,
            f"H-05 recovered motion pair inaccurate on {h}x{w}: min_err={min(err_direct, err_swapped):.3f} px",
        )

        # 3. Same-size opaque single-layer negative control (384 x 512, 713 tiles):
        opaque_frames = [_tex_scene(xx - v1[0] * t, yy - v1[1] * t) for t in (-1.0, 0.0, 1.0)]
        tracker_opaque = _MaterializedTensorTracker()
        with tracker_opaque:
            out_opaque = detect_see_through(opaque_frames[0], opaque_frames[1], opaque_frames[2], v1_fwd=v1_t)
        self.assertTrue(torch.isfinite(out_opaque.degree).all())
        self.assertLess(
            float(out_opaque.degree.max().item()),
            0.10,
            f"H-05 opaque single-layer negative control false-triggered: max_degree={float(out_opaque.degree.max().item()):.4f}",
        )
        self.assertLess(
            float(out_opaque.degree.mean().item()),
            0.02,
            f"H-05 opaque single-layer negative control mean degree too high: {float(out_opaque.degree.mean().item()):.4f}",
        )

        # 4. Assert bounded peak tile-batch working set across BOTH runs (no >512-tile batch materialized!):
        mem_violations = []
        for label, tr in (("two_layer_veil_v1_None", tracker_veil), ("opaque_single_layer", tracker_opaque)):
            if tr.max_alloc_numel > cap_any_alloc_numel:
                mem_violations.append(
                    f"{label}: max materialized tensor {tr.max_alloc_numel} elems {tr.max_alloc_info} "
                    f"> chunk-512 cap {cap_any_alloc_numel} (unbounded all-{n_tiles}-tile batch!)"
                )
            if tr.max_alloc_nbytes > cap_any_alloc_nbytes:
                mem_violations.append(
                    f"{label}: max materialized tensor {tr.max_alloc_nbytes} bytes {tr.max_alloc_info} "
                    f"> chunk-512 cap {cap_any_alloc_nbytes} bytes"
                )
            if tr.max_grid_sample_numel > cap_grid_sample_numel:
                mem_violations.append(
                    f"{label}: max grid_sample output {tr.max_grid_sample_numel} elems {tr.max_grid_sample_info} "
                    f"> chunk-512 cap {cap_grid_sample_numel}"
                )

        self.assertEqual(
            mem_violations,
            [],
            "H-05 unbounded peak tile-batch working-set memory violated:\n  " + "\n  ".join(mem_violations),
        )


# ---------------------------------------------------------------------------
# Case 7 (H-03): Lookback Steep Non-Invertible Shear & Localized NaN/Inf Flow
# ---------------------------------------------------------------------------


def _find_diag_counter(
    diag: Dict[str, Any],
    *,
    required_any_group1: Sequence[str],
    required_any_group2: Sequence[str] = (),
) -> Optional[Tuple[str, float]]:
    """Locate an explicit numeric diagnostic counter matching canonical H-03 contract names."""
    for key, val in diag.items():
        if isinstance(val, bool) or not isinstance(val, (int, float)):
            continue
        lk = key.lower()
        if any(tok in lk for tok in required_any_group1):
            if not required_any_group2 or any(tok in lk for tok in required_any_group2):
                return key, float(val)
    return None


class TestFourFunnelH03LookbackShearAndNonfinite(unittest.TestCase):
    def test_h03a_steep_noninvertible_shear_surfaces_divergence_diagnostic_and_stays_finite(self):
        """H-03(a): Under steep non-invertible shear/compression (du/dx = -3.0 < -2.0 at s=0.5),
        fixed-point lookback diverges/stalls with residual > 1.0 px. Public `draw_see_through_all_modes`
        must emit 100% finite outputs AND surface an explicit lookback divergence/non-convergence
        diagnostic counter (> 0 on steep shear, == 0 on clean constant-velocity control).
        """
        h, w = 64, 96
        xx, yy = _coord_grid(h, w)
        cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
        v_clean_1 = _const_flow(h, w, 3.0, 0.0)
        v_clean_2 = _const_flow(h, w, -3.0, 0.0)
        frames = [
            0.50 * _tex_scene(xx - 3.0 * t, yy) + 0.50 * _tex_veil(xx + 3.0 * t, yy)
            for t in (-1.0, 0.0, 1.0, 2.0)
        ]

        # Steep non-invertible compression + shear: du_x/dx = -3.0 < -2.0 on both layers while
        # keeping |v_scene - v_veil| = 6.0 >= min_sep everywhere!
        v_steep_1 = torch.stack([-3.0 * (xx - cx) + 1.0 * (yy - cy), torch.full_like(yy, 3.0)], dim=0)
        v_steep_2 = torch.stack([-3.0 * (xx - cx) + 1.0 * (yy - cy), torch.full_like(yy, -3.0)], dim=0)

        # 1. Mandatory in-test negative control: prove unguarded 5-step fixed-point iteration
        #    genuinely diverges/stalls with residual > 1.0 px strictly inside the frame on v_steep_1
        #    while converging to < 1e-4 px on v_clean_1!
        def _unguarded_lookback_resid(v: torch.Tensor, t: float) -> Tuple[torch.Tensor, torch.Tensor]:
            Y_c, X_c = torch.meshgrid(
                torch.arange(h, device=DEVICE, dtype=torch.float32) + 0.5,
                torch.arange(w, device=DEVICE, dtype=torch.float32) + 0.5,
                indexing="ij",
            )
            x, y = X_c.clone(), Y_c.clone()

            def _samp(m: torch.Tensor, sx: torch.Tensor, sy: torch.Tensor) -> torch.Tensor:
                grid = torch.stack([sx * (2.0 / float(w)) - 1.0, sy * (2.0 / float(h)) - 1.0], dim=-1).unsqueeze(0)
                return F.grid_sample(m.unsqueeze(0), grid, mode="bilinear", padding_mode="border", align_corners=False)[0]

            for _ in range(5):
                vel = _samp(v, x, y)
                x = 0.3 * x + 0.7 * (X_c - t * vel[0])
                y = 0.3 * y + 0.7 * (Y_c - t * vel[1])
            vel = _samp(v, x, y)
            xo, yo = X_c - t * vel[0], Y_c - t * vel[1]
            vel_o = _samp(v, xo, yo)
            resid = torch.hypot((xo + t * vel_o[0]) - X_c, (yo + t * vel_o[1]) - Y_c)
            inb = (xo > 1.0) & (xo < float(w) - 1.0) & (yo > 1.0) & (yo < float(h) - 1.0)
            return resid, inb

        resid_clean, _ = _unguarded_lookback_resid(v_clean_1, 0.5)
        self.assertLess(float(resid_clean.max().item()), 1e-4)
        resid_steep, inb_steep = _unguarded_lookback_resid(v_steep_1, 0.5)
        n_diverged_inb = int((resid_steep[inb_steep] > 1.0).sum().item())
        self.assertGreater(
            n_diverged_inb,
            100,
            f"Negative control failed: steep shear must cause >100 in-bounds fixed-point pixels with resid > 1.0 "
            f"(got {n_diverged_inb})",
        )

        # 2. Run public draw_see_through_all_modes on clean control & steep shear flow
        outs_clean = draw_see_through_all_modes(frames, 0.5, v_clean_1, v_clean_2, anchor_idx=1)
        outs_steep = draw_see_through_all_modes(frames, 0.5, v_steep_1, v_steep_2, anchor_idx=1)

        diag_violations = []
        for mode_name in ("scene", "veil", "bending_sheet", "separate"):
            out_c = outs_clean[mode_name]
            out_s = outs_steep[mode_name]
            self.assertTrue(torch.isfinite(out_c.rendered).all(), f"{mode_name} clean non-finite")
            self.assertTrue(torch.isfinite(out_s.rendered).all(), f"{mode_name} steep shear non-finite")
            self.assertGreaterEqual(float(out_s.rendered.min().item()), -1e-4)
            self.assertLessEqual(float(out_s.rendered.max().item()), 1.0 + 1e-4)

            c_match = _find_diag_counter(
                out_c.diagnostics,
                required_any_group1=("lookback",),
                required_any_group2=("diverg", "nonconv", "unconv", "stall", "fail", "invalid", "fallback", "bad"),
            )
            s_match = _find_diag_counter(
                out_s.diagnostics,
                required_any_group1=("lookback",),
                required_any_group2=("diverg", "nonconv", "unconv", "stall", "fail", "invalid", "fallback", "bad"),
            )
            if c_match is None or s_match is None:
                diag_violations.append(
                    f"mode={mode_name}: missing explicit lookback divergence diagnostic counter in diagnostics "
                    f"(e.g. 'lookback_diverged_px'); got keys={sorted(out_s.diagnostics.keys())}"
                )
                continue
            if c_match[1] != 0.0:
                diag_violations.append(
                    f"mode={mode_name}: clean constant-velocity control reported {c_match[0]}={c_match[1]} != 0"
                )
            if mode_name in ("scene", "veil", "separate") and s_match[1] <= 0.0:
                diag_violations.append(
                    f"mode={mode_name}: steep non-invertible shear (du/dx=-3.0, >100 inb resid>1.0) "
                    f"reported {s_match[0]}={s_match[1]} <= 0 (silently masked!)"
                )

        self.assertEqual(
            diag_violations,
            [],
            "H-03(a) steep shear lookback convergence/divergence guard violated:\n  "
            + "\n  ".join(diag_violations),
        )

    def test_h03b_localized_nan_inf_flow_zero_leakage_and_explicit_diagnostic(self):
        """H-03(b): Localized NaN/+Inf/-Inf flow injection through public `draw_see_through_all_modes`
        must emit zero non-finite pixels, cause zero non-finite leakage onto clean pixels, and surface
        an explicit invalid-lookback / non-finite-flow diagnostic counter > 0 across ALL 4 modes
        (and == 0 on the clean-flow control).
        """
        h, w = 64, 96
        xx, yy = _coord_grid(h, w)
        v1_clean = _const_flow(h, w, 3.0, 0.0)
        v2_clean = _const_flow(h, w, -3.0, 0.0)
        frames = [
            0.50 * _tex_scene(xx - 3.0 * t, yy) + 0.50 * _tex_veil(xx + 3.0 * t, yy)
            for t in (-1.0, 0.0, 1.0, 2.0)
        ]

        # Poison disjoint localized top-left patches with NaN, +Inf, and -Inf in v1 and v2
        # so both layers experience non-finite flow without collapsing into equal_motions.
        v1_bad = v1_clean.clone()
        v2_bad = v2_clean.clone()
        v1_bad[0, 8:12, 8:12] = float("nan")
        v1_bad[1, 8:12, 12:16] = float("inf")
        v1_bad[0, 12:16, 8:12] = float("-inf")
        v2_bad[0, 8:12, 22:26] = float("nan")
        v2_bad[1, 8:12, 26:30] = float("inf")
        v2_bad[0, 12:16, 22:26] = float("-inf")

        outs_clean = draw_see_through_all_modes(frames, 0.5, v1_clean, v2_clean, anchor_idx=1)
        outs_bad = draw_see_through_all_modes(frames, 0.5, v1_bad, v2_bad, anchor_idx=1)

        clean_region = torch.zeros((h, w), device=DEVICE, dtype=torch.bool)
        clean_region[34:54, 48:82] = True  # far from poisoned [8:16, 8:30] patches

        violations = []
        for mode_name in ("scene", "veil", "bending_sheet", "separate"):
            oc = outs_clean[mode_name]
            ob = outs_bad[mode_name]
            self.assertTrue(torch.isfinite(ob.rendered).all(), f"mode={mode_name} emitted non-finite rendered pixels")
            if mode_name == "separate":
                for fld in ("L1_anchor", "L2_anchor", "L1_at_s", "L2_at_s"):
                    t = getattr(ob, fld)
                    self.assertIsNotNone(t)
                    self.assertTrue(torch.isfinite(t).all(), f"mode=separate {fld} emitted non-finite pixels")
                self.assertGreater(
                    ob.fallback_reason_counts.get("nonfinite_input", 0),
                    0,
                    "mode=separate must flag nonfinite_input fallback on NaN/Inf flow",
                )
            # Zero leakage onto distant clean region:
            if mode_name in ("scene", "veil"):
                clean_diff = float((ob.rendered[:, clean_region] - oc.rendered[:, clean_region]).abs().max().item())
                if clean_diff >= 1e-4:
                    violations.append(
                        f"mode={mode_name}: localized NaN/Inf flow leaked onto clean pixels (max_diff={clean_diff:.6f})"
                    )
            elif mode_name == "separate":
                gt_05 = 0.50 * _tex_scene(xx - 1.5, yy) + 0.50 * _tex_veil(xx + 1.5, yy)
                clean_rmse = _rmse(ob.rendered, gt_05, clean_region)
                if clean_rmse >= 0.02:
                    violations.append(
                        f"mode=separate: localized NaN/Inf flow degraded distant clean region (RMSE={clean_rmse:.4f})"
                    )

            c_match = _find_diag_counter(
                oc.diagnostics,
                required_any_group1=("nonfinite", "invalid_lookback", "lookback_invalid", "invalid_flow", "bad_lookback"),
            )
            b_match = _find_diag_counter(
                ob.diagnostics,
                required_any_group1=("nonfinite", "invalid_lookback", "lookback_invalid", "invalid_flow", "bad_lookback"),
            )
            if c_match is None or b_match is None:
                violations.append(
                    f"mode={mode_name}: missing explicit non-finite/invalid lookback diagnostic counter in diagnostics "
                    f"(e.g. 'lookback_nonfinite_px' or 'nonfinite_flow_px'); got keys={sorted(ob.diagnostics.keys())}"
                )
                continue
            if c_match[1] != 0.0:
                violations.append(f"mode={mode_name}: clean flow reported {c_match[0]}={c_match[1]} != 0")
            if b_match[1] <= 0.0:
                violations.append(
                    f"mode={mode_name}: NaN/Inf flow patch reported {b_match[0]}={b_match[1]} <= 0 (silently swallowed!)"
                )

        self.assertEqual(
            violations,
            [],
            "H-03(b) localized NaN/Inf flow diagnostic guard violated:\n  " + "\n  ".join(violations),
        )


# ---------------------------------------------------------------------------
# Case 8 (M-03): Dark 10-bit Float Frames (max <= 255.5) & Rule-4 `scale_inferred`
# ---------------------------------------------------------------------------


class TestFourFunnelM03Dark10BitScaleInference(unittest.TestCase):
    def test_m03_dark_10bit_night_scene_never_misclassified_as_8bit_with_uint8_control(self):
        """M-03: Valid dark 10-bit night float32 frames (Y in [64.0, 220.0], max <= 255.5,
        plus benign dark-night lamp at 245.0 <= 255.0) must:
          1. Accept explicit `bit_depth=10` and `intensity_range=1023.0` across all public
             entrypoints (`estimate_noise_scale`, `detect_front_fixed`, `detect_see_through`,
             `draw_see_through`, `draw_see_through_all_modes`) with `scale_inferred == False`
             and true 10-bit scale (`scale_max == 1023.0`, NOT inflated/shrunk 4.01x).
          2. When auto-inferred (`bit_depth=None, intensity_range=None`), explicitly surface
             `diagnostics["scale_inferred"] is True` and `diagnostics["scale_max"] == 1023.0`
             (Rule 4), and NOT silently misclassify float32 `max <= 255.5` as 8-bit (`255.0`)!
          3. On a genuine same-input `uint8` 8-bit negative control, still cleanly infer
             8-bit scale (`scale_max == 255.0`, `scale_inferred is True`)!
        """
        h, w = 64, 80
        xx, yy = _coord_grid(h, w)
        v1 = (4.0, 0.0)
        v2 = (-4.0, 0.0)
        v1f = _const_flow(h, w, v1[0], v1[1])
        v1b = -v1f
        v2f = _const_flow(h, w, v2[0], v2[1])
        v2b = -v2f

        # Build dark 10-bit night 2-layer veil sequence strictly inside [64.0, 220.0] (float32)
        dark_veil_frames: List[torch.Tensor] = []
        dark_lamp_frames: List[torch.Tensor] = []
        for t in (-1.0, 0.0, 1.0, 2.0):
            s_t = _tex_scene(xx - v1[0] * t, yy - v1[1] * t, lo=68.0, hi=216.0)
            v_t = _tex_veil(xx - v2[0] * t, yy - v2[1] * t, lo=68.0, hi=216.0)
            comp = 0.50 * s_t + 0.50 * v_t
            dark_veil_frames.append(comp)

            # Benign dark-night streetlamp moving with Layer 1 peaking at Y ~= 245.0 <= 255.0:
            # strictly dark/mid-low in 10-bit (245 << 938 clip), yet >= 233 clip if misclassified as 8-bit!
            lamp = 120.0 * torch.exp(-(((xx - v1[0] * t - 40.0) / 7.0) ** 2 + ((yy - 32.0) / 7.0) ** 2))
            comp_lamp = comp.clone()
            comp_lamp[0] = (comp_lamp[0] + lamp).clamp(64.0, 248.0)
            dark_lamp_frames.append(comp_lamp)

        self.assertGreaterEqual(min(float(f.min().item()) for f in dark_veil_frames), 64.0)
        self.assertLessEqual(max(float(f.max().item()) for f in dark_veil_frames), 220.0)
        self.assertGreater(float(dark_lamp_frames[1][0].max().item()), 240.0)
        self.assertLessEqual(max(float(f.max().item()) for f in dark_lamp_frames), 255.0)

        # Same-input uint8 8-bit negative control tensors
        u8_veil_frames = [f.round().clamp(0, 255).to(torch.uint8) for f in dark_veil_frames]
        u8_lamp_frames = [f.round().clamp(0, 255).to(torch.uint8) for f in dark_lamp_frames]

        violations = []

        # --- 1. estimate_noise_scale ---
        s_10_bd = estimate_noise_scale(dark_veil_frames[1], bit_depth=10)
        s_10_rng = estimate_noise_scale(dark_veil_frames[1], intensity_range=1023.0)
        s_auto = estimate_noise_scale(dark_veil_frames[1])
        s_u8_auto = estimate_noise_scale(u8_veil_frames[1])
        s_u8_bd8 = estimate_noise_scale(u8_veil_frames[1], bit_depth=8)

        self.assertAlmostEqual(s_10_bd, s_10_rng, places=4)
        self.assertGreaterEqual(s_10_bd, 2.0)
        # Same-input uint8 negative control uses 8-bit uint8 scale (~1.0 floor, matching bit_depth=8)
        self.assertAlmostEqual(s_u8_auto, s_u8_bd8, places=4)
        self.assertLess(s_u8_auto, 1.5, f"uint8 negative control should use 8-bit scale (~1.0), got {s_u8_auto:.4f}")
        if abs(s_auto - s_10_bd) > 1e-3:
            violations.append(
                f"estimate_noise_scale auto on dark 10-bit float32 returned {s_auto:.4f} vs explicit bit_depth=10 "
                f"{s_10_bd:.4f} (silently misclassified as 8-bit!)"
            )

        # --- 2. detect_see_through ---
        det_bd10 = detect_see_through(
            dark_veil_frames[0], dark_veil_frames[1], dark_veil_frames[2], v1f, v1_bwd=v1b, bit_depth=10
        )
        det_rng = detect_see_through(
            dark_veil_frames[0], dark_veil_frames[1], dark_veil_frames[2], v1f, v1_bwd=v1b, intensity_range=1023.0
        )
        det_auto = detect_see_through(
            dark_veil_frames[0], dark_veil_frames[1], dark_veil_frames[2], v1f, v1_bwd=v1b
        )
        det_u8 = detect_see_through(
            u8_veil_frames[0], u8_veil_frames[1], u8_veil_frames[2], v1f, v1_bwd=v1b
        )
        interior = _interior_mask(h, w, 14)
        self.assertGreater(float(det_bd10.degree[interior].mean().item()), 0.35)
        self.assertAlmostEqual(det_bd10.diagnostics["scale_max"], 1023.0, places=3)
        self.assertAlmostEqual(det_rng.diagnostics["scale_max"], 1023.0, places=3)
        self.assertGreaterEqual(det_bd10.diagnostics["sigma"], 2.0)

        for tag, d_obj, exp_inferred, exp_scale in (
            ("detect_see_through(bit_depth=10)", det_bd10, False, 1023.0),
            ("detect_see_through(intensity_range=1023)", det_rng, False, 1023.0),
            ("detect_see_through(auto float32 dark 10-bit)", det_auto, True, 1023.0),
            ("detect_see_through(auto uint8 8-bit control)", det_u8, True, 255.0),
        ):
            if "scale_inferred" not in d_obj.diagnostics:
                violations.append(f"{tag}: missing Rule-4 diagnostics['scale_inferred']")
            elif d_obj.diagnostics["scale_inferred"] is not exp_inferred:
                violations.append(
                    f"{tag}: diagnostics['scale_inferred']={d_obj.diagnostics['scale_inferred']!r} != {exp_inferred!r}"
                )
            sc = d_obj.diagnostics.get("scale_max")
            if sc is None or abs(float(sc) - exp_scale) > 1e-3:
                violations.append(f"{tag}: diagnostics['scale_max']={sc!r} != {exp_scale}")

        if abs(det_auto.diagnostics["sigma"] - det_bd10.diagnostics["sigma"]) > 1e-3:
            violations.append(
                f"detect_see_through auto sigma={det_auto.diagnostics['sigma']:.4f} != "
                f"bit_depth=10 sigma={det_bd10.diagnostics['sigma']:.4f}"
            )

        # --- 3. draw_see_through & draw_see_through_all_modes ---
        outs_bd10 = draw_see_through_all_modes(
            dark_lamp_frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b, bit_depth=10
        )
        outs_rng = draw_see_through_all_modes(
            dark_lamp_frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b, intensity_range=1023.0
        )
        outs_auto = draw_see_through_all_modes(
            dark_lamp_frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )
        outs_u8 = draw_see_through_all_modes(
            u8_lamp_frames, 0.5, v1f, v2f, anchor_idx=1, v_scene_bwd=v1b, v_veil_bwd=v2b
        )

        # Explicit 10-bit keeps dark-night Y=245 lamp unclipped!
        self.assertEqual(
            outs_bd10["separate"].fallback_reason_counts["clipped_highlights"],
            0,
            "Explicit bit_depth=10 must not clip dark-night Y=245 lamp",
        )
        self.assertEqual(outs_rng["separate"].fallback_reason_counts["clipped_highlights"], 0)
        # Same-input uint8 negative control genuinely clips Y=245 >= 233 in 8-bit!
        self.assertGreater(
            outs_u8["separate"].fallback_reason_counts["clipped_highlights"],
            20,
            "Negative control failed: uint8 frame with Y=245 must trigger 8-bit clipped_highlights",
        )

        if outs_auto["separate"].fallback_reason_counts["clipped_highlights"] != 0:
            violations.append(
                f"draw_see_through(auto float32 dark 10-bit) falsely triggered clipped_highlights="
                f"{outs_auto['separate'].fallback_reason_counts['clipped_highlights']} on benign Y=245 night lamp!"
            )

        for mode_name in ("scene", "veil", "bending_sheet", "separate"):
            for tag, out_m, exp_inf, exp_sc in (
                (f"draw[{mode_name}](bit_depth=10)", outs_bd10[mode_name], False, 1023.0),
                (f"draw[{mode_name}](intensity_range=1023)", outs_rng[mode_name], False, 1023.0),
                (f"draw[{mode_name}](auto float32 dark 10-bit)", outs_auto[mode_name], True, 1023.0),
                (f"draw[{mode_name}](auto uint8 8-bit control)", outs_u8[mode_name], True, 255.0),
            ):
                if "scale_inferred" not in out_m.diagnostics:
                    violations.append(f"{tag}: missing Rule-4 diagnostics['scale_inferred']")
                elif out_m.diagnostics["scale_inferred"] is not exp_inf:
                    violations.append(
                        f"{tag}: diagnostics['scale_inferred']={out_m.diagnostics['scale_inferred']!r} != {exp_inf!r}"
                    )
                sc = out_m.diagnostics.get("scale_max")
                if sc is None or abs(float(sc) - exp_sc) > 1e-3:
                    violations.append(f"{tag}: diagnostics['scale_max']={sc!r} != {exp_sc}")

            if not torch.allclose(outs_auto[mode_name].rendered, outs_bd10[mode_name].rendered, atol=1e-3):
                diff_m = float((outs_auto[mode_name].rendered - outs_bd10[mode_name].rendered).abs().max().item())
                violations.append(
                    f"draw[{mode_name}] auto dark 10-bit diverged from explicit bit_depth=10 (max_diff={diff_m:.4f})"
                )

        # --- 4. detect_front_fixed ---
        ff_frames_01, ff_vf, ff_vb, ff_vcf, ff_vcb, ff_vcn, ff_strip, _ = _build_fence_vs_wall_sequence(
            h=64,
            w=96,
            fence_in_front=True,
            strips_x=[(32.0, 40.0), (48.0, 56.0)],
            mover_positions=[(12.0, 8.0), (20.0, 8.0), (28.0, 8.0), (36.0, 8.0)],
            mover_w=44.0,
            mover_h=48.0,
            v_cam=(0.0, 0.0),
        )
        # Map [0, 1] sequence strictly into dark 10-bit studio levels [64.0, 220.0] (max <= 220.0 <= 255.5)
        ff_dark_10 = [64.0 + 156.0 * f for f in ff_frames_01]
        ff_dark_u8 = [f.round().clamp(0, 255).to(torch.uint8) for f in ff_dark_10]
        self.assertGreaterEqual(min(float(f.min().item()) for f in ff_dark_10), 64.0)
        self.assertLessEqual(max(float(f.max().item()) for f in ff_dark_10), 220.0)

        ff_bd10 = detect_front_fixed(
            ff_dark_10, ff_vf, ff_vb, ff_vcf, ff_vcb, anchor_idx=1, v_cam_next_fwd=ff_vcn, cell_size=4, bit_depth=10
        )
        ff_rng = detect_front_fixed(
            ff_dark_10, ff_vf, ff_vb, ff_vcf, ff_vcb, anchor_idx=1, v_cam_next_fwd=ff_vcn, cell_size=4, intensity_range=1023.0
        )
        ff_auto = detect_front_fixed(
            ff_dark_10, ff_vf, ff_vb, ff_vcf, ff_vcb, anchor_idx=1, v_cam_next_fwd=ff_vcn, cell_size=4
        )
        ff_u8 = detect_front_fixed(
            ff_dark_u8, ff_vf, ff_vb, ff_vcf, ff_vcb, anchor_idx=1, v_cam_next_fwd=ff_vcn, cell_size=4
        )
        self.assertTrue(ff_bd10.front_fixed_mask.any(), "Explicit bit_depth=10 dark night fence must promote")
        self.assertGreaterEqual(ff_bd10.diagnostics["sigma"], 2.0)

        for tag, ff_obj, exp_inf, exp_sc in (
            ("detect_front_fixed(bit_depth=10)", ff_bd10, False, 1023.0),
            ("detect_front_fixed(intensity_range=1023)", ff_rng, False, 1023.0),
            ("detect_front_fixed(auto float32 dark 10-bit)", ff_auto, True, 1023.0),
            ("detect_front_fixed(auto uint8 8-bit control)", ff_u8, True, 255.0),
        ):
            if "scale_inferred" not in ff_obj.diagnostics:
                violations.append(f"{tag}: missing Rule-4 diagnostics['scale_inferred']")
            elif ff_obj.diagnostics["scale_inferred"] is not exp_inf:
                violations.append(
                    f"{tag}: diagnostics['scale_inferred']={ff_obj.diagnostics['scale_inferred']!r} != {exp_inf!r}"
                )
            sc = ff_obj.diagnostics.get("scale_max")
            if sc is None or abs(float(sc) - exp_sc) > 1e-3:
                violations.append(f"{tag}: diagnostics['scale_max']={sc!r} != {exp_sc}")

        if abs(ff_auto.diagnostics["sigma"] - ff_bd10.diagnostics["sigma"]) > 1e-3:
            violations.append(
                f"detect_front_fixed auto sigma={ff_auto.diagnostics['sigma']:.4f} != "
                f"bit_depth=10 sigma={ff_bd10.diagnostics['sigma']:.4f} (4.01x scale drift!)"
            )
        if not torch.allclose(ff_auto.front_fixed_conf, ff_bd10.front_fixed_conf, atol=1e-4):
            violations.append("detect_front_fixed auto dark 10-bit front_fixed_conf diverged from explicit bit_depth=10")

        self.assertEqual(
            violations,
            [],
            "M-03 dark 10-bit float scale inference / Rule-4 scale_inferred contract violated:\n  "
            + "\n  ".join(violations),
        )


if __name__ == "__main__":
    unittest.main()
