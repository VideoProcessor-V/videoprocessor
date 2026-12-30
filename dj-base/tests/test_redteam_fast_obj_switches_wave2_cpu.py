"""Cross-model independent adversarial Red-Team Wave 2 CPU test suite for stations.fast_obj_switches.

Strictly written blind against the public API contract, FaceMask.h C++ contract, real O04 kFaceMask
binary product, and upstream specs:
  - FaceMask.h (id 37: 16-px cells, 4-px soft mask, YuNet 0.50 scoreThreshold, exact PayloadBytes())
  - 2026-12-29_claude-answer-literature.md ("Added 17:00": Items 8-10 + shutter/blur candidate)
  - 2026-12-29_claude-answer-focus.md & CLAUDE-CHANGES.md (#22, #35: O04 0.524 clock vs 0.90 face)

Pure CPU only (CUDA_VISIBLE_DEVICES="-1" set before importing torch).
Every protection test carries an in-test same-input negative control proving the underlying hazard is real.
"""

from __future__ import annotations

import math
import os
import sys
import time
import unittest
from pathlib import Path
from typing import Dict, List, Set, Tuple

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

import torch  # noqa: E402
import torch.nn.functional as F  # noqa: E402
from torch.overrides import TorchFunctionMode  # noqa: E402

from stations.fast_obj_switches import (  # noqa: E402
    FACE_MASK_CELL_PX,
    FACE_MASK_FIXED_BYTES,
    FACE_MASK_SOFT_PX,
    FaceMaskRecord,
    ThingIdTracker,
    estimate_shutter_and_blur_length,
    load_kfacemask,
    pack_kfacemask_bytes,
    run_cam_residual,
    run_face_whole,
)


CPU = torch.device("cpu")
O04_FRAME8_BIN = Path(REPO_ROOT) / "inputs" / "face_masks" / "O04" / "frame_0008.bin"
O04_SRC_HW = (2160, 3840)


def _make_grid_xy(h: int, w: int) -> Tuple[torch.Tensor, torch.Tensor]:
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=CPU),
        torch.arange(w, dtype=torch.float32, device=CPU),
        indexing="ij",
    )
    return xx, yy


def _make_const_flow(h: int, w: int, dx: float, dy: float) -> torch.Tensor:
    flow = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)
    flow[0].fill_(dx)
    flow[1].fill_(dy)
    return flow


def _eval_smooth_texture(
    x: torch.Tensor,
    y: torch.Tensor,
    h: int,
    w: int,
    *,
    low: float = 45.0,
    high: float = 175.0,
    phase: float = 0.0,
) -> torch.Tensor:
    """Analytically evaluate a smooth multi-frequency 2D texture in [low, high]."""
    xn = x / max(w - 1, 1)
    yn = y / max(h - 1, 1)
    tex = (
        0.35 * torch.sin(2.0 * math.pi * (3.0 * xn + 1.5 * yn) + phase)
        + 0.25 * torch.cos(2.0 * math.pi * (1.5 * xn - 4.0 * yn) - 0.7 * phase)
        + 0.22 * torch.sin(2.0 * math.pi * (5.0 * xn + 2.5 * yn) + 1.3 * phase)
        + 0.18 * torch.cos(2.0 * math.pi * (4.0 * xn + 3.5 * yn))
    )
    mid = 0.5 * (low + high)
    half_span = 0.48 * (high - low)
    return mid + half_span * tex


def _normal_cdf(u: torch.Tensor) -> torch.Tensor:
    return 0.5 * (1.0 + torch.erf(u / math.sqrt(2.0)))


def _normal_cdf_antideriv(u: torch.Tensor) -> torch.Tensor:
    """Exact antiderivative integral Phi(u) du = u * Phi(u) + phi(u)."""
    phi = (1.0 / math.sqrt(2.0 * math.pi)) * torch.exp(-0.5 * u * u)
    return u * _normal_cdf(u) + phi


def _defocused_and_motion_blurred_1d_interval(
    coord: torch.Tensor,
    a0: float,
    a1: float,
    *,
    sigma_opt: float,
    boxcar_len: float,
) -> torch.Tensor:
    """Exact analytical 1D convolution of 1_[a0, a1] with N(0, sigma_opt^2) and Boxcar(boxcar_len)."""
    def step_resp(s: torch.Tensor) -> torch.Tensor:
        if sigma_opt <= 1e-9 and boxcar_len <= 1e-9:
            return (s >= 0.0).to(torch.float32)
        if sigma_opt <= 1e-9:
            return torch.clamp(s / boxcar_len + 0.5, 0.0, 1.0)
        if boxcar_len <= 1e-9:
            return _normal_cdf(s / sigma_opt)
        u_plus = (s + 0.5 * boxcar_len) / sigma_opt
        u_minus = (s - 0.5 * boxcar_len) / sigma_opt
        return (sigma_opt / boxcar_len) * (_normal_cdf_antideriv(u_plus) - _normal_cdf_antideriv(u_minus))

    return torch.clamp(step_resp(coord - a0) - step_resp(coord - a1), 0.0, 1.0)


def _analytical_2d_card_defocus_and_motion(
    h: int,
    w: int,
    *,
    motion_angle_rad: float,
    sigma_opt_px: float,
    motion_blur_px: float,
    half_extent_px: float = 34.0,
    low_val: float = 20.0,
    high_val: float = 220.0,
) -> torch.Tensor:
    """Exact 2D analytical convolution of a rotated square card with isotropic 2D Gaussian + 1D motion boxcar."""
    xx, yy = _make_grid_xy(h, w)
    cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
    c, s = math.cos(motion_angle_rad), math.sin(motion_angle_rad)
    # Coordinates aligned with unit motion u = (c, s) and perpendicular u_perp = (-s, c).
    # Because 2D Gaussian PSF is rotationally invariant, PSF(x', y') = (G_sigma * Boxcar_L)(x') * G_sigma(y').
    xp = (xx - cx) * c + (yy - cy) * s
    yp = -(xx - cx) * s + (yy - cy) * c
    fx = _defocused_and_motion_blurred_1d_interval(
        xp, -half_extent_px, +half_extent_px, sigma_opt=sigma_opt_px, boxcar_len=motion_blur_px
    )
    fy = _defocused_and_motion_blurred_1d_interval(
        yp, -half_extent_px, +half_extent_px, sigma_opt=sigma_opt_px, boxcar_len=0.0
    )
    return low_val + (high_val - low_val) * (fx * fy)


def _boxcar_blurred_edge(
    h: int,
    w: int,
    *,
    motion_angle_rad: float,
    edge_normal_angle_rad: float,
    blur_length_px: float,
    center_xy: Tuple[float, float],
    low_val: float = 20.0,
    high_val: float = 220.0,
) -> torch.Tensor:
    xx, yy = _make_grid_xy(h, w)
    cx, cy = center_xy
    ux, uy = math.cos(motion_angle_rad), math.sin(motion_angle_rad)
    nx, ny = math.cos(edge_normal_angle_rad), math.sin(edge_normal_angle_rad)
    ndotu = nx * ux + ny * uy
    d_u = ((xx - cx) * nx + (yy - cy) * ny) / ndotu
    ramp = torch.clamp(d_u / blur_length_px + 0.5, 0.0, 1.0)
    return low_val + (high_val - low_val) * ramp


def _naive_boxcar_width_from_1d_profile(profile: torch.Tensor) -> float:
    """Naive 1D forward-difference second-moment boxcar width sqrt(12 * Var) without defocus subtraction."""
    diff = (profile[1:] - profile[:-1]).abs()
    total = float(diff.sum().item())
    if total <= 1e-9:
        return 0.0
    pos = torch.arange(diff.numel(), dtype=torch.float32, device=diff.device) + 0.5
    mean = float((pos * diff).sum().item()) / total
    var = float((((pos - mean) ** 2) * diff).sum().item()) / total
    return math.sqrt(max(0.0, 12.0 * var))


class TestPureCpuGuard(unittest.TestCase):
    """Ensure Wave 2 Red-Team suite runs strictly on CPU with CUDA masked out."""

    def test_cuda_is_disabled(self) -> None:
        self.assertEqual(os.environ.get("CUDA_VISIBLE_DEVICES"), "-1")
        self.assertFalse(torch.cuda.is_available())


class TestP0Fos1RealO04AndPartialEdgeAlignment(unittest.TestCase):
    """[P0-FOS1] Real O04 frame_0008.bin confidence ramp + 3-frame grain via run_cam_residual + partial-edge cells."""

    def _load_real_o04(self) -> Tuple[FaceMaskRecord, Tuple[float, float, float, float, float], Tuple[float, float, float, float, float]]:
        self.assertTrue(O04_FRAME8_BIN.is_file(), f"Missing real O04 face mask file: {O04_FRAME8_BIN}")
        rec = load_kfacemask(O04_FRAME8_BIN, device=CPU, src_hw=O04_SRC_HW)
        self.assertTrue(rec.valid, f"Real O04 frame_0008.bin failed to load: {rec.absence_reason}")
        self.assertTrue(rec.detector_ran)
        self.assertEqual((rec.cells_h, rec.cells_w), (135, 240))
        self.assertEqual(len(rec.boxes), 2)

        boxes_sorted = sorted(rec.boxes, key=lambda b: b[4], reverse=True)
        face_box, clock_box = boxes_sorted[0], boxes_sorted[1]
        # Verify real O04 scores match the YuNet 0.90 real face and 0.524 wall clock false positive.
        self.assertGreater(face_box[4], 0.88)
        self.assertGreater(clock_box[4], 0.50)
        self.assertLess(clock_box[4], 0.55)
        return rec, face_box, clock_box

    @staticmethod
    def _box_masks(
        h: int,
        w: int,
        src_hw: Tuple[int, int],
        box: Tuple[float, float, float, float, float],
        *,
        core_shrink: float = 0.25,
    ) -> Tuple[torch.Tensor, torch.Tensor]:
        """Return (full_box_mask, interior_core_mask) scaled from source pixels to target_hw."""
        src_h, src_w = src_hw
        sx = w / float(src_w)
        sy = h / float(src_h)
        x0, y0, x1, y1, _ = box
        tx0, tx1 = x0 * sx, x1 * sx
        ty0, ty1 = y0 * sy, y1 * sy
        bw, bh = tx1 - tx0, ty1 - ty0

        xx, yy = _make_grid_xy(h, w)
        full_mask = (xx >= tx0) & (xx < tx1) & (yy >= ty0) & (yy < ty1)
        core_mask = (
            (xx >= tx0 + core_shrink * bw)
            & (xx < tx1 - core_shrink * bw)
            & (yy >= ty0 + core_shrink * bh)
            & (yy < ty1 - core_shrink * bh)
        )
        return full_mask, core_mask

    def test_real_o04_3frame_grain_cam_residual_into_face_whole(self) -> None:
        rec, face_box, clock_box = self._load_real_o04()
        # Station 3 quarter-res / compact 16:9 grid (540x960 = exact 1:4 of 3840x2160, 4x4 target px per 16-px cell).
        th, tw = 540, 960
        face_full, face_core = self._box_masks(th, tw, O04_SRC_HW, face_box, core_shrink=0.25)
        clock_full, clock_core = self._box_masks(th, tw, O04_SRC_HW, clock_box, core_shrink=0.25)
        self.assertGreater(int(face_core.sum().item()), 1000)
        self.assertGreater(int(clock_core.sum().item()), 1000)
        self.assertFalse(bool((face_full & clock_full).any().item()))

        # Build 3-frame 10-bit [64..940] textured room + static textured wall clock + moving real face.
        xx, yy = _make_grid_xy(th, tw)
        pan_dx, pan_dy = 2.0, -1.0  # camera pan in target pixels/frame

        def render_static_world(wx: torch.Tensor, wy: torch.Tensor) -> torch.Tensor:
            bg = _eval_smooth_texture(wx, wy, th, tw, low=220.0, high=520.0, phase=0.0)
            # Textured static wall clock dial fixed to the room wall (zero independent motion!).
            sx = tw / float(O04_SRC_HW[1])
            sy = th / float(O04_SRC_HW[0])
            ccx = 0.5 * (clock_box[0] + clock_box[2]) * sx
            ccy = 0.5 * (clock_box[1] + clock_box[3]) * sy
            crx = 0.46 * (clock_box[2] - clock_box[0]) * sx
            cry = 0.46 * (clock_box[3] - clock_box[1]) * sy
            r_norm = torch.sqrt(((wx - ccx) / crx) ** 2 + ((wy - ccy) / cry) ** 2 + 1e-8)
            clock_alpha = torch.clamp((1.0 - r_norm) * 6.0, 0.0, 1.0)
            clock_tex = 640.0 + 130.0 * torch.cos(2.0 * math.pi * 3.0 * r_norm) + 70.0 * torch.sin(
                4.0 * torch.atan2(wy - ccy, wx - ccx)
            )
            return (1.0 - clock_alpha) * bg + clock_alpha * clock_tex

        def overlay_moving_face(base_img: torch.Tensor, shift_x: float, shift_y: float) -> torch.Tensor:
            sx = tw / float(O04_SRC_HW[1])
            sy = th / float(O04_SRC_HW[0])
            fcx = 0.5 * (face_box[0] + face_box[2]) * sx + shift_x
            fcy = 0.5 * (face_box[1] + face_box[3]) * sy + shift_y
            frx = 0.48 * (face_box[2] - face_box[0]) * sx
            fry = 0.48 * (face_box[3] - face_box[1]) * sy
            # Local coordinates attached to the moving face so its internal texture moves coherently.
            lx = xx - fcx
            ly = yy - fcy
            r_norm = torch.sqrt((lx / frx) ** 2 + (ly / fry) ** 2 + 1e-8)
            face_alpha = torch.clamp((1.0 - r_norm) * 8.0, 0.0, 1.0)
            face_tex = _eval_smooth_texture(lx + 300.0, ly + 300.0, th, tw, low=610.0, high=840.0, phase=1.7)
            return (1.0 - face_alpha) * base_img + face_alpha * face_tex

        # Face moves independently relative to the room wall by (+9.0, -2.0) target px/frame.
        mvx, mvy = 9.0, -2.0
        clean_prev = overlay_moving_face(render_static_world(xx + pan_dx, yy + pan_dy), -pan_dx - mvx, -pan_dy - mvy)
        clean_cur = overlay_moving_face(render_static_world(xx, yy), 0.0, 0.0)
        clean_next = overlay_moving_face(render_static_world(xx - pan_dx, yy - pan_dy), +pan_dx + mvx, +pan_dy + mvy)

        # Realistic 10-bit Gaussian film grain (sigma = 5.0 codes in [4, 6]) independently per film frame.
        sigma_grain = 5.0
        gen = torch.Generator(device=CPU)
        gen.manual_seed(20261230)
        g_prev = torch.randn((th, tw), generator=gen, dtype=torch.float32, device=CPU) * sigma_grain
        g_cur = torch.randn((th, tw), generator=gen, dtype=torch.float32, device=CPU) * sigma_grain
        g_next = torch.randn((th, tw), generator=gen, dtype=torch.float32, device=CPU) * sigma_grain

        I_prev = torch.clamp(clean_prev + g_prev, 0.0, 1023.0)
        I_cur = torch.clamp(clean_cur + g_cur, 0.0, 1023.0)
        I_next = torch.clamp(clean_next + g_next, 0.0, 1023.0)

        cam_to_prev = _make_const_flow(th, tw, -pan_dx, -pan_dy)
        cam_to_next = _make_const_flow(th, tw, +pan_dx, +pan_dy)

        # Pipe all 3 grainy frames through REAL run_cam_residual!
        cam_res = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=sigma_grain)

        # Mandatory same-input negative control 1:
        # Under 3-frame i.i.d. Gaussian grain, Cov(I_cur - I_prev_w, I_cur - I_next_w) = +sigma^2 (rho = +0.5),
        # so naive single-pixel same-polarity grain spikes exceed sigma_grain on > 10% of static clock pixels!
        d_prev_clock = (g_cur - g_prev)[clock_core]
        d_next_clock = (g_cur - g_next)[clock_core]
        naive_grain_spikes = (d_prev_clock * d_next_clock > 0.0) & (
            torch.minimum(d_prev_clock.abs(), d_next_clock.abs()) > sigma_grain
        )
        naive_spike_frac = float(naive_grain_spikes.float().mean().item())
        self.assertGreater(
            naive_spike_frac,
            0.08,
            f"Negative control failed: 3-frame correlated grain hazard too weak ({naive_spike_frac:.4f})",
        )
        # Mandatory same-input negative control 2: binary mask cutoff (>= 0.50) treats 0.524 clock == 0.90 face.
        self.assertGreater(float(rec.confidence.max().item()), 0.88)
        clock_cy0 = int(clock_box[1] // 16) + 4
        clock_cy1 = int(clock_box[3] // 16) - 4
        clock_cx0 = int(clock_box[0] // 16) + 4
        clock_cx1 = int(clock_box[2] // 16) - 4
        clock_cell_conf = float(rec.confidence[clock_cy0:clock_cy1, clock_cx0:clock_cx1].mean().item())
        self.assertGreater(clock_cell_conf, 0.50)
        self.assertLess(clock_cell_conf, 0.56)

        # Build Station 3 inputs: moving face is base_fg with independent motion; static clock is background (0)
        # with realistic sub-threshold noisy matcher jitter from 10-bit grain.
        base_fg = face_full.to(torch.float32)
        motion_tol = 5.0
        jitter = (torch.randn((th, tw), generator=gen, dtype=torch.float32, device=CPU) * 1.1).abs()
        motion_diff = jitter + face_full.to(torch.float32) * math.hypot(mvx, mvy)
        proposed_cut = torch.ones((th, tw), dtype=torch.float32, device=CPU)

        out = run_face_whole(
            rec,
            (th, tw),
            motion_diff=motion_diff,
            motion_tol=motion_tol,
            base_fg=base_fg,
            proposed_interior_cut=proposed_cut,
            covering_evidence=torch.zeros((th, tw), dtype=torch.float32, device=CPU),
            luma=I_cur,
            cam_photometric_err=cam_res.signed_luma_residual.abs(),
            cam_residual_thing_vote=cam_res.thing_vote,
            sc=sigma_grain,
            src_hw=O04_SRC_HW,
            device=CPU,
        )
        self.assertTrue(out.face_record_valid)

        face_weight = float(out.effective_weight[face_core].mean().item())
        clock_weight_mean = float(out.effective_weight[clock_core].mean().item())
        clock_weight_max = float(out.effective_weight[clock_core].max().item())
        clock_cut_supp_max = float(out.cut_suppression[clock_full].max().item())

        # 1. Moving 0.90 real face MUST receive strong protection (> 0.85).
        self.assertGreater(
            face_weight,
            0.85,
            f"O04 0.90 real moving face under-protected: effective_weight={face_weight:.4f} (expected > 0.85)",
        )
        # 2. Static 0.524 wall clock MUST get weak/zero weight (< 0.35, << 0.5) and ZERO hard cut ban (< 0.50).
        self.assertLess(
            clock_weight_mean,
            0.35,
            f"O04 0.524 static wall clock over-weighted: mean={clock_weight_mean:.4f} (expected < 0.35)",
        )
        self.assertLess(
            clock_weight_max,
            0.35,
            f"O04 0.524 static wall clock grain spike leaked into effective_weight: max={clock_weight_max:.4f}",
        )
        self.assertLess(
            clock_cut_supp_max,
            0.50,
            f"O04 0.524 wall clock suffered hard/excessive cut ban: max cut_suppression={clock_cut_supp_max:.4f}",
        )
        # 3. ZERO false foreground promotion on the static wall clock under realistic 3-frame Gaussian grain!
        self.assertIsNotNone(out.updated_fg)
        clock_fg_promoted = float(out.updated_fg[clock_full].to(torch.float32).max().item())
        self.assertEqual(
            clock_fg_promoted,
            0.0,
            f"O04 0.524 static wall clock falsely promoted to foreground under 3-frame grain: max={clock_fg_promoted}",
        )
        self.assertGreater(float(out.updated_fg[face_core].to(torch.float32).mean().item()), 0.95)

    def test_real_o04_confidence_ramp_separates_090_face_from_0524_clock_under_equal_motion(self) -> None:
        """Even when motion/residual is active everywhere (no wall-veto rescue), 0.524 clock << 0.5 vs 0.90 face > 0.85."""
        rec, face_box, clock_box = self._load_real_o04()
        th, tw = 540, 960
        _, face_core = self._box_masks(th, tw, O04_SRC_HW, face_box, core_shrink=0.28)
        clock_full, clock_core = self._box_masks(th, tw, O04_SRC_HW, clock_box, core_shrink=0.28)

        xx, yy = _make_grid_xy(th, tw)
        luma = _eval_smooth_texture(xx, yy, th, tw, low=200.0, high=800.0)

        # Supply identical active foreground & motion evidence everywhere so ONLY kFaceMask confidence differs!
        out_eq = run_face_whole(
            rec,
            (th, tw),
            motion_diff=torch.full((th, tw), 14.0, dtype=torch.float32, device=CPU),
            motion_tol=5.0,
            base_fg=torch.ones((th, tw), dtype=torch.float32, device=CPU),
            proposed_interior_cut=torch.ones((th, tw), dtype=torch.float32, device=CPU),
            covering_evidence=torch.zeros((th, tw), dtype=torch.float32, device=CPU),
            luma=luma,
            cam_photometric_err=torch.full((th, tw), 45.0, dtype=torch.float32, device=CPU),
            cam_residual_thing_vote=torch.ones((th, tw), dtype=torch.float32, device=CPU),
            sc=6.0,
            src_hw=O04_SRC_HW,
            device=CPU,
        )

        face_w = float(out_eq.effective_weight[face_core].mean().item())
        clock_w = float(out_eq.effective_weight[clock_core].mean().item())
        clock_cut = float(out_eq.cut_suppression[clock_full].max().item())

        # Naive linear probability (score itself = 0.5255) violates < 0.35 (same-input negative control).
        naive_linear_clock = float(rec.confidence[30:60, 10:30].mean().item())
        self.assertGreater(naive_linear_clock, 0.50)

        self.assertGreater(
            face_w,
            0.85,
            f"0.90 real face confidence ramp too weak: {face_w:.4f} (expected > 0.85)",
        )
        self.assertLess(
            clock_w,
            0.35,
            f"0.524 marginal detection (YuNet floor=0.50) got excessive hint weight: {clock_w:.4f} (expected < 0.35)",
        )
        self.assertLess(
            clock_cut,
            0.50,
            f"0.524 marginal detection triggered excessive cut suppression: {clock_cut:.4f} (expected < 0.50)",
        )

    def test_partial_edge_cell_alignment_1920x1080_and_2048x858_zero_upward_bleed(self) -> None:
        """1080 = 67*16 + 8 and 858 = 53*16 + 10: last cell row must align to floor(y_src / 16) with 0 upward bleed."""
        cases = [
            # (src_w, src_h, half_w, half_h, exact_half_boundary_y)
            (1920, 1080, 960, 540, (67 * 16) // 2),  # 1072 // 2 = 536 (last cell = 4 half-res px = 8 src px)
            (2048, 858, 1024, 429, (53 * 16) // 2),  # 848 // 2 = 424 (last cell = 5 half-res px = 10 src px)
        ]
        for src_w, src_h, half_w, half_h, y_half_start in cases:
            with self.subTest(res=f"{src_w}x{src_h}"):
                grid_w = math.ceil(src_w / FACE_MASK_CELL_PX)
                grid_h = math.ceil(src_h / FACE_MASK_CELL_PX)

                # Pack real kFaceMask binary where ONLY the last partial cell row cy = grid_h - 1 is covered (1.0).
                y_src_start = float((grid_h - 1) * FACE_MASK_CELL_PX)
                last_row_box = [(0.0, y_src_start, float(src_w), float(src_h), 1.0)]
                blob = pack_kfacemask_bytes(src_w, src_h, last_row_box, detector_ran=True, include_soft=False)
                rec = load_kfacemask(blob, device=CPU, src_hw=(src_h, src_w))
                self.assertTrue(rec.valid)
                self.assertEqual((rec.cells_h, rec.cells_w), (grid_h, grid_w))
                self.assertEqual(float(rec.confidence[:-1, :].abs().max().item()), 0.0)
                self.assertAlmostEqual(float(rec.confidence[-1, :].min().item()), 1.0, places=5)

                # Mandatory same-input negative control: F.interpolate(..., mode="nearest") stretches 68*16=1088
                # (or 54*16=864) across 540 (or 429), bleeding cy = grid_h - 1 upward by 2-3 half-res rows (4-6 src px)!
                naive_interp = F.interpolate(
                    rec.confidence.view(1, 1, grid_h, grid_w), size=(half_h, half_w), mode="nearest"
                )[0, 0]
                naive_bleed_rows = int((naive_interp[:y_half_start, :].max(dim=1).values > 0.5).sum().item())
                self.assertGreaterEqual(
                    naive_bleed_rows,
                    2,
                    f"[{src_w}x{src_h}] Negative control expected >=2 half-res rows of F.interpolate upward bleed",
                )

                xx, yy = _make_grid_xy(half_h, half_w)
                luma = _eval_smooth_texture(xx, yy, half_h, half_w, low=150.0, high=750.0)
                out = run_face_whole(
                    rec,
                    (half_h, half_w),
                    motion_diff=torch.full((half_h, half_w), 14.0, dtype=torch.float32, device=CPU),
                    motion_tol=5.0,
                    base_fg=torch.ones((half_h, half_w), dtype=torch.float32, device=CPU),
                    proposed_interior_cut=torch.ones((half_h, half_w), dtype=torch.float32, device=CPU),
                    luma=luma,
                    cam_photometric_err=torch.full((half_h, half_w), 40.0, dtype=torch.float32, device=CPU),
                    cam_residual_thing_vote=torch.ones((half_h, half_w), dtype=torch.float32, device=CPU),
                    sc=6.0,
                    src_hw=(src_h, src_w),
                    device=CPU,
                )

                upward_bleed = float(out.effective_weight[:y_half_start, :].abs().max().item())
                last_cell_min = float(out.effective_weight[y_half_start:, :].min().item())
                self.assertEqual(
                    upward_bleed,
                    0.0,
                    f"[{src_w}x{src_h}] Upward vertical cell bleed into cy=grid_h-2 (y_half < {y_half_start}): max={upward_bleed}",
                )
                self.assertEqual(
                    float(out.cut_suppression[:y_half_start, :].abs().max().item()),
                    0.0,
                    f"[{src_w}x{src_h}] Upward cut_suppression bleed into cy=grid_h-2",
                )
                self.assertGreater(
                    last_cell_min,
                    0.85,
                    f"[{src_w}x{src_h}] Partial last cell row (y_half >= {y_half_start}) lost face weight: min={last_cell_min}",
                )

    def test_cam_residual_thing_vote_only_grainy_static_wall_veto(self) -> None:
        """When cam_residual_thing_vote is supplied WITHOUT cam_photometric_err, 3-frame i.i.d. Gaussian grain
        on a static textured wall MUST be vetoed (0.0 leaked weight on a 0.90 FP face mask), while a genuine
        moving textured face on the same grainy frames stays protected (> 0.85)."""
        H, W = 64, 64
        g = torch.Generator(device=CPU).manual_seed(123)
        bg = torch.full((H, W), 500.0, dtype=torch.float32, device=CPU) + torch.randn((H, W), generator=g, device=CPU) * 15.0
        f0 = bg + torch.randn((H, W), generator=g, device=CPU) * 5.0
        f1 = bg + torch.randn((H, W), generator=g, device=CPU) * 5.0
        f2 = bg + torch.randn((H, W), generator=g, device=CPU) * 5.0
        z = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        cr_static = run_cam_residual(f0, f1, f2, z, z, sc=5.0)
        raw_fp = pack_kfacemask_bytes(128, 128, [(32.0, 32.0, 96.0, 96.0, 0.90)], detector_ran=True)
        face_px = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        face_px[16:48, 16:48] = True

        out_static = run_face_whole(
            raw_fp,
            (H, W),
            cam_residual_thing_vote=cr_static.thing_vote,
            cam_photometric_err=None,
            luma=f1,
            sc=5.0,
            src_hw=(128, 128),
            device=CPU,
        )
        leaked_max = float(out_static.effective_weight[face_px].max().item())
        self.assertLess(
            leaked_max,
            0.05,
            f"cam_residual_thing_vote-only static grainy wall leaked weight onto 0.90 FP mask: max={leaked_max:.4f}",
        )

        # Same-input positive control: genuine moving bright/textured face (+6 px/frame) on the exact same grainy bg!
        fg_patch = torch.full((32, 32), 760.0, dtype=torch.float32, device=CPU) + torch.randn((32, 32), generator=g, device=CPU) * 25.0
        mf0, mf1, mf2 = f0.clone(), f1.clone(), f2.clone()
        mf0[16:48, 10:42] = fg_patch
        mf1[16:48, 16:48] = fg_patch
        mf2[16:48, 22:54] = fg_patch
        cr_move = run_cam_residual(mf0, mf1, mf2, z, z, sc=5.0)
        out_move = run_face_whole(
            raw_fp,
            (H, W),
            cam_residual_thing_vote=cr_move.thing_vote,
            cam_photometric_err=None,
            luma=mf1,
            sc=5.0,
            src_hw=(128, 128),
            device=CPU,
        )
        move_mean = float(out_move.effective_weight[face_px].mean().item())
        self.assertGreater(
            move_mean,
            0.85,
            f"Positive control failed: moving textured face lost protection under thing_vote-only guard: mean={move_mean:.4f}",
        )


class TestP0Fos2LoadKFaceMaskAmbiguousAspectAndExactPayload(unittest.TestCase):
    """[P0-FOS2] Ambiguous soft-mask aspect (src_hw=None) + exact PayloadBytes() when kSoftMask == 0."""

    def test_ambiguous_soft_mask_aspect_src_hw_none_keeps_valid_16px_cells(self) -> None:
        """1920x956 (480*239 == 478*240) and 64x60 (16*15 == 15*16): valid=True for cells, soft_mask=None + reason."""
        for src_w, src_h in ((1920, 956), (64, 60)):
            with self.subTest(res=f"{src_w}x{src_h}"):
                cw = math.ceil(src_w / FACE_MASK_CELL_PX)
                ch = math.ceil(src_h / FACE_MASK_CELL_PX)
                sw = math.ceil(src_w / FACE_MASK_SOFT_PX)
                sh = math.ceil(src_h / FACE_MASK_SOFT_PX)
                soft_bytes = sw * sh

                # Prove mathematically that (sw, sh) has >= 2 valid factorizations in [4*cw-3..4*cw] x [4*ch-3..4*ch].
                candidates = [
                    ( cand_sw, cand_sh )
                    for cand_sw in range(4 * cw - 3, 4 * cw + 1)
                    for cand_sh in range(4 * ch - 3, 4 * ch + 1)
                    if cand_sw * cand_sh == soft_bytes
                ]
                self.assertGreaterEqual(len(candidates), 2, f"Expected ambiguous soft dimensions for {src_w}x{src_h}")

                # Place a strong face box covering interior 16-px cells in source pixel coordinates.
                box = [(0.20 * src_w, 0.20 * src_h, 0.75 * src_w, 0.75 * src_h, 0.94)]
                blob = pack_kfacemask_bytes(src_w, src_h, box, detector_ran=True, include_soft=True)

                # Same-input negative control: guessing the wrong factorization scrambles 2D soft_mask row stride!
                wrong_sw, wrong_sh = next((c_sw, c_sh) for c_sw, c_sh in candidates if (c_sw, c_sh) != (sw, sh))
                raw_soft = torch.tensor(
                    list(blob[FACE_MASK_FIXED_BYTES + cw * ch :]), dtype=torch.float32, device=CPU
                ) / 255.0
                true_soft = raw_soft.view(sh, sw)
                wrong_soft = raw_soft.view(wrong_sh, wrong_sw)
                self.assertNotEqual(tuple(true_soft.shape), tuple(wrong_soft.shape))

                # Load WITHOUT src_hw: must NEVER discard valid 16-px cells, and must NOT silently guess soft stride!
                rec_no_hw = load_kfacemask(blob, device=CPU, src_hw=None)
                self.assertTrue(
                    rec_no_hw.valid,
                    f"[{src_w}x{src_h}] Valid kFaceMask discarded when soft aspect is ambiguous: {rec_no_hw.absence_reason}",
                )
                self.assertTrue(rec_no_hw.detector_ran)
                self.assertEqual((rec_no_hw.cells_h, rec_no_hw.cells_w), (ch, cw))
                self.assertGreater(float(rec_no_hw.face_prob.max().item()), 0.85)
                self.assertGreater(float(rec_no_hw.confidence.max().item()), 0.85)
                self.assertIsNone(
                    rec_no_hw.soft_mask,
                    f"[{src_w}x{src_h}] Ambiguous soft_mask must stay None when src_hw=None, got shape "
                    f"{None if rec_no_hw.soft_mask is None else tuple(rec_no_hw.soft_mask.shape)}",
                )
                # Explicit diagnostic note in reason/status (Rule 4: no silent degraded path).
                reason_lc = rec_no_hw.absence_reason.strip().lower()
                self.assertTrue(
                    len(reason_lc) > 0 and reason_lc != "present",
                    f"[{src_w}x{src_h}] Expected explicit diagnostic note in absence_reason when soft_mask skipped, got '{rec_no_hw.absence_reason}'",
                )
                self.assertTrue(
                    any(tok in reason_lc for tok in ("ambig", "soft", "aspect", "src_hw")),
                    f"[{src_w}x{src_h}] Diagnostic note lacked soft/ambiguous explanation: '{rec_no_hw.absence_reason}'",
                )

                # Positive control on exact same blob WITH src_hw=(src_h, src_w): soft_mask IS decoded cleanly!
                rec_with_hw = load_kfacemask(blob, device=CPU, src_hw=(src_h, src_w))
                self.assertTrue(rec_with_hw.valid, rec_with_hw.absence_reason)
                self.assertIsNotNone(rec_with_hw.soft_mask)
                self.assertEqual(tuple(rec_with_hw.soft_mask.shape), (sh, sw))
                self.assertGreater(float(rec_with_hw.soft_mask.max().item()), 0.85)

    def test_ksoftmask_zero_enforces_exact_payload_bytes_rejects_trailing_and_truncated(self) -> None:
        """FaceMask.h View::Valid() requires bytes == grid.PayloadBytes() even when kSoftMask flag is 0."""
        for src_w, src_h in ((70, 53), (128, 96)):
            cw = math.ceil(src_w / FACE_MASK_CELL_PX)
            ch = math.ceil(src_h / FACE_MASK_CELL_PX)
            sw = math.ceil(src_w / FACE_MASK_SOFT_PX)
            sh = math.ceil(src_h / FACE_MASK_SOFT_PX)
            exact_bytes = FACE_MASK_FIXED_BYTES + cw * ch + sw * sh

            box = [(0.15 * src_w, 0.15 * src_h, 0.80 * src_w, 0.80 * src_h, 0.91)]
            blob = pack_kfacemask_bytes(src_w, src_h, box, detector_ran=True, include_soft=False)
            self.assertEqual(len(blob), exact_bytes)
            # Confirm kSoftMask bit (1 << 1) is 0 in flags byte p[7].
            self.assertEqual(blob[7] & 0x02, 0)

            # Positive control: exact PayloadBytes() loads validly with and without src_hw.
            rec_ok_hw = load_kfacemask(blob, device=CPU, src_hw=(src_h, src_w))
            rec_ok_no = load_kfacemask(blob, device=CPU, src_hw=None)
            self.assertTrue(rec_ok_hw.valid and rec_ok_no.valid)
            self.assertIsNone(rec_ok_hw.soft_mask)
            self.assertGreater(float(rec_ok_hw.confidence.max().item()), 0.85)

            bad_payloads = [
                ("trailing_1B_no_hw", blob + b"\x99", None),
                ("trailing_1B_with_hw", blob + b"\x99", (src_h, src_w)),
                ("trailing_64B_no_hw", blob + (b"\xDE\xAD\xBE\xEF" * 16), None),
                ("trailing_64B_with_hw", blob + (b"\xDE\xAD\xBE\xEF" * 16), (src_h, src_w)),
                ("trunc_1B_no_hw", blob[:-1], None),
                ("trunc_1B_with_hw", blob[:-1], (src_h, src_w)),
                ("missing_zero_soft_plane_no_hw", blob[: FACE_MASK_FIXED_BYTES + cw * ch], None),
                ("missing_zero_soft_plane_with_hw", blob[: FACE_MASK_FIXED_BYTES + cw * ch], (src_h, src_w)),
            ]
            for label, bad_blob, hw_arg in bad_payloads:
                with self.subTest(res=f"{src_w}x{src_h}", corruption=label):
                    rec_bad = load_kfacemask(bad_blob, device=CPU, src_hw=hw_arg)
                    self.assertFalse(
                        rec_bad.valid,
                        f"[{src_w}x{src_h} {label}] Expected invalid record for byte-count mismatch ({len(bad_blob)} vs {exact_bytes})",
                    )
                    self.assertTrue(
                        isinstance(rec_bad.absence_reason, str) and len(rec_bad.absence_reason.strip()) > 0,
                        f"[{src_w}x{src_h} {label}] Missing explicit absence_reason",
                    )


class TestP1Fos3ShutterBlurDefocusAndSubpixelPhase(unittest.TestCase):
    """[P1-FOS3] Optical defocus negative control + sub-pixel phase sweep on estimate_shutter_and_blur_length."""

    def test_optical_defocus_separated_from_directional_motion_blur(self) -> None:
        """Isotropic Gaussian defocus (sigma_opt=3.0 px -> ~10.4 px boxcar equiv) must not inflate shutter tau / L."""
        h, w = 144, 144
        sigma_opt = 3.0  # Var_opt = 9.0 px^2 in every direction -> naive sqrt(12)*3 = 10.39 px!

        # Subcase A: Pure isotropic optical defocus (L_true = 0.0, tau_true = 0.0) moving slowly at 4.0 px/frame.
        for angle_deg in (0.0, 35.0):
            with self.subTest(case="pure_defocus_slow_move", angle_deg=angle_deg):
                theta = math.radians(angle_deg)
                speed = 4.0
                img_defocus = _analytical_2d_card_defocus_and_motion(
                    h, w, motion_angle_rad=theta, sigma_opt_px=sigma_opt, motion_blur_px=0.0
                )
                # Same-input negative control: naive 1D transect across left edge measures ~10.4 px -> tau = 1.0!
                if angle_deg == 0.0:
                    naive_L = _naive_boxcar_width_from_1d_profile(img_defocus[h // 2, : w // 2])
                    naive_tau = min(1.0, naive_L / speed)
                    self.assertGreater(naive_L, 9.5, f"Negative control expected >9.5 px optical spread, got {naive_L}")
                    self.assertAlmostEqual(naive_tau, 1.0, places=4)

                vx, vy = speed * math.cos(theta), speed * math.sin(theta)
                est = estimate_shutter_and_blur_length(img_defocus, (vx, vy), sc=0.5, dt_frames=1.0)
                if est.valid:
                    self.assertLess(
                        est.blur_length_px,
                        1.5,
                        f"[{angle_deg} deg] Pure isotropic defocus inflated blur_length_px={est.blur_length_px:.3f}",
                    )
                    self.assertLess(
                        est.shutter_tau,
                        0.30,
                        f"[{angle_deg} deg] Pure isotropic defocus inflated shutter_tau={est.shutter_tau:.3f}",
                    )
                else:
                    self.assertTrue(len(est.abstain_reason.strip()) > 0)

        # Subcase B: Known small shutter tau_true = 0.20 with strong isotropic optical defocus sigma_opt = 3.0 px
        # (speed = 15.0 px/frame -> L_true = 3.0 px, so Var_motion = 0.75 << Var_opt = 9.0 by 12x!).
        for angle_deg in (0.0, 30.0):
            with self.subTest(case="small_tau_020_under_strong_defocus", angle_deg=angle_deg):
                theta = math.radians(angle_deg)
                speed = 15.0
                tau_true = 0.20
                L_true = tau_true * speed  # 3.0 px
                img_combo = _analytical_2d_card_defocus_and_motion(
                    h, w, motion_angle_rad=theta, sigma_opt_px=sigma_opt, motion_blur_px=L_true
                )
                if angle_deg == 0.0:
                    naive_L_combo = _naive_boxcar_width_from_1d_profile(img_combo[h // 2, : w // 2])
                    naive_tau_combo = min(1.0, naive_L_combo / speed)
                    # Naive 1D estimator gets sqrt(12 * (9.0 + 0.75)) = 10.82 px (tau = 0.72 >> 0.20)!
                    self.assertGreater(naive_L_combo, 10.0)
                    self.assertGreater(naive_tau_combo, 0.65)

                vx, vy = speed * math.cos(theta), speed * math.sin(theta)
                est_combo = estimate_shutter_and_blur_length(img_combo, (vx, vy), sc=0.5, dt_frames=1.0)
                self.assertTrue(est_combo.valid, f"Unexpected abstain on tau=0.20 + defocus: {est_combo.abstain_reason}")
                self.assertLess(
                    est_combo.shutter_tau,
                    0.34,
                    f"[{angle_deg} deg] Optical defocus inflated shutter_tau={est_combo.shutter_tau:.3f} (true=0.20)",
                )
                self.assertLess(
                    est_combo.blur_length_px,
                    5.0,
                    f"[{angle_deg} deg] Optical defocus inflated blur_length_px={est_combo.blur_length_px:.3f} (true=3.0)",
                )

    def test_subpixel_phase_sweep_consistent_accuracy_low_bias_and_std(self) -> None:
        """Sweep phi in {0.0, 0.2, 0.4, 0.6, 0.8} for L_true=6.0, tau=0.5: low phase bias and std < 0.5 px."""
        h, w = 96, 96
        speed = 12.0
        tau_true = 0.50
        L_true = tau_true * speed  # 6.0 px
        phases = (0.0, 0.2, 0.4, 0.6, 0.8)

        # Same-input negative control: integer derivative-support counting jumps from 6 px (phi=0.0) to 7 px (phi>0),
        # yielding phase bias +0.80 px >= 0.50 px and spread 1.00 px >= 0.50 px!
        naive_counts: List[float] = []
        for phi in phases:
            img0 = _boxcar_blurred_edge(
                h,
                w,
                motion_angle_rad=0.0,
                edge_normal_angle_rad=0.0,
                blur_length_px=L_true,
                center_xy=(48.0 + phi, 48.0),
            )
            d = (img0[h // 2, 1:] - img0[h // 2, :-1]).abs()
            naive_counts.append(float((d > 1.0).sum().item()))
        naive_bias = abs(sum(naive_counts) / len(naive_counts) - L_true)
        naive_spread = max(naive_counts) - min(naive_counts)
        self.assertGreaterEqual(naive_bias, 0.50)
        self.assertGreaterEqual(naive_spread, 1.00)

        # Subtest 1: Pure 1D boxcar edge across all 5 sub-pixel phases (0 deg and 35 deg).
        for angle_deg in (0.0, 35.0):
            with self.subTest(fixture="pure_boxcar_1d", angle_deg=angle_deg):
                theta = math.radians(angle_deg)
                nx, ny = math.cos(theta), math.sin(theta)
                vx, vy = speed * nx, speed * ny
                est_lengths: List[float] = []
                est_taus: List[float] = []

                for phi in phases:
                    cx = 48.0 + phi * nx
                    cy = 48.0 + phi * ny
                    img = _boxcar_blurred_edge(
                        h,
                        w,
                        motion_angle_rad=theta,
                        edge_normal_angle_rad=theta,
                        blur_length_px=L_true,
                        center_xy=(cx, cy),
                    )
                    est = estimate_shutter_and_blur_length(img, (vx, vy), sc=0.5, dt_frames=1.0)
                    self.assertTrue(est.valid, f"Abstained at angle={angle_deg}, phi={phi}: {est.abstain_reason}")
                    est_lengths.append(float(est.blur_length_px))
                    est_taus.append(float(est.shutter_tau))

                t_len = torch.tensor(est_lengths, dtype=torch.float64)
                mean_L = float(t_len.mean().item())
                std_L = float(t_len.std(unbiased=False).item())
                spread_L = float((t_len.max() - t_len.min()).item())
                max_abs_err = float((t_len - L_true).abs().max().item())

                self.assertLess(
                    std_L,
                    0.50,
                    f"[{angle_deg} deg] Sub-pixel phase std too large: {std_L:.4f} px across {est_lengths}",
                )
                self.assertLess(
                    spread_L,
                    0.50,
                    f"[{angle_deg} deg] Sub-pixel phase max-min spread too large: {spread_L:.4f} px across {est_lengths}",
                )
                self.assertLess(
                    abs(mean_L - L_true),
                    0.50,
                    f"[{angle_deg} deg] Sub-pixel phase mean bias too large: mean={mean_L:.4f} vs true={L_true} ({est_lengths})",
                )
                self.assertLess(
                    max_abs_err,
                    0.65,
                    f"[{angle_deg} deg] Individual sub-pixel phase error too large: max_err={max_abs_err:.4f} ({est_lengths})",
                )
                for phi, tau_hat in zip(phases, est_taus):
                    self.assertAlmostEqual(
                        tau_hat,
                        tau_true,
                        delta=0.06,
                        msg=f"[{angle_deg} deg, phi={phi}] shutter_tau={tau_hat:.4f} vs {tau_true}",
                    )

        # Subtest 2: 2D card with realistic 1-px camera lens PSF (sigma_opt=1.0 px) + L_true=6.0 px (tau=0.5)
        # swept across sub-pixel offsets phi in {0.0, 0.2, 0.4, 0.6, 0.8}: must stay unbiased (< 0.5 px) & low-std!
        with self.subTest(fixture="2d_card_with_1px_lens_psf", angle_deg=0.0):
            xx, yy = _make_grid_xy(128, 128)
            est_lengths_2d: List[float] = []
            for phi in phases:
                cx = 63.5 + phi
                cy = 63.5
                fx = _defocused_and_motion_blurred_1d_interval(
                    xx - cx, -30.0, +30.0, sigma_opt=1.0, boxcar_len=L_true
                )
                fy = _defocused_and_motion_blurred_1d_interval(
                    yy - cy, -30.0, +30.0, sigma_opt=1.0, boxcar_len=0.0
                )
                img_2d = 20.0 + 200.0 * (fx * fy)
                est2d = estimate_shutter_and_blur_length(img_2d, (speed, 0.0), sc=0.5, dt_frames=1.0)
                self.assertTrue(est2d.valid, f"Abstained on 2D card at phi={phi}: {est2d.abstain_reason}")
                est_lengths_2d.append(float(est2d.blur_length_px))

            t_len2d = torch.tensor(est_lengths_2d, dtype=torch.float64)
            mean_2d = float(t_len2d.mean().item())
            std_2d = float(t_len2d.std(unbiased=False).item())
            self.assertLess(
                std_2d,
                0.50,
                f"2D card sub-pixel phase std too large: {std_2d:.4f} px across {est_lengths_2d}",
            )
            self.assertLess(
                abs(mean_2d - L_true),
                0.50,
                f"2D card sub-pixel phase bias inflated by 1-px lens PSF: mean={mean_2d:.4f} vs {L_true} ({est_lengths_2d})",
            )


class TestP1Fos4CamResidualThinMoverOnTexturedBg(unittest.TestCase):
    """[P1-FOS4] 3x3 patch residual near-fence guard on textured backgrounds with thin 3-4 px moving bars."""

    @staticmethod
    def _make_vertical_mortar_brick_bg(x: torch.Tensor, y: torch.Tensor, h: int, w: int) -> torch.Tensor:
        """Textured brick wall [115..185] with 1-px vertical dark mortar joints (luma=25.0) every 4 columns.

        Why period 4 in x under horizontal camera pan + depth_step_px = 2.0:
          At brick center columns x == 2 (mod 4), a symmetric parallax shift s = 2.0 lands on dark mortar
          x - 2 == 0 (mod 4) in I_prev_warped AND x + 2 == 0 (mod 4) in I_next_warped!
          A naive 1x1 scalar near-fence guard collides with those 1-px vertical mortar lines and falsely
          suppresses a horizontal 3-4 px moving bar (dropping recall to 0.50 << 0.70), whereas a true 3x3
          patch residual sees that a horizontal 3-4 px bar (dark across all 3 columns) does NOT match a 1-px
          vertical mortar line (bright brick in 2 of 3 columns, 3x3 MAE > 55 >> sc)!
        """
        brick = _eval_smooth_texture(x, y, h, w, low=115.0, high=185.0)
        x_round = torch.round(x).to(torch.long)
        mortar = (torch.remainder(x_round, 4) == 0)
        return torch.where(mortar, torch.full_like(brick, 25.0), brick)

    def test_thin_3_to_4px_mover_over_textured_bg_high_recall_zero_far_smear(self) -> None:
        """Thin 3-4 px contrasting bar (+10 px/frame) over textured brick wall: mover_recall > 0.70, far_bg ~ 0."""
        h, w = 76, 112
        xx, yy = _make_grid_xy(h, w)
        pan_dx = 3.0  # horizontal camera pan activates directional near-fence parallax search along x
        x0, x1 = 16, 96
        y_cur = 36
        mv_dy = 10  # thin horizontal foreground bar moves +10 px/frame vertically across textured wall

        cam_to_prev = _make_const_flow(h, w, -pan_dx, 0.0)
        cam_to_next = _make_const_flow(h, w, +pan_dx, 0.0)

        for bar_h, depth_step in ((3, 2.0), (4, 2.0)):
            with self.subTest(bar_width_px=bar_h, depth_step_px=depth_step):
                bg_prev = self._make_vertical_mortar_brick_bg(xx + pan_dx, yy, h, w)
                bg_cur = self._make_vertical_mortar_brick_bg(xx, yy, h, w)
                bg_next = self._make_vertical_mortar_brick_bg(xx - pan_dx, yy, h, w)

                I_prev = bg_prev.clone()
                I_cur = bg_cur.clone()
                I_next = bg_next.clone()

                # Opaque dark contrasting horizontal bar (luma = 24.0, width = 3..4 px) moving +10 px/frame in y
                # (and stationary in x relative to the camera or moving independently of the wall).
                bar_val = 24.0
                p_x0, p_x1 = int(x0 + pan_dx), int(x1 + pan_dx)
                n_x0, n_x1 = int(x0 - pan_dx), int(x1 - pan_dx)
                I_prev[y_cur - mv_dy : y_cur - mv_dy + bar_h, p_x0:p_x1] = bar_val
                I_cur[y_cur : y_cur + bar_h, x0:x1] = bar_val
                I_next[y_cur + mv_dy : y_cur + mv_dy + bar_h, n_x0:n_x1] = bar_val

                mover_gt = torch.zeros((h, w), dtype=torch.bool, device=CPU)
                mover_gt[y_cur : y_cur + bar_h, x0:x1] = True

                # Far static textured background mask (>= 5 px vertically away from current bar, inside valid pan area).
                far_bg = torch.ones((h, w), dtype=torch.bool, device=CPU)
                far_bg[max(0, y_cur - 4) : min(h, y_cur + bar_h + 4), :] = False
                far_bg[:3, :] = False
                far_bg[-3:, :] = False
                far_bg[:, :8] = False
                far_bg[:, -8:] = False

                # Same-input negative control: naive 1x1 symmetric parallax search along x (s in {-2,-1,0,1,2})
                # suffers scalar collision at x == 2 (mod 4) (s=2 hits dark mortar in BOTH prev and next),
                # dropping total recall to 0.50 << 0.70!
                min_sym_1x1 = torch.full((h, w), 1e9, dtype=torch.float32, device=CPU)
                for s_shift in (-2, -1, 0, 1, 2):
                    prev_s = torch.roll(bg_cur, shifts=-s_shift, dims=1)
                    next_s = torch.roll(bg_cur, shifts=+s_shift, dims=1)
                    err_1x1 = torch.maximum((I_cur - prev_s).abs(), (I_cur - next_s).abs())
                    min_sym_1x1 = torch.minimum(min_sym_1x1, err_1x1)
                naive_1x1_recall = float((min_sym_1x1[mover_gt] > 9.0).float().mean().item())
                self.assertLessEqual(
                    naive_1x1_recall,
                    0.55,
                    f"Negative control expected naive 1x1 symmetric guard recall <= 0.55, got {naive_1x1_recall:.3f}",
                )

                out = run_cam_residual(
                    I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=3.0, depth_step_px=depth_step
                )

                mover_recall = float((out.thing_vote[mover_gt] > 0.5).float().mean().item())
                brick_cols = mover_gt & ((bg_cur - bar_val).abs() > 60.0)
                brick_recall = float((out.thing_vote[brick_cols] > 0.5).float().mean().item())
                far_bg_res_mean = float(out.residual_score[far_bg].mean().item())
                far_bg_vote_mean = float(out.thing_vote[far_bg].mean().item())
                far_bg_vote_max = float(out.thing_vote[far_bg].max().item())

                self.assertGreater(
                    mover_recall,
                    0.70,
                    f"[w={bar_h}, depth={depth_step}] Thin mover suppressed on textured bg: recall={mover_recall:.3f} "
                    f"(brick_recall={brick_recall:.3f}, expected > 0.70)",
                )
                self.assertGreater(
                    brick_recall,
                    0.90,
                    f"[w={bar_h}, depth={depth_step}] High-contrast brick pixels falsely suppressed by near-fence guard: {brick_recall:.3f}",
                )
                self.assertLess(
                    far_bg_res_mean,
                    0.05,
                    f"[w={bar_h}, depth={depth_step}] Residual smeared into static textured bg: mean={far_bg_res_mean:.4f}",
                )
                self.assertLess(
                    far_bg_vote_mean,
                    0.02,
                    f"[w={bar_h}, depth={depth_step}] False mover vote on static textured bg: mean={far_bg_vote_mean:.4f}",
                )
                self.assertLess(
                    far_bg_vote_max,
                    0.15,
                    f"[w={bar_h}, depth={depth_step}] False mover spike on static textured bg: max={far_bg_vote_max:.4f}",
                )

    def test_true_near_fence_suppressed_while_fast_thin_mover_preserved_on_panning_textured_bg(self) -> None:
        """On the same panning textured background, depth_step_px=2.2 suppresses a 1.6-px parallax 2-px fence wire
        while preserving a 4-px +10 px/frame fast thin mover (recall > 0.70) and near-zero far background residual."""
        h, w = 80, 116
        xx, yy = _make_grid_xy(h, w)
        pan_dx = 3.0

        # Upper half has smooth textured foliage behind a real 2-px near-parallax vertical wire;
        # lower half has vertical-mortar textured brick behind a fast 4-px horizontal moving bar (+10 px/frame).
        bg_prev = torch.where(
            yy < 40.0,
            _eval_smooth_texture(xx + pan_dx, yy, h, w, low=55.0, high=155.0),
            self._make_vertical_mortar_brick_bg(xx + pan_dx, yy, h, w),
        )
        bg_cur = torch.where(
            yy < 40.0,
            _eval_smooth_texture(xx, yy, h, w, low=55.0, high=155.0),
            self._make_vertical_mortar_brick_bg(xx, yy, h, w),
        )
        bg_next = torch.where(
            yy < 40.0,
            _eval_smooth_texture(xx - pan_dx, yy, h, w, low=55.0, high=155.0),
            self._make_vertical_mortar_brick_bg(xx - pan_dx, yy, h, w),
        )

        def paint_fence_wire(img: torch.Tensor, x_grid: torch.Tensor, x_center: float) -> torch.Tensor:
            alpha_x = torch.clamp(1.5 - (x_grid - x_center).abs(), 0.0, 1.0)
            alpha_y = ((yy >= 6.0) & (yy < 34.0)).to(torch.float32)
            alpha = alpha_x * alpha_y
            return (1.0 - alpha) * img + alpha * 235.0

        par_dx = 1.6  # <= depth_step_px = 2.2 px
        I_prev = paint_fence_wire(bg_prev, xx + pan_dx, 32.0 - par_dx)
        I_cur = paint_fence_wire(bg_cur, xx, 32.0)
        I_next = paint_fence_wire(bg_next, xx - pan_dx, 32.0 + par_dx)

        # Fast 4-px horizontal moving bar (+10 px/frame vertically) in lower half (y=54..58).
        bar_val = 24.0
        I_prev[44:48, 21:101] = bar_val
        I_cur[54:58, 18:98] = bar_val
        I_next[64:68, 15:95] = bar_val

        cam_to_prev = _make_const_flow(h, w, -pan_dx, 0.0)
        cam_to_next = _make_const_flow(h, w, +pan_dx, 0.0)

        fence_core = (yy >= 8.0) & (yy < 32.0) & ((xx - 32.0).abs() <= 0.6)
        mover_gt = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        mover_gt[54:58, 18:98] = True
        far_bg = (
            (xx >= 8.0)
            & (xx < w - 8.0)
            & (yy >= 4.0)
            & (yy < h - 4.0)
            & ~((yy < 36.0) & ((xx - 32.0).abs() < 6.0))
            & ~((yy >= 41.0) & (yy < 71.0))
        )

        # Negative control: with depth_step_px=0.0, the 1.6-px parallax fence wire strongly triggers mover vote!
        out_unguarded = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=3.0, depth_step_px=0.0)
        fence_vote_unguarded = float(out_unguarded.thing_vote[fence_core].mean().item())
        self.assertGreater(
            fence_vote_unguarded,
            0.70,
            f"Negative control failed: unguarded parallax wire did not trigger thing_vote ({fence_vote_unguarded:.3f})",
        )

        # With depth_step_px=2.2: near-fence wire is suppressed, fast thin mover keeps > 0.70 recall, far_bg ~ 0!
        out_guarded = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=3.0, depth_step_px=2.2)
        fence_vote_guarded = float(out_guarded.thing_vote[fence_core].mean().item())
        mover_recall = float((out_guarded.thing_vote[mover_gt] > 0.5).float().mean().item())
        far_bg_res = float(out_guarded.residual_score[far_bg].mean().item())

        self.assertLess(
            fence_vote_guarded,
            fence_vote_unguarded - 0.40,
            f"Near-fence guard failed to suppress 1.6-px parallax wire on textured bg ({fence_vote_guarded:.3f} vs {fence_vote_unguarded:.3f})",
        )
        self.assertGreater(
            mover_recall,
            0.70,
            f"Near-fence guard swallowed 4-px fast mover on textured bg: recall={mover_recall:.3f}",
        )
        self.assertLess(far_bg_res, 0.05, f"Panning textured background residual too high: {far_bg_res:.4f}")


def _collect_storage_ptrs(obj: object, out: Set[int]) -> None:
    if isinstance(obj, torch.Tensor):
        try:
            out.add(int(obj.untyped_storage().data_ptr()))
        except RuntimeError:
            pass
    elif isinstance(obj, (tuple, list)):
        for item in obj:
            _collect_storage_ptrs(item, out)
    elif isinstance(obj, dict):
        for item in obj.values():
            _collect_storage_ptrs(item, out)


def _has_bool_tensor(obj: object) -> bool:
    if isinstance(obj, torch.Tensor):
        return obj.dtype == torch.bool
    if isinstance(obj, (tuple, list)):
        return any(_has_bool_tensor(item) for item in obj)
    if isinstance(obj, dict):
        return any(_has_bool_tensor(item) for item in obj.values())
    return False


class _FreshTensorAllocCounter(TorchFunctionMode):
    """Counts tensor elements allocated (and pairwise IoU mask ops executed) via TorchFunctionMode."""

    _BITWISE_LOGICAL_OPS = frozenset(
        {
            "__and__",
            "__or__",
            "__xor__",
            "bitwise_and",
            "bitwise_or",
            "bitwise_xor",
            "logical_and",
            "logical_or",
            "logical_xor",
        }
    )
    _BOOL_PAIRWISE_OPS = frozenset({"__mul__", "mul", "__add__", "add", "minimum", "maximum"})

    def __init__(self) -> None:
        self.total_elems: int = 0
        self.bool_elems: int = 0
        self.iou_op_elems: int = 0
        self.op_elems: Dict[str, int] = {}

    def __torch_function__(self, func, types, args=(), kwargs=None):
        in_ptrs: Set[int] = set()
        _collect_storage_ptrs(args, in_ptrs)
        if kwargs:
            _collect_storage_ptrs(kwargs, in_ptrs)
        res = func(*args, **(kwargs or {}))
        name = getattr(func, "__name__", str(func))
        is_iou_op = (name in self._BITWISE_LOGICAL_OPS) or (
            name in self._BOOL_PAIRWISE_OPS and (_has_bool_tensor(args) or _has_bool_tensor(kwargs))
        )
        seen_out_ptrs: Set[int] = set()

        def _visit(x: object) -> None:
            if isinstance(x, torch.Tensor):
                n = int(x.numel())
                if is_iou_op:
                    # Count every bitwise/logical/bool-pairwise elementwise evaluation even if `out=` is reused.
                    self.iou_op_elems += n
                try:
                    ptr = int(x.untyped_storage().data_ptr())
                except RuntimeError:
                    ptr = None
                if ptr is not None and (ptr in in_ptrs or ptr in seen_out_ptrs):
                    return
                if ptr is not None:
                    seen_out_ptrs.add(ptr)
                self.total_elems += n
                if x.dtype == torch.bool:
                    self.bool_elems += n
                self.op_elems[name] = self.op_elems.get(name, 0) + n
            elif isinstance(x, (tuple, list)):
                for item in x:
                    _visit(item)

        _visit(res)
        return res


class TestH06ThingIdTrackerScalabilityAndMemory(unittest.TestCase):
    """[H-06] ThingIdTracker.step (thing_labels=None): no pure-Python pixel DFS stall & no O(n_prev*n_cur*H*W) IoU alloc."""

    @staticmethod
    def _assert_exact_component_id_preservation(
        test: unittest.TestCase,
        out0_id_map: torch.Tensor,
        out1_id_map: torch.Tensor,
        boxes_f0: List[Tuple[int, int, int, int]],
        boxes_f1: List[Tuple[int, int, int, int]],
    ) -> None:
        seen_ids: Set[int] = set()
        for idx, ((y0a, x0a, y1a, x1a), (y0b, x0b, y1b, x1b)) in enumerate(zip(boxes_f0, boxes_f1)):
            u0 = torch.unique(out0_id_map[y0a:y1a, x0a:x1a]).tolist()
            u1 = torch.unique(out1_id_map[y0b:y1b, x0b:x1b]).tolist()
            test.assertEqual(len(u0), 1, f"Component {idx} fragmented in frame 0 id_map: {u0}")
            test.assertEqual(len(u1), 1, f"Component {idx} fragmented in frame 1 id_map: {u1}")
            tid0, tid1 = int(u0[0]), int(u1[0])
            test.assertGreater(tid0, 0, f"Component {idx} missing from frame 0 id_map")
            test.assertEqual(tid1, tid0, f"Component {idx} lost/swapped ID across frames: {tid0} -> {tid1}")
            test.assertNotIn(tid0, seen_ids, f"Duplicate ID {tid0} shared across disjoint components")
            seen_ids.add(tid0)

    def test_h06_16_disjoint_moving_components_540x960_bbox_iou_and_id_preservation(self) -> None:
        """540x960 (518,400 px) with 16 disjoint moving 32x32..48x48 components (thing_labels=None):
        16/16 exact ID preservation, < 1.0s/step on CPU, and bbox-cropped IoU allocation << 10*H*W
        (proving zero O(n_prev * n_cur * H * W) full-frame allocations)."""
        H, W = 540, 960
        hw = H * W
        n_comp = 16

        fg0 = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg1 = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        mot0 = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        mot1 = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)

        boxes_f0: List[Tuple[int, int, int, int]] = []
        boxes_f1: List[Tuple[int, int, int, int]] = []
        carried_masks_naive: List[torch.Tensor] = []
        cur_masks_naive: List[torch.Tensor] = []

        for idx in range(n_comp):
            row, col = divmod(idx, 4)
            sz = 32 + (idx % 3) * 8  # 32x32, 40x40, 48x48
            y0 = 24 + row * 128
            x0 = 40 + col * 220
            dx = 6 + (idx % 3) * 2
            dy = 3 + ((idx // 4) % 2) * 2
            y1, x1 = y0 + sz, x0 + sz
            ny0, nx0, ny1, nx1 = y0 + dy, x0 + dx, y1 + dy, x1 + dx

            fg0[y0:y1, x0:x1] = True
            mot0[0, y0:y1, x0:x1] = float(dx)
            mot0[1, y0:y1, x0:x1] = float(dy)

            fg1[ny0:ny1, nx0:nx1] = True
            mot1[0, ny0:ny1, nx0:nx1] = float(dx)
            mot1[1, ny0:ny1, nx0:nx1] = float(dy)

            boxes_f0.append((y0, x0, y1, x1))
            boxes_f1.append((ny0, nx0, ny1, nx1))

            m_c = torch.zeros((H, W), dtype=torch.bool, device=CPU)
            m_c[ny0:ny1, nx0:nx1] = True
            carried_masks_naive.append(m_c)
            cur_masks_naive.append(m_c)

        # Mandatory same-input negative control (Rule 3):
        # Naive full-frame O(n_prev * n_cur) IoU matrix over the exact same 16 x 16 x 540 x 960 masks
        # allocates > 100M elements (actually 16 * 16 * 2 * 518,400 = 265,420,800 bool elements!).
        with _FreshTensorAllocCounter() as naive_ac:
            naive_iou_diag = 0
            for i in range(n_comp):
                cm = carried_masks_naive[i]
                for j in range(n_comp):
                    inter = int((cm & cur_masks_naive[j]).sum().item())
                    union = int((cm | cur_masks_naive[j]).sum().item())
                    if i == j and union > 0 and inter == union:
                        naive_iou_diag += 1
        self.assertEqual(naive_iou_diag, n_comp)
        self.assertGreater(
            naive_ac.iou_op_elems,
            100_000_000,
            f"Negative control failed: naive full-frame 16x16x540x960 IoU allocated only {naive_ac.iou_op_elems:,}",
        )
        self.assertGreater(
            naive_ac.total_elems,
            100_000_000,
            f"Negative control failed: naive total elements only {naive_ac.total_elems:,}",
        )
        del carried_masks_naive, cur_masks_naive

        tracker = ThingIdTracker()
        t0 = time.perf_counter()
        with _FreshTensorAllocCounter() as ac0:
            out0 = tracker.step(0, fg0, mot0, thing_labels=None)
        dt0 = time.perf_counter() - t0

        t1 = time.perf_counter()
        with _FreshTensorAllocCounter() as ac1:
            out1 = tracker.step(1, fg1, mot1, thing_labels=None)
        dt1 = time.perf_counter() - t1

        # 1. Exact 16/16 ID preservation across frames with zero false splits/joins.
        self.assertEqual(len(out0.active_ids), n_comp)
        self.assertEqual(len(out1.active_ids), n_comp)
        self.assertEqual(out1.active_ids, out0.active_ids)
        self.assertEqual(out1.carried_from_prev_count, n_comp)
        self.assertEqual(out1.split_ids, [])
        self.assertEqual(out1.join_ids, [])
        self._assert_exact_component_id_preservation(self, out0.id_map, out1.id_map, boxes_f0, boxes_f1)

        # 2. Bounded tensor allocations via TorchFunctionMode (deterministic structural check first):
        #    IoU bitwise/logical allocations MUST stay << 10 * H * W (5.18M vs naive 265.4M),
        #    and total step(1) allocations MUST NOT scale as O(n_prev * n_cur * H * W) (132.7M..308M).
        self.assertLess(
            ac1.iou_op_elems,
            10 * hw,
            f"[H-06] O(n_prev*n_cur*H*W) IoU mask allocation detected: iou_op_elems={ac1.iou_op_elems:,} "
            f"({ac1.iou_op_elems / hw:.1f} * H*W, limit < 10 * H*W = {10 * hw:,}; "
            f"naive neg-ctrl={naive_ac.iou_op_elems:,}; step0={dt0:.3f}s, step1={dt1:.3f}s)",
        )
        self.assertLess(
            ac1.total_elems,
            128 * hw,
            f"[H-06] Total step(1) tensor allocation scaled quadratically: total_elems={ac1.total_elems:,} "
            f"({ac1.total_elems / hw:.1f} * H*W, limit < 128 * H*W = {128 * hw:,})",
        )
        delta_elems = ac1.total_elems - ac0.total_elems
        self.assertLess(
            delta_elems,
            25 * hw,
            f"[H-06] Incremental step(1)-step(0) matching allocation too large: delta={delta_elems:,} "
            f"({delta_elems / hw:.1f} * H*W, limit < 25 * H*W = {25 * hw:,})",
        )

        # 3. Fast CPU runtime (< 1.0s per step).
        self.assertLess(dt0, 1.0, f"ThingIdTracker.step(0) too slow on 540x960 (16 comps): {dt0:.3f}s")
        self.assertLess(dt1, 1.0, f"ThingIdTracker.step(1) too slow on 540x960 (16 comps): {dt1:.3f}s")

    def test_h06_large_foreground_occupancy_540x960_no_python_pixel_dfs_stall(self) -> None:
        """540x960 frame with ~48.5% foreground occupancy (1 large close-up foreground subject 420x540
        + 15 moving 32x32..48x48 objects = 16 disjoint components, ~251k fg pixels, thing_labels=None):
        pure-Python per-pixel DFS in _extract_components stalls at ~5-6s/step (> 1.0s), whereas
        run-length / vectorized CCL + bbox-cropped IoU completes << 1.0s with 16/16 ID preservation."""
        H, W = 540, 960
        hw = H * W
        n_comp = 16

        fg0 = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg1 = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        mot0 = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        mot1 = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)

        boxes_f0: List[Tuple[int, int, int, int]] = []
        boxes_f1: List[Tuple[int, int, int, int]] = []

        # Large foreground subject (420 x 540 = 226,800 px) shifting (+6, +2).
        fg0[50:470, 20:560] = True
        mot0[0, 50:470, 20:560] = 6.0
        mot0[1, 50:470, 20:560] = 2.0
        fg1[52:472, 26:566] = True
        mot1[0, 52:472, 26:566] = 6.0
        mot1[1, 52:472, 26:566] = 2.0
        boxes_f0.append((50, 20, 470, 560))
        boxes_f1.append((52, 26, 472, 566))

        # 15 disjoint moving 32x32..48x48 objects on the right side (x >= 590).
        for idx in range(15):
            row, col = divmod(idx, 3)
            sz = 32 + (idx % 3) * 8
            y0 = 20 + row * 102
            x0 = 590 + col * 116
            dx, dy = 4, 2
            y1, x1 = y0 + sz, x0 + sz
            ny0, nx0, ny1, nx1 = y0 + dy, x0 + dx, y1 + dy, x1 + dx
            fg0[y0:y1, x0:x1] = True
            mot0[0, y0:y1, x0:x1] = float(dx)
            mot0[1, y0:y1, x0:x1] = float(dy)
            fg1[ny0:ny1, nx0:nx1] = True
            mot1[0, ny0:ny1, nx0:nx1] = float(dx)
            mot1[1, ny0:ny1, nx0:nx1] = float(dy)
            boxes_f0.append((y0, x0, y1, x1))
            boxes_f1.append((ny0, nx0, ny1, nx1))

        # Confirm fixture exercises realistic high foreground pixel occupancy (> 200k fg pixels).
        self.assertGreater(int(fg0.sum().item()), 200_000)

        tracker = ThingIdTracker()
        t0 = time.perf_counter()
        with _FreshTensorAllocCounter() as ac0:
            out0 = tracker.step(0, fg0, mot0, thing_labels=None)
        dt0 = time.perf_counter() - t0

        t1 = time.perf_counter()
        with _FreshTensorAllocCounter() as ac1:
            out1 = tracker.step(1, fg1, mot1, thing_labels=None)
        dt1 = time.perf_counter() - t1

        self.assertEqual(len(out0.active_ids), n_comp)
        self.assertEqual(out1.active_ids, out0.active_ids)
        self.assertEqual(out1.carried_from_prev_count, n_comp)
        self._assert_exact_component_id_preservation(self, out0.id_map, out1.id_map, boxes_f0, boxes_f1)

        # Pure-Python pixel DFS over 251k foreground pixels takes ~5-6s/step; fast CCL + bbox IoU takes < 0.2s.
        self.assertLess(
            dt0,
            1.0,
            f"[H-06] Pure-Python pixel DFS stall in step(0) on 251k fg pixels: {dt0:.3f}s (limit < 1.0s)",
        )
        self.assertLess(
            dt1,
            1.0,
            f"[H-06] Pure-Python pixel DFS / full-frame IoU stall in step(1) on 251k fg pixels: {dt1:.3f}s (limit < 1.0s)",
        )
        self.assertLess(
            ac1.iou_op_elems,
            10 * hw,
            f"[H-06] IoU mask allocation exceeded bound on large-fg fixture: {ac1.iou_op_elems:,} "
            f"({ac1.iou_op_elems / hw:.1f} * H*W, limit < 10 * H*W)",
        )
        self.assertLess(
            ac1.total_elems - ac0.total_elems,
            25 * hw,
            f"[H-06] Incremental step(1)-step(0) allocation too large on large-fg fixture: "
            f"{ac1.total_elems - ac0.total_elems:,} (limit < 25 * H*W)",
        )


if __name__ == "__main__":
    unittest.main()
