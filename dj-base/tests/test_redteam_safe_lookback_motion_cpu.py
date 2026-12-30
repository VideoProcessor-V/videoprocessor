"""test_redteam_safe_lookback_motion_cpu.py: Cross-model independent Red Team adversarial CPU tests
for Upstream Station 4 Motion Cliffs & Safeguarded Lookback Remediation (`dj-base`).

CPU ONLY: forces CUDA_VISIBLE_DEVICES="-1" and torch.device("cpu").
Run with:
    D:\\hfr\\venv\\Scripts\\python.exe -I -B -m unittest tests/test_redteam_safe_lookback_motion_cpu.py -v
"""
from __future__ import annotations

import ast
import glob
import math
import os
import re
import sys
import unittest
from pathlib import Path
from typing import Dict, List, Tuple
from unittest import mock

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

DJ_ROOT = str(Path(__file__).resolve().parent.parent)
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

import numpy as np
import torch

from contracts import FrameCutState, FrameThingMotion
import ops
import settings
from stations import safe_lookback_motion as slm
from stations import station4_thing_motion as st4

CPU = torch.device("cpu")

_EXT_FIXTURES_ROOT = os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", "").strip() or os.path.dirname(DJ_ROOT)
JOCKEY_PATH = os.path.join(_EXT_FIXTURES_ROOT, "soft", "owner", "maps", "v5", "Jockey_593_0.pt")
B21_DIR = os.path.join(_EXT_FIXTURES_ROOT, "soft", "stock", "own_film", "fields")


# ---------------------------------------------------------------------------
# Independent (non-oracle) measurement helpers
# ---------------------------------------------------------------------------
def _independent_fp_residual(
    m: torch.Tensor, x: torch.Tensor, y: torch.Tensor, t: float, grid: ops.Grid
) -> torch.Tensor:
    """Compute exact fixed-point residual hypot(p - (Xh - t * bil(m, p))) directly from ops.bil."""
    v = ops.bil(m, x, y)
    rx = x - (grid.Xh - t * v[0])
    ry = y - (grid.Yh - t * v[1])
    return torch.hypot(rx, ry)


def _independent_max_grad_norm(m: torch.Tensor, mask: torch.Tensor | None = None) -> float:
    """Compute max finite-difference Jacobian Frobenius/step magnitude without trusting module diag."""
    dx = (m[:, :, 1:] - m[:, :, :-1]).norm(dim=0)
    dy = (m[:, 1:, :] - m[:, :-1, :]).norm(dim=0)
    if mask is not None:
        mx = mask[:, 1:] & mask[:, :-1]
        my = mask[1:, :] & mask[:-1, :]
        vals: List[torch.Tensor] = []
        if mx.any():
            vals.append(dx[mx])
        if my.any():
            vals.append(dy[my])
        if not vals:
            return 0.0
        return float(torch.cat(vals).max().item())
    return float(max(dx.max().item(), dy.max().item()))


def _independent_cliff_count(
    m: torch.Tensor, t_ref: float = 0.5, mask: torch.Tensor | None = None
) -> int:
    """Count half-res pixels where discrete step |dv/dx| or |dv/dy| violates contraction bound 13/(7|t|)."""
    hi = 13.0 / (7.0 * abs(t_ref))
    dx = (m[:, :, 1:] - m[:, :, :-1]).norm(dim=0)
    dy = (m[:, 1:, :] - m[:, :-1, :]).norm(dim=0)
    hit = torch.zeros(m.shape[-2:], dtype=torch.bool, device=m.device)
    hit[:, 1:] |= dx > hi
    hit[:, :-1] |= dx > hi
    hit[1:, :] |= dy > hi
    hit[:-1, :] |= dy > hi
    if mask is not None:
        hit &= mask
    return int(hit.sum().item())


def _make_affine_field(
    A: torch.Tensor,
    v0: torch.Tensor,
    x: torch.Tensor,
    y: torch.Tensor,
    cx: float,
    cy: float,
) -> torch.Tensor:
    dx = x - cx
    dy = y - cy
    return torch.stack(
        [
            v0[0] + A[0, 0] * dx + A[0, 1] * dy,
            v0[1] + A[1, 0] * dx + A[1, 1] * dy,
        ],
        dim=0,
    )


def _analytic_affine_inverse(
    A: torch.Tensor,
    v0: torch.Tensor,
    x_q: torch.Tensor,
    y_q: torch.Tensor,
    cx: float,
    cy: float,
    t: float,
) -> Tuple[torch.Tensor, torch.Tensor]:
    M_inv = torch.linalg.inv(torch.eye(2, dtype=A.dtype, device=A.device) + t * A)
    rhs = torch.stack([(x_q - cx) - t * v0[0], (y_q - cy) - t * v0[1]], dim=0)
    p_star = torch.tensordot(M_inv, rhs, dims=([1], [0]))
    return p_star[0] + cx, p_star[1] + cy


def _make_positive_cliff_field(
    H: int, W: int, slope: float = 25.25, v_lim: float = 65.0, x_center: float = 64.25
) -> torch.Tensor:
    """Build a synthetic steep positive ramp crossing 0 at exact full-res pixel center x_center.

    At slope=+25.25, t=0.5, G'(x) = 0.3 - 0.7*0.5*25.25 = -8.5375, so a 1e-4 FP32 perturbation
    is amplified by |-8.5375|^5 ~ 4.5e4 in 5 iterations of unprotected ops.back().
    """
    xs = torch.arange(W, dtype=torch.float32, device=CPU) + 0.5
    v_raw = ((xs - x_center) * slope).clamp(-v_lim, v_lim)
    i0 = int(math.floor(x_center - 0.5))
    w1 = (x_center - 0.5) - i0
    val_at_center = (1.0 - w1) * v_raw[i0] + w1 * v_raw[i0 + 1]
    vx = (v_raw - val_at_center - 5e-5).clamp(-v_lim, v_lim)
    m = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
    m[0] = vx[None, :].expand(H, W)
    return m


def _make_synthetic_cut_state(
    H: int,
    W: int,
    va: torch.Tensor,
    vb: torch.Tensor,
    fg: torch.Tensor,
    tr: torch.Tensor | None = None,
    e: torch.Tensor | None = None,
    d: torch.Tensor | None = None,
    T: torch.Tensor | None = None,
    sc: float = 10.0,
) -> FrameCutState:
    """Build a valid CPU FrameCutState matching contracts.py for Station 4 entrypoints."""
    HC, WC = H // 4, W // 4
    zeros_hw = torch.zeros((H, W), dtype=torch.float32, device=CPU)
    ones_hw = torch.ones((H, W), dtype=torch.float32, device=CPU)
    false_hw = torch.zeros((H, W), dtype=torch.bool, device=CPU)
    zeros_2hw = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
    if tr is None:
        tr = ones_hw * 2.0
    if e is None:
        e = zeros_hw
    if d is None:
        d = ones_hw * 100.0
    if T is None:
        T = ones_hw * 10.0
    fg4 = ops.u2(fg)
    owner = ops.OwnerData(
        va=va,
        vb=vb,
        trust=tr,
        S4=torch.zeros((2 * H, 2 * W), dtype=torch.int32, device=CPU),
        D=torch.zeros((1, 1, HC, WC), dtype=torch.float32, device=CPU),
        a=torch.zeros((1, 2, HC, WC), dtype=torch.float32, device=CPU),
        b=torch.zeros((1, 2, HC, WC), dtype=torch.float32, device=CPU),
        n=1,
        bad4=None,
        s=sc,
        q=torch.zeros((HC, WC), dtype=torch.float32, device=CPU),
        wa=torch.zeros((2, HC, WC), dtype=torch.float32, device=CPU),
        wb=torch.zeros((2, HC, WC), dtype=torch.float32, device=CPU),
    )
    return FrameCutState(
        frame_idx=0,
        owner_map=owner,
        fg=fg,
        fg4_pre_pull=fg4,
        zone=false_hw,
        un=false_hw,
        bar=false_hw,
        barp=0.0,
        wa=zeros_2hw,
        wb=zeros_2hw,
        sc=sc,
        unk=false_hw,
        mats=(d.half(), T.half(), e.half(), tr.half(), va, vb),
        low="",
    )


# ---------------------------------------------------------------------------
# Test 1: RED -> GREEN on synthetic 25 px/px crossing-thing motion cliffs
# ---------------------------------------------------------------------------
class Test1SyntheticMotionCliffsRedGreen(unittest.TestCase):
    def setUp(self) -> None:
        self.H = 64
        self.W = 128
        self.grid = ops.get_grid(self.H, self.W, CPU)
        self.x_center = 64.25  # exact Xh at full-res column 128
        # Crisp 200-code/px full-res vertical luma step edge at column 128
        self.img = torch.where(
            self.grid.X4 < 128,
            torch.full((2 * self.H, 2 * self.W), 20.0, dtype=torch.float32, device=CPU),
            torch.full((2 * self.H, 2 * self.W), 220.0, dtype=torch.float32, device=CPU),
        )

    def test_constants_match_contract(self) -> None:
        self.assertAlmostEqual(slm.BACK_RELAX_KEEP, 0.3, places=12)
        self.assertAlmostEqual(slm.BACK_RELAX_ALPHA, 0.7, places=12)
        self.assertAlmostEqual(slm.UNCONVERGED_RES_PX, 0.5, places=12)

    def test_red_green_positive_cliff_residual_and_perturbation_sensitivity(self) -> None:
        """Unprotected ops.back diverges (>30 px, >50 codes under 1e-4); safe_back_lookback collapses both."""
        for slope in (25.25, 21.2):
            with self.subTest(slope=slope):
                m_raw = _make_positive_cliff_field(self.H, self.W, slope=slope, v_lim=65.0, x_center=self.x_center)
                m_pert = m_raw.clone()
                m_pert[0] += 1e-4

                # --- IN-TEST NEGATIVE CONTROL (exact same input!) ---
                x_bad0, y_bad0 = ops.back(m_raw, 0.5, self.grid)
                x_bad1, y_bad1 = ops.back(m_pert, 0.5, self.grid)
                res_bad = _independent_fp_residual(m_raw, x_bad0, y_bad0, 0.5, self.grid)
                max_res_bad = float(res_bad.max().item())
                luma_bad0 = ops.bil(self.img[None], 2.0 * x_bad0, 2.0 * y_bad0)[0]
                luma_bad1 = ops.bil(self.img[None], 2.0 * x_bad1, 2.0 * y_bad1)[0]
                luma_diff_bad = float((luma_bad1 - luma_bad0).abs().max().item())
                self.assertGreater(
                    max_res_bad,
                    30.0,
                    f"Negative control failed: unprotected ops.back max_fp_res_px={max_res_bad:.3f} must exceed 30 px",
                )
                self.assertGreater(
                    luma_diff_bad,
                    50.0,
                    f"Negative control failed: unprotected ops.back 1e-4 perturbation error={luma_diff_bad:.3f} "
                    f"codes must exceed 50 codes",
                )

                # --- PROTECTED PATH (exact same input!) ---
                x_ok0, y_ok0, diag0 = slm.safe_back_lookback(m_raw, 0.5, self.grid)
                x_ok1, y_ok1, _ = slm.safe_back_lookback(m_pert, 0.5, self.grid)
                res_ok = _independent_fp_residual(m_raw, x_ok0, y_ok0, 0.5, self.grid)
                max_res_ok = float(res_ok.max().item())
                luma_ok0 = ops.bil(self.img[None], 2.0 * x_ok0, 2.0 * y_ok0)[0]
                luma_ok1 = ops.bil(self.img[None], 2.0 * x_ok1, 2.0 * y_ok1)[0]
                luma_diff_ok = float((luma_ok1 - luma_ok0).abs().max().item())

                self.assertLess(max_res_ok, 0.5, f"safe_back_lookback max_fp_res_px={max_res_ok:.4f} >= 0.5")
                self.assertLess(diag0["max_fp_res_px"], 0.5)
                self.assertAlmostEqual(diag0["max_fp_res_px"], max_res_ok, delta=0.05)
                self.assertLess(
                    luma_diff_ok,
                    0.25,
                    f"safe_back_lookback 1e-4 perturbation error={luma_diff_ok:.4f} codes >= 0.25",
                )
                self.assertIn(diag0["card_form"], settings.VALID_CARD_FORMS)
                self.assertGreater(diag0["card_ms_est"], 0.0)
                self.assertTrue(math.isfinite(diag0["card_ms_est"]))
                self.assertIsInstance(diag0.get("card_ms_basis"), str)
                self.assertTrue(diag0["card_ms_basis"].strip())
                for k in ("exact_newton_pct", "lm_pct", "iter_nonfinite_pct"):
                    self.assertIn(k, diag0, f"Missing diag key {k!r}")
                    self.assertTrue(math.isfinite(diag0[k]))
                    self.assertGreaterEqual(diag0[k], 0.0)

    def test_paste_b_zero_visibility_flicker_and_single_safe_back_call(self) -> None:
        """PasteB binary visibility (out_q | hid_q) flickers under ops.back but is invariant under safe_paste_b_lookback."""
        mb_raw = _make_positive_cliff_field(self.H, self.W, slope=25.25, v_lim=65.0, x_center=self.x_center)
        mb_pert = mb_raw.clone()
        mb_pert[0] += 1e-4
        # Place occluder fg4_P boundary at x4=129 (x=64.5) so ops.back flip (63.34 <-> 65.16) flips hid_q
        fg4_P = torch.zeros((2 * self.H, 2 * self.W), dtype=torch.bool, device=CPU)
        fg4_P[:, 129:] = True

        # --- IN-TEST NEGATIVE CONTROL: unprotected station6 PasteB math ---
        def _raw_paste_b_vis(mb: torch.Tensor) -> torch.Tensor:
            xo, yo = ops.back(mb, 0.5, self.grid)
            vq = ops.bil(mb, xo, yo)
            xa, ya = xo + vq[0], yo + vq[1]
            out_q = (xa < 1) | (xa > self.W - 1) | (ya < 1) | (ya > self.H - 1)
            hid_q = ops.rd4(fg4_P.long(), (2 * xa).long(), (2 * ya).long()) > 0
            return out_q | hid_q

        vis_bad0 = _raw_paste_b_vis(mb_raw)
        vis_bad1 = _raw_paste_b_vis(mb_pert)
        flicker_bad = int((vis_bad0 != vis_bad1).sum().item())
        self.assertGreater(
            flicker_bad,
            0,
            "Negative control failed: unprotected PasteB visibility did not flicker under 1e-4 perturbation",
        )

        # --- PROTECTED PATH: safe_paste_b_lookback calls safe_back_lookback exactly once ---
        with mock.patch.object(slm, "safe_back_lookback", wraps=slm.safe_back_lookback) as spy:
            xo0, yo0, out0, hid0, diag0 = slm.safe_paste_b_lookback(mb_raw, 0.5, fg4_P, self.grid)
            self.assertEqual(
                spy.call_count,
                1,
                f"safe_paste_b_lookback must call safe_back_lookback exactly once, got {spy.call_count}",
            )
        xo1, yo1, out1, hid1, _ = slm.safe_paste_b_lookback(mb_pert, 0.5, fg4_P, self.grid)
        vis_ok0 = out0 | hid0
        vis_ok1 = out1 | hid1
        flicker_ok = int((vis_ok0 != vis_ok1).sum().item())
        self.assertEqual(flicker_ok, 0, f"safe_paste_b_lookback had {flicker_ok} visibility flicker pixels")
        self.assertLess(_independent_fp_residual(mb_raw, xo0, yo0, 0.5, self.grid).max().item(), 0.5)
        self.assertIn(diag0["card_form"], settings.VALID_CARD_FORMS)
        self.assertGreater(diag0["card_ms_est"], 0.0)
        self.assertTrue(math.isfinite(diag0["card_ms_est"]))
        self.assertEqual(diag0["paste_b_nonfinite_pct"], 0.0)
        self.assertIsInstance(diag0.get("card_ms_basis"), str)
        self.assertTrue(diag0["card_ms_basis"].strip())

    def test_paste_b_exact_ground_truth_nan_tb_and_precomputed_xy(self) -> None:
        """Verify safe_paste_b_lookback exact ground truth (out0 & hid0), NaN fail-closed, t_b!=0.5, precomputed_xy."""
        H, W = self.H, self.W
        fg4_P = torch.zeros((2 * H, 2 * W), dtype=torch.bool, device=CPU)
        # Rectangular occluder strictly inside frame so visible, hidden, and outside all exist
        fg4_P[20:80, 60:140] = True

        def _exact_paste_b_gt(vx: float, vy: float, t_b: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
            xo = self.grid.Xh - t_b * vx
            yo = self.grid.Yh - t_b * vy
            xa = xo + vx
            ya = yo + vy
            out_gt = (xa < 1.0) | (xa > W - 1.0) | (ya < 1.0) | (ya > H - 1.0)
            xi4 = (2.0 * xa).long().clamp(0, 2 * W - 1)
            yi4 = (2.0 * ya).long().clamp(0, 2 * H - 1)
            hid_gt = fg4_P[yi4, xi4] & (~out_gt)
            return xo, yo, out_gt, hid_gt

        # (A) Exact ground truth at t_b = 0.5 with both out0 and hid0 non-empty
        mb = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        mb[0].fill_(12.0)
        mb[1].fill_(-4.0)
        xo_gt, yo_gt, out_gt, hid_gt = _exact_paste_b_gt(12.0, -4.0, 0.5)
        self.assertTrue(out_gt.any(), "Fixture must include outside pixels")
        self.assertTrue(hid_gt.any(), "Fixture must include hidden pixels")
        self.assertTrue((~out_gt & ~hid_gt).any(), "Fixture must include visible pixels")

        xo0, yo0, out0, hid0, diag0 = slm.safe_paste_b_lookback(mb, 0.5, fg4_P, self.grid)
        self.assertTrue(torch.allclose(xo0, xo_gt, atol=1e-5))
        self.assertTrue(torch.allclose(yo0, yo_gt, atol=1e-5))
        self.assertTrue(torch.equal(out0, out_gt))
        self.assertTrue(torch.equal(hid0, hid_gt))
        self.assertEqual(diag0["paste_b_nonfinite_pct"], 0.0)

        # (B) Fail-CLOSED on NaN / +Inf / -Inf (out_q == True, hid_q == False, paste_b_nonfinite_pct > 0)
        mb_bad = mb.clone()
        mb_bad[0, 10, 10] = float("nan")
        mb_bad[1, 12, 16] = float("inf")
        mb_bad[0, 14, 20] = float("-inf")
        _, _, out_b, hid_b, diag_b = slm.safe_paste_b_lookback(mb_bad, 0.5, fg4_P, self.grid)
        self.assertGreater(diag_b["paste_b_nonfinite_pct"], 0.0)
        for r, c in ((10, 10), (12, 16), (14, 20)):
            # Covering pixels whose lookback maps into the corrupted half-res cell must fail closed
            self.assertTrue(out_b[2 * r : 2 * r + 2, 2 * c : 2 * c + 2].all(), f"Cell ({r},{c}) did not fail closed out_q=True")
            self.assertFalse(hid_b[2 * r : 2 * r + 2, 2 * c : 2 * c + 2].any(), f"Cell ({r},{c}) did not fail closed hid_q=False")
        # Distant untainted corner still matches exact ground truth
        self.assertTrue(torch.equal(out_b[-16:, -16:], out_gt[-16:, -16:]))
        self.assertTrue(torch.equal(hid_b[-16:, -16:], hid_gt[-16:, -16:]))

        # (C) Border-touching fg4_P: out_q and hid_q MUST stay disjoint and match ground truth
        fg4_border = fg4_P.clone()
        fg4_border[:, :6] = True
        fg4_border[:6, :] = True
        _, _, out_br, hid_br, _ = slm.safe_paste_b_lookback(mb, 0.5, fg4_border, self.grid)
        self.assertFalse((out_br & hid_br).any(), "out_q and hid_q must be disjoint on border-touching fg4_P")
        xi4_br = (2.0 * (xo_gt + 12.0)).long().clamp(0, 2 * W - 1)
        yi4_br = (2.0 * (yo_gt - 4.0)).long().clamp(0, 2 * H - 1)
        hid_br_gt = fg4_border[yi4_br, xi4_br] & (~out_gt)
        self.assertTrue(torch.equal(hid_br, hid_br_gt))

        # (D) t_b != 0.5 (0.25 and 0.75)
        for t_b in (0.25, 0.75):
            with self.subTest(t_b=t_b):
                xo_t_gt, yo_t_gt, out_t_gt, hid_t_gt = _exact_paste_b_gt(16.0, 6.0, t_b)
                self.assertTrue(out_t_gt.any())
                self.assertTrue(hid_t_gt.any())
                mb_t = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
                mb_t[0].fill_(16.0)
                mb_t[1].fill_(6.0)
                xo_t, yo_t, out_t, hid_t, diag_t = slm.safe_paste_b_lookback(mb_t, t_b, fg4_P, self.grid)
                self.assertTrue(torch.allclose(xo_t, xo_t_gt, atol=1e-5))
                self.assertTrue(torch.allclose(yo_t, yo_t_gt, atol=1e-5))
                self.assertTrue(torch.equal(out_t, out_t_gt))
                self.assertTrue(torch.equal(hid_t, hid_t_gt))
                self.assertEqual(diag_t["paste_b_nonfinite_pct"], 0.0)

        # (D) precomputed_xy skips safe_back_lookback completely (call_count == 0)
        with mock.patch.object(slm, "safe_back_lookback", wraps=slm.safe_back_lookback) as spy:
            xo_p, yo_p, out_p, hid_p, diag_p = slm.safe_paste_b_lookback(
                mb, 0.5, fg4_P, self.grid, precomputed_xy=(xo0, yo0)
            )
            self.assertEqual(spy.call_count, 0, f"precomputed_xy must skip safe_back_lookback, got {spy.call_count}")
        self.assertTrue(torch.equal(xo_p, xo0))
        self.assertTrue(torch.equal(yo_p, yo0))
        self.assertTrue(torch.equal(out_p, out0))
        self.assertTrue(torch.equal(hid_p, hid0))
        self.assertIn("paste_b_nonfinite_pct", diag_p)

    def test_crossing_things_negative_ramp_and_no_cross_thing_bleed(self) -> None:
        """Two adjacent crossing things (Delta-v=130 px, steep negative ramp dvx/dx=-25.25).

        Proves:
        - Unprotected ops.blur/ops.fill & station4 baseline produce severe cliffs / cross-thing blend.
        - clean_thing_motion_field + apply_clean_thing_motion_from_cut strictly reduce cliff_pixels & max_jacobian,
          preserve interior velocities without cross-thing blending, and avoid pyramid averaging outside fg.
        - safe_back_lookback on cleaned field achieves max_fp_res_px < 0.5 & perturbation error < 0.25 codes.
        """
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        # Two adjacent foreground regions (left thing moving +65, right thing moving -65; Delta-v = 130)
        fg[12:52, 24:104] = True
        left_fg = fg & (self.grid.X < 64.0)
        right_fg = fg & (self.grid.X >= 64.0)
        left_interior = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        left_interior[18:46, 28:54] = True
        right_interior = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        right_interior[18:46, 74:100] = True
        # Close seam blind gap: check plateau right up to the ramp boundary (~2.5 px from seam x=64.0)
        left_near_seam = fg & (self.grid.X >= 54.0) & (self.grid.X <= 61.5)
        right_near_seam = fg & (self.grid.X >= 66.5) & (self.grid.X <= 74.0)

        va = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        # Left thing +65, right thing -65, with a steep negative ramp (slope = -25.25) across the boundary
        xs = torch.arange(W, dtype=torch.float32, device=CPU) + 0.5
        vx_ramp = ((64.0 - xs) * 25.25).clamp(-65.0, 65.0)
        va[0] = vx_ramp[None, :].expand(H, W)
        vb = -va.clone()

        # Verify raw scene actually has a severe -25.25 px/px cliff
        raw_cliffs = _independent_cliff_count(va, t_ref=0.5, mask=fg)
        raw_max_j = _independent_max_grad_norm(va, mask=fg)
        self.assertGreater(raw_cliffs, 0)
        self.assertGreater(raw_max_j, 20.0)

        # --- IN-TEST NEGATIVE CONTROL: unprotected ops.fill averages +65 and -65 to ~0 outside fg ---
        naive_fill = ops.fill(va, fg.float(), 1e-3)
        outside = ~fg
        outside_avg_bad = int((naive_fill[0][outside].abs() < 20.0).sum().item())
        self.assertGreater(
            outside_avg_bad,
            100,
            "Negative control failed: unprotected ops.fill did not average opposing velocities outside fg",
        )

        # --- IN-TEST NEGATIVE CONTROL: unprotected Station 4 baseline ---
        o = dict(ops.PLAIN_D0)
        cut = _make_synthetic_cut_state(H, W, va, vb, fg, sc=10.0)
        switches = {"thing_outlier_rule": True, "bg_no_vote_in_thing": True, "thing_stiff_referee": True}
        I_frame = torch.zeros((3, H, W), dtype=torch.float32, device=CPU)
        base_tm = st4._compute_thing_motion_l12(cut, I_frame, None, None, switches, self.grid, CPU, o)
        base_cliffs = _independent_cliff_count(base_tm.ma, t_ref=0.5, mask=fg)
        base_max_j = _independent_max_grad_norm(base_tm.ma, mask=fg)
        self.assertGreater(
            base_cliffs,
            0,
            "Negative control failed: unprotected Station 4 left zero cliff pixels on crossing things",
        )
        # Check unprotected Station 4 cross-thing bleeding in the border strip inside left/right
        base_left_err = float((base_tm.ma[0][left_interior] - 65.0).abs().max().item())
        base_right_err = float((base_tm.ma[0][right_interior] + 65.0).abs().max().item())

        # --- PROTECTED PATH 1: clean_thing_motion_field ---
        ma_clean, mb_clean, diag_pair = slm.clean_thing_motion_field(va, vb, fg, o=o, t_ref=0.5)
        self.assertTrue(torch.isfinite(ma_clean).all(), "ma_clean contains NaN/Inf")
        self.assertTrue(torch.isfinite(mb_clean).all(), "mb_clean contains NaN/Inf")

        # Note (Mean Value Theorem): preserving left=+65 and right=-65 across a razor-sharp 1-px physical
        # seam mathematically requires |dv/dx| >= |+65 - (-65)| / 2 = 65 > 25.25 right on the seam pixel.
        # Therefore the true non-contradictory physical invariants are:
        #   (1) total cliff pixel count drops strictly (wide artificial ramp collapses to the 1-px seam),
        #   (2) interior max Jacobian strictly inside each thing is flat (< 1.0 px/px),
        #   (3) zero cross-thing bleed in either interior (< 5 px) and zero pyramid avg far outside fg.
        clean_cliffs = _independent_cliff_count(ma_clean, t_ref=0.5, mask=fg)
        left_int_max_j = _independent_max_grad_norm(ma_clean, mask=left_interior)
        right_int_max_j = _independent_max_grad_norm(ma_clean, mask=right_interior)
        self.assertLess(
            clean_cliffs,
            raw_cliffs,
            f"clean_thing_motion_field failed to drop cliff pixels ({clean_cliffs} vs raw {raw_cliffs})",
        )
        self.assertLess(
            clean_cliffs,
            base_cliffs,
            f"clean_thing_motion_field did not beat unprotected Station 4 cliffs ({clean_cliffs} vs base {base_cliffs})",
        )
        self.assertLess(
            left_int_max_j,
            1.0,
            f"Left interior retained steep gradient: max_j={left_int_max_j:.3f} >= 1.0",
        )
        self.assertLess(
            right_int_max_j,
            1.0,
            f"Right interior retained steep gradient: max_j={right_int_max_j:.3f} >= 1.0",
        )
        # Zero cross-thing velocity blending inside either thing's interior
        left_err = float((ma_clean[0][left_interior] - 65.0).abs().max().item())
        right_err = float((ma_clean[0][right_interior] + 65.0).abs().max().item())
        self.assertLess(
            left_err,
            5.0,
            f"Cross-thing bleed into left interior: max |vx-65|={left_err:.2f} (baseline {base_left_err:.2f})",
        )
        self.assertLess(
            right_err,
            5.0,
            f"Cross-thing bleed into right interior: max |vx+65|={right_err:.2f} (baseline {base_right_err:.2f})",
        )
        # Check right up to the ramp boundary (closing the 20-px seam blind gap)
        self.assertLess(
            float((ma_clean[0][left_near_seam] - 65.0).abs().max().item()),
            5.0,
            "Cross-thing bleed near left seam boundary",
        )
        self.assertLess(
            float((ma_clean[0][right_near_seam] + 65.0).abs().max().item()),
            5.0,
            "Cross-thing bleed near right seam boundary",
        )
        # Verify mb_clean (not only ma_clean!) also satisfies cliff drop and no-bleed invariants
        raw_cliffs_b = _independent_cliff_count(vb, t_ref=0.5, mask=fg)
        clean_cliffs_b = _independent_cliff_count(mb_clean, t_ref=0.5, mask=fg)
        self.assertLess(clean_cliffs_b, raw_cliffs_b)
        self.assertLess(float((mb_clean[0][left_interior] + 65.0).abs().max().item()), 5.0)
        self.assertLess(float((mb_clean[0][right_interior] - 65.0).abs().max().item()), 5.0)
        self.assertLess(float((mb_clean[0][left_near_seam] + 65.0).abs().max().item()), 5.0)
        self.assertLess(float((mb_clean[0][right_near_seam] - 65.0).abs().max().item()), 5.0)
        # Zero cross-thing pyramid average outside fg (pixels far outside stay near +65 or -65, NOT ~0)
        far_left_out = outside & (self.grid.X < 18.0)
        far_right_out = outside & (self.grid.X > 110.0)
        self.assertEqual(
            int((ma_clean[0][far_left_out].abs() < 40.0).sum().item()),
            0,
            "Cleaned field averaged opposing velocities into far-left outside region",
        )
        self.assertEqual(
            int((ma_clean[0][far_right_out].abs() < 40.0).sum().item()),
            0,
            "Cleaned field averaged opposing velocities into far-right outside region",
        )
        # Downstream safe_back_lookback on cleaned field is rock-solid
        xc0, yc0, lb_diag = slm.safe_back_lookback(ma_clean, 0.5, self.grid)
        self.assertLess(lb_diag["max_fp_res_px"], 0.5)
        self.assertLess(_independent_fp_residual(ma_clean, xc0, yc0, 0.5, self.grid).max().item(), 0.5)
        ma_clean_p = ma_clean.clone()
        ma_clean_p[0] += 1e-4
        xc1, yc1, _ = slm.safe_back_lookback(ma_clean_p, 0.5, self.grid)
        lc0 = ops.bil(self.img[None], 2.0 * xc0, 2.0 * yc0)[0]
        lc1 = ops.bil(self.img[None], 2.0 * xc1, 2.0 * yc1)[0]
        self.assertLess(float((lc1 - lc0).abs().max().item()), 0.25)

        # --- PROTECTED PATH 2: apply_clean_thing_motion_from_cut ---
        ma_cut, mb_cut, st_models, thrown_pct, diag_cut = slm.apply_clean_thing_motion_from_cut(
            cut, I_frame, None, None, switches, self.grid, CPU, o
        )
        self.assertTrue(torch.isfinite(ma_cut).all())
        self.assertTrue(torch.isfinite(mb_cut).all())
        self.assertIsInstance(st_models, list)
        self.assertGreaterEqual(thrown_pct, 0.0)
        self.assertLessEqual(thrown_pct, 100.0)
        cut_cliffs = _independent_cliff_count(ma_cut, t_ref=0.5, mask=fg)
        cut_left_j = _independent_max_grad_norm(ma_cut, mask=left_interior)
        cut_right_j = _independent_max_grad_norm(ma_cut, mask=right_interior)
        self.assertLess(cut_cliffs, raw_cliffs)
        self.assertLess(cut_cliffs, base_cliffs)
        self.assertLess(cut_left_j, 1.0)
        self.assertLess(cut_right_j, 1.0)
        self.assertLess(float((ma_cut[0][left_interior] - 65.0).abs().max().item()), 5.0)
        self.assertLess(float((ma_cut[0][right_interior] + 65.0).abs().max().item()), 5.0)
        self.assertIsInstance(diag_cut, dict)
        self.assertIsInstance(diag_pair, dict)

    def test_asymmetric_2d_crossing_owner_map_and_distinct_t_ref(self) -> None:
        """Asymmetric 2D diagonal crossing (va/vb independent), owner_map label separation, and t_ref_a != t_ref_b."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[8:56, 20:108] = True
        # Sharp 1-px diagonal seam: x + 0.5*y < 80
        side_a = (self.grid.X + 0.5 * self.grid.Y) < 80.0
        va = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        va[0] = torch.where(side_a, 55.0, -45.0)
        va[1] = torch.where(side_a, 20.0, -30.0)
        # Asymmetric vb (not simply -va)
        vb = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        vb[0] = torch.where(side_a, -35.0, 60.0)
        vb[1] = torch.where(side_a, 15.0, -25.0)

        owner_labels = torch.zeros((H, W), dtype=torch.int32, device=CPU)
        owner_labels[fg & side_a] = 1
        owner_labels[fg & (~side_a)] = 2

        # Pixels right up to 1.5 px from the seam
        dist_seam = (self.grid.X + 0.5 * self.grid.Y - 80.0).abs()
        left_near = fg & side_a & (dist_seam >= 1.5)
        right_near = fg & (~side_a) & (dist_seam >= 1.5)

        ma_c, mb_c, diag = slm.clean_thing_motion_field(
            va, vb, fg, t_ref_a=0.5, t_ref_b=0.25, owner_map=owner_labels
        )
        self.assertTrue(torch.isfinite(ma_c).all())
        self.assertTrue(torch.isfinite(mb_c).all())
        self.assertTrue(diag.get("owner_map_provided", False))
        self.assertTrue(diag.get("owner_map_applied", False), "owner_map label map must be honored")
        self.assertLess((ma_c[0][left_near] - 55.0).abs().max().item(), 2.0)
        self.assertLess((ma_c[0][right_near] + 45.0).abs().max().item(), 2.0)
        self.assertLess((ma_c[1][left_near] - 20.0).abs().max().item(), 2.0)
        self.assertLess((ma_c[1][right_near] + 30.0).abs().max().item(), 2.0)
        self.assertLess((mb_c[0][left_near] + 35.0).abs().max().item(), 2.0)
        self.assertLess((mb_c[0][right_near] - 60.0).abs().max().item(), 2.0)
        # Verify distinct t_ref_a != t_ref_b are actually used in per-direction diagnostics
        self.assertEqual(diag["a"]["t_ref"], 0.5)
        self.assertEqual(diag["b"]["t_ref"], 0.25)

    def test_nyquist_spike_alternating_checkerboard_and_2px_ramp(self) -> None:
        """Catch isolated 1-px spike, 1D alternating (+V,-V), 2D checkerboard (-1)^(x+y)*V, and 2-px ramp."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[8:56, 16:112] = True
        V = 65.0

        # (a) Isolated single 1-px spike (+V surrounded by 0)
        with self.subTest(pattern="isolated_1px_spike"):
            m = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
            m[0, H // 2, W // 2] = V
            stats = slm.measure_motion_cliffs(m, mask=fg, t_ref=0.5)
            self.assertGreater(stats["cliff_pixels"], 0)
            x_bad, y_bad = ops.back(m, 0.5, self.grid)
            res_bad = _independent_fp_residual(m, x_bad, y_bad, 0.5, self.grid)
            self.assertGreater(float(res_bad.max().item()), 10.0)
            mm, cdiag = slm.clean_single_thing_motion(m, fg, is_already_smoothed=True, t_ref=0.5)
            self.assertTrue(torch.isfinite(mm).all())
            self.assertEqual(_independent_cliff_count(mm, t_ref=0.5, mask=fg), 0)
            self.assertLess(float(mm[0, H // 2, W // 2].abs().item()), 5.0)
            self.assertLess(cdiag["cliff_pixels_after"], cdiag["cliff_pixels_before"])

        # (b) 1D alternating (+V, -V) embedded inside uniform +10
        with self.subTest(pattern="alternating_1d"):
            m = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
            m[0] = 10.0
            xs = torch.arange(W, device=CPU)
            alt = torch.where((xs % 2) == 0, V, -V)
            m[0, 24:40, 52:76] = alt[None, 52:76]
            # Negative control: interior central-difference field_jacobian is blind (~0) to (+V,-V)
            jxx, _, _, _ = slm.field_jacobian(m)
            self.assertLess(float(jxx[26:38, 54:74].abs().max().item()), 1e-3, "Central diff should be blind to (+V,-V)")
            stats = slm.measure_motion_cliffs(m, mask=fg, t_ref=0.5)
            self.assertGreater(stats["cliff_pixels"], 0, "measure_motion_cliffs missed 1D alternating (+V,-V)")
            x_bad, y_bad = ops.back(m, 0.5, self.grid)
            self.assertGreater(float(_independent_fp_residual(m, x_bad, y_bad, 0.5, self.grid).max().item()), 20.0)
            mm, cdiag = slm.clean_single_thing_motion(m, fg, is_already_smoothed=True, t_ref=0.5)
            self.assertTrue(torch.isfinite(mm).all())
            self.assertLess(_independent_cliff_count(mm, t_ref=0.5, mask=fg), _independent_cliff_count(m, t_ref=0.5, mask=fg))
            self.assertLess(cdiag["cliff_pixels_after"], cdiag["cliff_pixels_before"])
            # Interior alternating stripe pixels MUST be removed, not merely border-trimmed
            stripe_err = float((mm[0, 26:38, 54:74] - 10.0).abs().max().item())
            self.assertLess(stripe_err, 2.0, f"1D alternating stripe interior bypassed rejection: max_err={stripe_err:.2f}")

        # (c) 2D checkerboard (-1)^(x+y)*V embedded inside uniform +10 AND pure all-checkerboard fg
        with self.subTest(pattern="checkerboard_2d"):
            yy, xx = torch.meshgrid(torch.arange(H, device=CPU), torch.arange(W, device=CPU), indexing="ij")
            cb = torch.where(((xx + yy) % 2) == 0, V, -V)
            m = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
            m[0] = 10.0
            m[0, 24:40, 52:76] = cb[24:40, 52:76]
            # Negative control: central-diff Jacobian is ~0 inside 2D checkerboard!
            jxx, jxy, _, _ = slm.field_jacobian(m)
            self.assertLess(float(jxx[26:38, 54:74].abs().max().item()), 1e-3)
            self.assertLess(float(jxy[26:38, 54:74].abs().max().item()), 1e-3)
            stats = slm.measure_motion_cliffs(m, mask=fg, t_ref=0.5)
            self.assertGreater(stats["cliff_pixels"], 0, "measure_motion_cliffs missed 2D checkerboard")
            x_bad, y_bad = ops.back(m, 0.5, self.grid)
            self.assertGreater(float(_independent_fp_residual(m, x_bad, y_bad, 0.5, self.grid).max().item()), 20.0)
            mm, cdiag = slm.clean_single_thing_motion(m, fg, is_already_smoothed=True, t_ref=0.5)
            self.assertTrue(torch.isfinite(mm).all())
            self.assertLess(_independent_cliff_count(mm, t_ref=0.5, mask=fg), _independent_cliff_count(m, t_ref=0.5, mask=fg))
            self.assertLess(cdiag["cliff_pixels_after"], cdiag["cliff_pixels_before"])
            # Interior 2D checkerboard pixels MUST be removed, not merely border-trimmed
            cb_err = float((mm[0, 26:38, 54:74] - 10.0).abs().max().item())
            self.assertLess(cb_err, 2.0, f"2D checkerboard interior bypassed rejection: max_err={cb_err:.2f}")

            # Pure all-checkerboard fg: must not crash/NaN and must flag incoherent fallback
            m_all = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
            m_all[0] = cb
            mm_all, d_all = slm.clean_single_thing_motion(m_all, fg, is_already_smoothed=True, t_ref=0.5)
            self.assertTrue(torch.isfinite(mm_all).all())
            self.assertGreater(d_all["cliff_pixels_before"], 0)
            self.assertTrue(d_all["all_incoherent_fallback"], "All-checkerboard fg must flag all_incoherent_fallback")

        # (d) 2-px ramp [+65, +21, -21, -65]
        with self.subTest(pattern="ramp_2px"):
            m = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
            m[0] = 10.0
            m[0, 20:44, 62] = 65.0
            m[0, 20:44, 63] = 21.0
            m[0, 20:44, 64] = -21.0
            m[0, 20:44, 65] = -65.0
            stats = slm.measure_motion_cliffs(m, mask=fg, t_ref=0.5)
            self.assertGreater(stats["cliff_pixels"], 0)
            x_bad, y_bad = ops.back(m, 0.5, self.grid)
            self.assertGreater(float(_independent_fp_residual(m, x_bad, y_bad, 0.5, self.grid).max().item()), 20.0)
            mm, cdiag = slm.clean_single_thing_motion(m, fg, is_already_smoothed=True, t_ref=0.5)
            self.assertTrue(torch.isfinite(mm).all())
            self.assertLess(_independent_cliff_count(mm, t_ref=0.5, mask=fg), _independent_cliff_count(m, t_ref=0.5, mask=fg))
            self.assertLess(cdiag["cliff_pixels_after"], cdiag["cliff_pixels_before"])
            _, _, lb_d = slm.safe_back_lookback(mm, 0.5, self.grid)
            self.assertLess(lb_d["max_fp_res_px"], 0.5)

    def test_thin_1px_continuous_wire_preserved(self) -> None:
        """Thin 1-px continuous moving wire/pole inside fg is PRESERVED while isolated 1-px dot spike is dropped."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[8:56, 16:112] = True
        for orient in ("vertical", "horizontal", "diagonal"):
            with self.subTest(orientation=orient):
                v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
                if orient == "vertical":
                    v[0, 14:50, 64] = 40.0
                    wire_int = (slice(18, 46), 64)
                    ch = 0
                elif orient == "horizontal":
                    v[1, 32, 24:104] = 40.0
                    wire_int = (32, slice(28, 100))
                    ch = 1
                else:
                    idx_d = torch.arange(14, 50, device=CPU)
                    v[0, idx_d, 40 + idx_d] = 40.0
                    wire_int = (torch.arange(18, 46, device=CPU), 40 + torch.arange(18, 46, device=CPU))
                    ch = 0
                # Place an isolated 1-px dot spike far from the wire
                v[0, 16, 28] = 40.0
                mm, _ = slm.clean_single_thing_motion(v, fg, is_already_smoothed=True, t_ref=0.5)
                self.assertTrue(torch.isfinite(mm).all())
                # Continuous 1-px wire must be preserved accurately
                wire_err = float((mm[ch][wire_int] - 40.0).abs().max().item())
                self.assertLess(wire_err, 2.0, f"{orient} 1-px continuous wire was wiped out: max_err={wire_err:.2f}")
                # Isolated 1-px dot spike must be suppressed
                self.assertLess(float(mm[0, 16, 28].abs().item()), 5.0, "Isolated 1-px dot spike was not suppressed")

    def test_contractive_linear_field_no_spurious_cliffs(self) -> None:
        """Strictly contractive linear field dvx/dx = 3.0 at t=0.5 must stay cliff-free with slope preserved."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[8:56, 16:112] = True
        v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        v[0] = 3.0 * (self.grid.X - W / 2.0)
        self.assertEqual(slm.measure_motion_cliffs(v, mask=fg, t_ref=0.5)["cliff_pixels"], 0)
        mm, cdiag = slm.clean_single_thing_motion(v, fg, is_already_smoothed=True, t_ref=0.5)
        self.assertEqual(cdiag["cliff_pixels_after"], 0)
        self.assertEqual(_independent_cliff_count(mm, t_ref=0.5, mask=fg), 0)
        self.assertLess(float((mm[0, fg] - v[0, fg]).abs().max().item()), 1e-3)

    def test_stiff_owner_map_anchorless_zero_weight_label_no_leak(self) -> None:
        """Stiff + owner_map anchorless zero-weight label containing 999.0 must NOT leak raw garbage."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[12:52, 20:108] = True
        labels = torch.zeros((H, W), dtype=torch.int64, device=CPU)
        labels[12:52, 20:80] = 1
        labels[12:52, 80:108] = 2  # anchorless zero-weight label
        v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        v[0, 12:52, 20:80] = 12.0
        v[0, 12:52, 80:108] = 999.0
        w = torch.zeros((H, W), dtype=torch.float32, device=CPU)
        w[12:52, 20:80] = 1.0
        c1 = torch.tensor([12.0, 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        mm, _ = slm.clean_single_thing_motion(
            v, fg, stiff_models=[c1], weight=w, owner_map={"thing_labels": labels}, t_ref=0.5
        )
        self.assertTrue(torch.isfinite(mm).all())
        self.assertLess(float(mm[0, 12:52, 80:108].abs().max().item()), 20.0, "Anchorless label leaked 999.0 garbage")

    def test_paste_b_shape_validation(self) -> None:
        """safe_paste_b_lookback rejects mismatched mb, fg4_P, and precomputed_xy shapes."""
        H, W = self.H, self.W
        mb_ok = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        fg4_ok = torch.zeros((2 * H, 2 * W), dtype=torch.bool, device=CPU)
        with self.assertRaises(ValueError):
            slm.safe_paste_b_lookback(torch.zeros((2, H + 1, W)), 0.5, fg4_ok, self.grid)
        with self.assertRaises(ValueError):
            slm.safe_paste_b_lookback(mb_ok, 0.5, torch.zeros((2 * H, 2 * W + 1), dtype=torch.bool), self.grid)
        with self.assertRaises(ValueError):
            slm.safe_paste_b_lookback(
                mb_ok, 0.5, fg4_ok, self.grid, precomputed_xy=(torch.zeros((H, W)), torch.zeros((H, W)))
            )

    def test_single_thing_interior_ramp_drops_max_jacobian(self) -> None:
        """On a single moving thing with an artificial internal ramp spike (no physical crossing seam),
        cleaning MUST strictly reduce BOTH cliff_pixels AND global max_jacobian."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[10:54, 16:112] = True
        v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        v[0] = 30.0
        # Inject an artificial steep internal glitch ramp (-25.25 px/px) over a small band inside the single thing
        v[0, 24:40, 62] = 55.25
        v[0, 24:40, 63] = 30.0
        v[0, 24:40, 64] = 4.75
        raw_cliffs = _independent_cliff_count(v, t_ref=0.5, mask=fg)
        raw_max_j = _independent_max_grad_norm(v, mask=fg)
        self.assertGreater(raw_cliffs, 0)
        self.assertGreater(raw_max_j, 20.0)

        mm, diag = slm.clean_single_thing_motion(v, fg, is_already_smoothed=True, t_ref=0.5)
        self.assertTrue(torch.isfinite(mm).all())
        clean_cliffs = _independent_cliff_count(mm, t_ref=0.5, mask=fg)
        clean_max_j = _independent_max_grad_norm(mm, mask=fg)
        self.assertLess(clean_cliffs, raw_cliffs)
        self.assertLess(clean_max_j, raw_max_j)
        self.assertLess(float((mm[0][fg] - 30.0).abs().max().item()), 5.0)
        self.assertIn(diag["card_form"], settings.VALID_CARD_FORMS)

    def test_vanishing_weight_hole_inside_fg_falls_back_cleanly(self) -> None:
        """Vanishing-weight hole (inn2 == 0) between two moving parts must not leak cross-part blend or produce NaN."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[12:52, 20:108] = True
        hole = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        hole[24:40, 56:72] = True  # wide zero-weight gap right between left (+60) and right (-60)

        v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        v[0] = torch.where(self.grid.X < 64.0, 60.0, -60.0)
        # Put garbage spike inside zero-weight hole to verify weight is truly honored
        v[0, hole] = 999.0
        w = fg.float()
        w[hole] = 0.0

        # --- IN-TEST NEGATIVE CONTROL: naive ops.blur blends +60 and -60 across the gap toward 0 ---
        blurred = ops.blur(v, w, 14.0)
        hole_mid_bad = int((blurred[0][hole].abs() < 25.0).sum().item())
        self.assertGreater(
            hole_mid_bad,
            50,
            "Negative control failed: ops.blur did not smear opposing velocities into zero-weight hole",
        )

        # --- PROTECTED PATH: clean_single_thing_motion with stiff_models supplied ---
        # Stiff model 0 = constant (+60, 0); stiff model 1 = constant (-60, 0)
        c0 = torch.tensor([60.0, 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        c1 = torch.tensor([-60.0, 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        mm, diag = slm.clean_single_thing_motion(v, fg, stiff_models=[c0, c1], weight=w, t_ref=0.5)

        self.assertTrue(torch.isfinite(mm).all(), "Hole fallback produced NaN/Inf")
        # Inside the hole, garbage +999 must NOT survive AND values must lock closely to winning +-60 model
        self.assertLess(float(mm[0, hole].abs().max().item()), 65.0)
        hole_model_err = float((mm[0, hole].abs() - 60.0).abs().max().item())
        self.assertLess(hole_model_err, 5.0, f"Hole pixels did not snap cleanly to +-60 stiff models: max_err={hole_model_err:.2f}")
        hole_mid_ok = int((mm[0][hole].abs() < 25.0).sum().item())
        self.assertEqual(hole_mid_ok, 0, f"Protected clean_single_thing_motion smeared {hole_mid_ok} hole pixels toward 0")
        self.assertIn(diag["card_form"], settings.VALID_CARD_FORMS)
        self.assertGreater(diag["card_ms_est"], 0.0)
        self.assertTrue(math.isfinite(diag["card_ms_est"]))
        for k in (
            "cliff_pixels_before",
            "cliff_pixels_after",
            "max_jacobian_before",
            "max_jacobian_after",
            "p99_jacobian_before",
            "p99_jacobian_after",
            "n_stiff_models",
            "n_stiff_models_input",
            "n_stiff_models_dropped",
            "ramp_pixels_replaced",
            "stiff_fallback_no_good",
            "input_nonfinite_pixels",
            "output_nonfinite_replaced",
            "extrap_fallback_zero",
            "all_incoherent_fallback",
            "card_form",
            "card_ms_est",
            "card_ms_basis",
        ):
            self.assertIn(k, diag, f"Missing diag key {k!r}")


# ---------------------------------------------------------------------------
# Test 2: Smooth-field, expanding-field & constant-motion exactness
# ---------------------------------------------------------------------------
class Test2SmoothAndExactMotion(unittest.TestCase):
    def setUp(self) -> None:
        self.H = 64
        self.W = 96
        self.grid = ops.get_grid(self.H, self.W, CPU)

    def test_constant_motion_exact_zero_ulp(self) -> None:
        m = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        m[0].fill_(17.25)
        m[1].fill_(-9.5)
        t = 0.5
        x_out, y_out, diag = slm.safe_back_lookback(m, t, self.grid)
        x_exact = self.grid.Xh - t * 17.25
        y_exact = self.grid.Yh - t * (-9.5)
        self.assertEqual(float((x_out - x_exact).abs().max().item()), 0.0)
        self.assertEqual(float((y_out - y_exact).abs().max().item()), 0.0)
        self.assertEqual(diag["damped_pct"], 0.0)
        self.assertEqual(diag["unconverged_pct"], 0.0)
        self.assertEqual(diag["nonfinite_pct"], 0.0)

    def test_t_zero_exact_bit_for_bit(self) -> None:
        m = torch.randn((2, self.H, self.W), dtype=torch.float32, device=CPU) * 50.0
        x_out, y_out, diag = slm.safe_back_lookback(m, 0.0, self.grid, return_masks=True)
        self.assertTrue(torch.equal(x_out, self.grid.Xh))
        self.assertTrue(torch.equal(y_out, self.grid.Yh))
        self.assertEqual(diag["damped_pct"], 0.0)
        self.assertEqual(diag["unconverged_pct"], 0.0)
        # Distinct non-aliased zero masks on t == 0.0
        self.assertIn("damped_mask", diag)
        self.assertIn("unconverged_mask", diag)
        self.assertIn("discont_mask", diag)
        self.assertIsNot(diag["damped_mask"], diag["unconverged_mask"])
        self.assertIsNot(diag["damped_mask"], diag["discont_mask"])
        self.assertIsNot(diag["unconverged_mask"], diag["discont_mask"])
        self.assertFalse(diag["damped_mask"].any())
        self.assertFalse(diag["unconverged_mask"].any())

    def test_smooth_affine_inside_contraction_bounds(self) -> None:
        """Rotation + mild zoom affine field well inside (-1/t, 13/(7t)) matches exact (I+tA)^-1(Xh - t*v0)."""
        t = 0.5
        cx, cy = self.W / 2.0, self.H / 2.0
        # A = [[0.2, -0.3], [0.3, 0.2]] -> eigenvalues 0.2 +- 0.3i, well inside (-2, 26/7)
        A = torch.tensor([[0.2, -0.3], [0.3, 0.2]], dtype=torch.float32, device=CPU)
        v0 = torch.tensor([3.0, -2.0], dtype=torch.float32, device=CPU)

        # m defined at half-res pixel centers (grid.X, grid.Y)
        dx = self.grid.X - cx
        dy = self.grid.Y - cy
        m = torch.stack(
            [
                v0[0] + A[0, 0] * dx + A[0, 1] * dy,
                v0[1] + A[1, 0] * dx + A[1, 1] * dy,
            ],
            dim=0,
        )
        # Analytic inverse at full-res centers (Xh, Yh) relative to (cx, cy)
        M_inv = torch.linalg.inv(torch.eye(2) + t * A)
        rhs = torch.stack([(self.grid.Xh - cx) - t * v0[0], (self.grid.Yh - cy) - t * v0[1]], dim=0)
        p_star = torch.einsum("ij,jhw->ihw", M_inv, rhs)
        x_star = p_star[0] + cx
        y_star = p_star[1] + cy

        # Interior mask where both Xh and p* are strictly inside half-res bilinear interior [1, W-1] x [1, H-1]
        interior = (x_star > 2.0) & (x_star < self.W - 2.0) & (y_star > 2.0) & (y_star < self.H - 2.0)
        interior &= (self.grid.Xh > 2.0) & (self.grid.Xh < self.W - 2.0) & (self.grid.Yh > 2.0) & (self.grid.Yh < self.H - 2.0)

        x_out, y_out, diag = slm.safe_back_lookback(m, t, self.grid)
        err = torch.hypot(x_out - x_star, y_out - y_star)
        self.assertLess(
            float(err[interior].max().item()),
            1e-4,
            f"Smooth affine max interior error={float(err[interior].max().item()):.3e} px >= 1e-4",
        )
        self.assertEqual(diag["unconverged_pct"], 0.0)

    def test_smooth_expanding_field_outside_ops_back_contraction(self) -> None:
        """dvx/dx = +5.0 at t=0.5 gives |0.3 - 0.7*0.5*5| = 1.45 > 1: ops.back diverges, safe_back is exact."""
        t = 0.5
        cx = self.W / 2.0
        a = 5.0
        m = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        m[0] = (self.grid.X - cx) * a
        # Analytic fixed point: p + t*a*(p - cx) = Xh => p* = cx + (Xh - cx) / (1 + t*a)
        x_star = cx + (self.grid.Xh - cx) / (1.0 + t * a)
        y_star = self.grid.Yh
        interior = (self.grid.Xh > 4.0) & (self.grid.Xh < self.W - 4.0)

        # --- IN-TEST NEGATIVE CONTROL: unprotected ops.back diverges ---
        x_bad, y_bad = ops.back(m, t, self.grid)
        err_bad = torch.hypot(x_bad - x_star, y_bad - y_star)
        res_bad = _independent_fp_residual(m, x_bad, y_bad, t, self.grid)
        self.assertGreater(
            float(err_bad[interior].max().item()),
            30.0,
            "Negative control failed: unprotected ops.back did not diverge on expanding field dvx/dx=+5.0",
        )
        self.assertGreater(float(res_bad[interior].max().item()), 30.0)

        # --- PROTECTED PATH: safe_back_lookback hits analytic fixed point to < 1e-4 px ---
        x_ok, y_ok, diag = slm.safe_back_lookback(m, t, self.grid)
        err_ok = torch.hypot(x_ok - x_star, y_ok - y_star)
        self.assertLess(
            float(err_ok[interior].max().item()),
            1e-4,
            f"Expanding field max interior error={float(err_ok[interior].max().item()):.3e} px >= 1e-4",
        )
        self.assertEqual(diag["unconverged_pct"], 0.0)
        self.assertGreater(diag["damped_pct"], 0.0, "Expanding field outside contraction must report damped_pct > 0")

    def test_coupled_expanding_rotating_affine_field(self) -> None:
        """2D coupled expanding+rotating affine A=[[4,-3],[3,4]] at t=0.5 (complex eigs, rho>=1.0, jxy!=0, jyx!=0)."""
        t = 0.5
        cx, cy = self.W / 2.0, self.H / 2.0
        A = torch.tensor([[4.0, -3.0], [3.0, 4.0]], dtype=torch.float32, device=CPU)
        v0 = torch.tensor([2.0, -1.5], dtype=torch.float32, device=CPU)
        m = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
        x_star, y_star = _analytic_affine_inverse(A, v0, self.grid.Xh, self.grid.Yh, cx, cy, t)
        interior = (x_star > 2.0) & (x_star < self.W - 2.0) & (y_star > 2.0) & (y_star < self.H - 2.0)
        interior &= (self.grid.Xh > 2.0) & (self.grid.Xh < self.W - 2.0) & (self.grid.Yh > 2.0) & (self.grid.Yh < self.H - 2.0)

        rho = float(slm.spectral_radius_back(A[0, 0], A[0, 1], A[1, 0], A[1, 1], t).item())
        self.assertGreaterEqual(rho, 1.0, f"Expected rho >= 1.0 for coupled expanding+rotating A, got {rho:.3f}")
        M = 0.3 * torch.eye(2) - 0.7 * t * A
        eigs = torch.linalg.eigvals(M)
        self.assertGreater(float(eigs.imag.abs().max().item()), 0.5, "Expected complex eigenvalues")

        # Negative control: unprotected ops.back diverges wildly
        x_bad, y_bad = ops.back(m, t, self.grid)
        self.assertGreater(float(torch.hypot(x_bad - x_star, y_bad - y_star)[interior].max().item()), 30.0)
        self.assertGreater(float(_independent_fp_residual(m, x_bad, y_bad, t, self.grid)[interior].max().item()), 30.0)

        # Protected: exact analytic match AND newton_pct > 0 (so deleting Newton/LM fails!)
        x_ok, y_ok, diag = slm.safe_back_lookback(m, t, self.grid)
        err_ok = torch.hypot(x_ok - x_star, y_ok - y_star)
        self.assertLess(
            float(err_ok[interior].max().item()),
            1e-4,
            f"Coupled affine max error={float(err_ok[interior].max().item()):.3e} >= 1e-4",
        )
        self.assertEqual(diag["unconverged_pct"], 0.0)
        self.assertGreater(diag["damped_pct"], 0.0)
        self.assertGreater(diag["newton_pct"], 0.0, "Deleting Newton/LM must fail coupled expanding+rotating affine test")
        self.assertIn("exact_newton_pct", diag)
        self.assertIn("lm_pct", diag)
        self.assertGreater(diag["exact_newton_pct"] + diag["lm_pct"], 0.0)

    def test_smooth_affine_preserved_by_clean_functions(self) -> None:
        """Rotation + mild zoom smooth affine field is preserved accurately by BOTH clean_single and clean_field."""
        H, W = self.H, self.W
        cx, cy = W / 2.0, H / 2.0
        A = torch.tensor([[0.2, -0.3], [0.3, 0.2]], dtype=torch.float32, device=CPU)
        v0 = torch.tensor([3.0, -2.0], dtype=torch.float32, device=CPU)
        va = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
        vb = -va.clone()
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[6 : H - 6, 8 : W - 8] = True
        interior = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        interior[14 : H - 14, 18 : W - 18] = True

        # Negative control: collapsing smooth affine to its constant mean fails badly (> 1.0 px)
        mean_v = va[:, interior].mean(dim=1, keepdim=True)
        const_err = float((va[:, interior] - mean_v).norm(dim=0).max().item())
        self.assertGreater(const_err, 1.0, "Negative control failed: affine fixture lacks sufficient spatial variation")

        for already_smoothed in (True, False):
            with self.subTest(fn="clean_single_thing_motion", is_already_smoothed=already_smoothed):
                mc, _ = slm.clean_single_thing_motion(va, fg, is_already_smoothed=already_smoothed, t_ref=0.5)
                self.assertTrue(torch.isfinite(mc).all())
                err = float((mc - va)[:, interior].norm(dim=0).max().item())
                self.assertLess(err, 0.25, f"clean_single_thing_motion(smoothed={already_smoothed}) max_err={err:.4f} >= 0.25 px")

        ma_c, mb_c, _ = slm.clean_thing_motion_field(va, vb, fg, t_ref=0.5)
        self.assertTrue(torch.isfinite(ma_c).all() and torch.isfinite(mb_c).all())
        self.assertLess(float((ma_c - va)[:, interior].norm(dim=0).max().item()), 0.25)
        self.assertLess(float((mb_c - vb)[:, interior].norm(dim=0).max().item()), 0.25)

    def test_t_step_sweep_smooth_and_expanding(self) -> None:
        """Verify safe_back_lookback across t in (0.25, 0.5, 0.75, -0.5) on smooth and expanding affine fields."""
        cx, cy = self.W / 2.0, self.H / 2.0
        for t in (0.25, 0.5, 0.75, -0.5):
            with self.subTest(t=t, kind="smooth"):
                A = torch.tensor([[0.15, -0.2], [0.2, 0.15]], dtype=torch.float32, device=CPU)
                v0 = torch.tensor([2.5, -1.5], dtype=torch.float32, device=CPU)
                m = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
                x_star, y_star = _analytic_affine_inverse(A, v0, self.grid.Xh, self.grid.Yh, cx, cy, t)
                interior = (x_star > 2.0) & (x_star < self.W - 2.0) & (y_star > 2.0) & (y_star < self.H - 2.0)
                interior &= (self.grid.Xh > 2.0) & (self.grid.Xh < self.W - 2.0) & (self.grid.Yh > 2.0) & (self.grid.Yh < self.H - 2.0)
                x_ok, y_ok, diag = slm.safe_back_lookback(m, t, self.grid)
                self.assertLess(float(torch.hypot(x_ok - x_star, y_ok - y_star)[interior].max().item()), 1e-4)
                self.assertEqual(diag["unconverged_pct"], 0.0)

            with self.subTest(t=t, kind="expanding"):
                # Choose a = 2.5 / t so 0.3 - 0.7*t*a = -1.45 (outside contraction for every sign of t)
                a = 2.5 / t
                A = torch.tensor([[a, 0.0], [0.0, 0.0]], dtype=torch.float32, device=CPU)
                v0 = torch.zeros(2, dtype=torch.float32, device=CPU)
                m = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
                x_star, y_star = _analytic_affine_inverse(A, v0, self.grid.Xh, self.grid.Yh, cx, cy, t)
                interior = (self.grid.Xh > 4.0) & (self.grid.Xh < self.W - 4.0)
                x_bad, y_bad = ops.back(m, t, self.grid)
                self.assertGreater(float(torch.hypot(x_bad - x_star, y_bad - y_star)[interior].max().item()), 20.0)
                x_ok, y_ok, diag = slm.safe_back_lookback(m, t, self.grid)
                self.assertLess(float(torch.hypot(x_ok - x_star, y_ok - y_star)[interior].max().item()), 1e-4)
                self.assertEqual(diag["unconverged_pct"], 0.0)

    def test_extreme_anisotropic_and_scale_affine_fields(self) -> None:
        """Anisotropic diag(100, 0.1) and tiny/large scales ||A|| in (1e-4, 1e3) stay accurate and finite."""
        t = 0.5
        cx, cy = self.W / 2.0, self.H / 2.0
        cases = (
            ("anisotropic_100_0p1", torch.tensor([[100.0, 0.0], [0.0, 0.1]], dtype=torch.float32), 1e-3, True),
            ("tiny_1e-4", torch.tensor([[1e-4, -0.5e-4], [0.5e-4, 1e-4]], dtype=torch.float32), 1e-4, False),
            ("large_1e3", torch.tensor([[1e3, 0.0], [0.0, 1e3]], dtype=torch.float32), 1e-2, True),
        )
        for name, A, tol, expect_bad_diverge in cases:
            with self.subTest(case=name):
                v0 = torch.tensor([1.0, -0.5], dtype=torch.float32, device=CPU)
                m = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
                x_star, y_star = _analytic_affine_inverse(A, v0, self.grid.Xh, self.grid.Yh, cx, cy, t)
                interior = (x_star > 2.0) & (x_star < self.W - 2.0) & (y_star > 2.0) & (y_star < self.H - 2.0)
                interior &= (self.grid.Xh > 2.0) & (self.grid.Xh < self.W - 2.0) & (self.grid.Yh > 2.0) & (self.grid.Yh < self.H - 2.0)
                if expect_bad_diverge:
                    x_bad, y_bad = ops.back(m, t, self.grid)
                    self.assertGreater(float(torch.hypot(x_bad - x_star, y_bad - y_star)[interior].max().item()), 10.0)
                x_ok, y_ok, diag = slm.safe_back_lookback(m, t, self.grid)
                self.assertTrue(torch.isfinite(x_ok).all() and torch.isfinite(y_ok).all())
                self.assertEqual(diag["nonfinite_pct"], 0.0)
                err = float(torch.hypot(x_ok - x_star, y_ok - y_star)[interior].max().item())
                self.assertLess(err, tol, f"{name}: max interior error={err:.3e} >= {tol}")
                self.assertEqual(diag["unconverged_pct"], 0.0)

    def test_det_zero_caustic_stays_finite_and_honest(self) -> None:
        """Singular Jacobian det(I + tJ) == 0 (dvx/dx = -2.0 at t = 0.5) must not crash or emit NaN/Inf."""
        t = 0.5
        cx = self.W / 2.0
        m = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        m[0] = (self.grid.X - cx) * (-2.0)
        x_out, y_out, diag = slm.safe_back_lookback(m, t, self.grid, return_masks=True)
        self.assertTrue(torch.isfinite(x_out).all() and torch.isfinite(y_out).all())
        self.assertEqual(diag["nonfinite_pct"], 0.0)
        self.assertEqual(diag["iter_nonfinite_pct"], 0.0)
        self.assertIsInstance(diag["card_ms_basis"], str)
        self.assertTrue(diag["card_ms_basis"].strip())


# ---------------------------------------------------------------------------
# Test 3: Mathematical contract & diagnostics honesty checks
# ---------------------------------------------------------------------------
class Test3ContractsAndDiagnosticsHonesty(unittest.TestCase):
    def setUp(self) -> None:
        self.H = 48
        self.W = 64
        self.grid = ops.get_grid(self.H, self.W, CPU)

    def test_contraction_bounds_exact(self) -> None:
        lo, hi = slm.contraction_bounds(0.5)
        self.assertAlmostEqual(lo, -2.0, places=12)
        self.assertAlmostEqual(hi, 26.0 / 7.0, places=12)
        self.assertLess(lo, hi)
        # Signed negative t: bounds reverse sign so lo < hi
        lo_neg, hi_neg = slm.contraction_bounds(-0.5)
        self.assertAlmostEqual(lo_neg, 13.0 / (-3.5), places=12)
        self.assertAlmostEqual(hi_neg, 2.0, places=12)
        self.assertLess(lo_neg, hi_neg)
        lo_q, hi_q = slm.contraction_bounds(0.25)
        self.assertAlmostEqual(lo_q, -4.0, places=12)
        self.assertAlmostEqual(hi_q, 52.0 / 7.0, places=12)
        lo_qn, hi_qn = slm.contraction_bounds(-0.25)
        self.assertAlmostEqual(lo_qn, -52.0 / 7.0, places=12)
        self.assertAlmostEqual(hi_qn, 4.0, places=12)
        lo0, hi0 = slm.contraction_bounds(0.0)
        self.assertTrue(math.isinf(lo0) and lo0 < 0)
        self.assertTrue(math.isinf(hi0) and hi0 > 0)
        lo_nan, hi_nan = slm.contraction_bounds(float("nan"))
        self.assertTrue(math.isnan(lo_nan) and math.isnan(hi_nan))

    def test_motion_tolerance_matches_owner_lim(self) -> None:
        v = torch.randn((2, 16, 16), dtype=torch.float32, device=CPU) * 40.0
        got = slm.motion_tolerance(v)
        exp = ops.owner_lim(v, ops.OWNER_P0)
        self.assertTrue(torch.equal(got, exp))

    def test_field_jacobian_matches_affine_truth(self) -> None:
        a, b, d, e = 1.5, -0.75, 0.25, 2.0
        m = torch.stack(
            [a * self.grid.X + b * self.grid.Y + 5.0, d * self.grid.X + e * self.grid.Y - 3.0],
            dim=0,
        )
        jxx, jxy, jyx, jyy = slm.field_jacobian(m)
        # Inward one-sided diff must match exact affine derivative even AT borders (0.5, W-0.5, H-0.5)!
        self.assertLess((jxx - a).abs().max().item(), 1e-4)
        self.assertLess((jxy - b).abs().max().item(), 1e-4)
        self.assertLess((jyx - d).abs().max().item(), 1e-4)
        self.assertLess((jyy - e).abs().max().item(), 1e-4)
        # Invalid step values must raise ValueError
        for bad_step in (0.0, -0.5, float("nan"), float("inf")):
            with self.subTest(bad_step=bad_step):
                with self.assertRaises(ValueError):
                    slm.field_jacobian(m, step=bad_step)

    def test_spectral_radius_back_matches_eigvals_real_and_complex(self) -> None:
        gen = torch.Generator().manual_seed(42)
        J = torch.randn((40, 2, 2), generator=gen, dtype=torch.float32) * 3.0
        # Force at least some complex-conjugate pairs and some real pairs
        J[0] = torch.tensor([[0.5, -2.0], [2.0, 0.5]])   # complex conjugate
        J[1] = torch.tensor([[3.0, 0.2], [0.1, -1.5]])   # distinct real
        t = 0.5
        got = slm.spectral_radius_back(J[:, 0, 0], J[:, 0, 1], J[:, 1, 0], J[:, 1, 1], t)
        M = 0.3 * torch.eye(2)[None] - 0.7 * t * J
        eigs = torch.linalg.eigvals(M)
        exp = eigs.abs().amax(dim=-1)
        # Confirm fixture covers both real and complex eigenvalues
        self.assertTrue((eigs.imag.abs().amax(dim=-1) > 1e-3).any(), "Missing complex-conjugate eigenvalue test cases")
        self.assertTrue((eigs.imag.abs().amax(dim=-1) < 1e-6).any(), "Missing real eigenvalue test cases")
        self.assertLess(
            float((got - exp).abs().max().item()),
            1e-5,
            f"spectral_radius_back max error vs eigvals={float((got - exp).abs().max().item()):.3e}",
        )
        # Guard 0*inf = nan and t = nan (must not mask NaN with 0.0)
        z = torch.tensor([0.0], dtype=torch.float32)
        inf_t = torch.tensor([float("inf")], dtype=torch.float32)
        rho_0inf = slm.spectral_radius_back(inf_t, z, z, z, 0.0)
        self.assertTrue(torch.isnan(rho_0inf).all(), f"0*inf must return NaN, got {rho_0inf}")
        rho_tnan = slm.spectral_radius_back(z, z, z, z, float("nan"))
        self.assertTrue(torch.isnan(rho_tnan).all(), f"t=nan must return NaN, got {rho_tnan}")

    def test_measure_motion_cliffs_contracts(self) -> None:
        """Verify measure_motion_cliffs on smooth affine, border jump, checkerboard, t_ref scaling, all-NaN, all-Inf."""
        A = torch.tensor([[0.2, -0.1], [0.1, 0.2]], dtype=torch.float32)
        m_smooth = _make_affine_field(A, torch.zeros(2), self.grid.X, self.grid.Y, self.W / 2.0, self.H / 2.0)
        self.assertEqual(slm.measure_motion_cliffs(m_smooth, t_ref=0.5)["cliff_pixels"], 0)

        # Border jump on very last column must be detected
        m_border = torch.zeros((2, self.H, self.W), dtype=torch.float32)
        m_border[0, :, -1] = 20.0
        self.assertGreater(slm.measure_motion_cliffs(m_border, t_ref=0.5)["cliff_pixels"], 0)

        # 2D checkerboard must be detected via N4 check
        yy, xx = torch.meshgrid(torch.arange(self.H), torch.arange(self.W), indexing="ij")
        m_cb = torch.zeros((2, self.H, self.W), dtype=torch.float32)
        m_cb[0] = torch.where(((xx + yy) % 2) == 0, 20.0, -20.0)
        self.assertGreater(slm.measure_motion_cliffs(m_cb, t_ref=0.5)["cliff_pixels"], 0)

        # t_ref scaling: jump of 3.0 is < 26/7=3.714 at t_ref=0.5, > 13/7=1.857 at t_ref=1.0
        m_step = torch.zeros((2, self.H, self.W), dtype=torch.float32)
        m_step[0, :, self.W // 2 :] = 3.0
        self.assertEqual(slm.measure_motion_cliffs(m_step, t_ref=0.5)["cliff_pixels"], 0)
        self.assertGreater(slm.measure_motion_cliffs(m_step, t_ref=1.0)["cliff_pixels"], 0)

        # Preserves NaN vs Inf distinctly on all-NaN and all-Inf inputs
        m_nan = torch.full((2, self.H, self.W), float("nan"), dtype=torch.float32)
        s_nan = slm.measure_motion_cliffs(m_nan, t_ref=0.5)
        self.assertTrue(math.isnan(s_nan["max_jacobian"]), f"All-NaN must preserve nan max_jacobian, got {s_nan}")
        m_inf = torch.full((2, self.H, self.W), float("inf"), dtype=torch.float32)
        s_inf = slm.measure_motion_cliffs(m_inf, t_ref=0.5)
        self.assertTrue(math.isinf(s_inf["max_jacobian"]), f"All-Inf must preserve inf max_jacobian, got {s_inf}")

    def test_nonfinite_cells_fail_closed(self) -> None:
        """NaN/+Inf/-Inf in m taint BOTH x_out & y_out with NaN, stay bounded in footprint, and handle all-NaN."""
        m = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        m[0].fill_(4.0)
        m[1].fill_(-2.0)
        bad_cells = ((5, 5), (6, 8), (7, 10))
        m[0, 5, 5] = float("nan")
        m[1, 6, 8] = float("inf")
        m[0, 7, 10] = float("-inf")

        x_out, y_out, diag = slm.safe_back_lookback(m, 0.5, self.grid)
        self.assertGreater(diag["nonfinite_pct"], 0.0, "Non-finite input must report nonfinite_pct > 0")
        # ALL 3 injected cells (NaN, +Inf, -Inf) must fail closed to NaN in BOTH x_out and y_out
        for r, c in bad_cells:
            self.assertTrue(torch.isnan(x_out[2 * r : 2 * r + 2, 2 * c : 2 * c + 2]).all(), f"Cell ({r},{c}) x_out not NaN")
            self.assertTrue(torch.isnan(y_out[2 * r : 2 * r + 2, 2 * c : 2 * c + 2]).all(), f"Cell ({r},{c}) y_out not NaN")
        # Exact nonfinite_pct matches NaN pixel fraction
        nan_mask = torch.isnan(x_out) | torch.isnan(y_out)
        n_nan = int(nan_mask.sum().item())
        self.assertGreaterEqual(n_nan, 12)
        total = float(2 * self.H * 2 * self.W)
        self.assertAlmostEqual(diag["nonfinite_pct"], 100.0 * n_nan / total, places=4)
        # Tight footprint bound: zero NaN beyond radius 8 half-res px from the 3 injected cells
        dist_ok = torch.zeros((2 * self.H, 2 * self.W), dtype=torch.bool, device=CPU)
        for r, c in bad_cells:
            dist_ok |= (torch.hypot(self.grid.Xh - (c + 0.5), self.grid.Yh - (r + 0.5)) <= 8.0)
        self.assertFalse(nan_mask[~dist_ok].any(), "Non-finite taint spread beyond tight footprint bound")
        # Distant untainted corner must remain finite and exact
        distant_x = x_out[-10:, -10:]
        distant_y = y_out[-10:, -10:]
        self.assertTrue(torch.isfinite(distant_x).all())
        self.assertTrue(torch.isfinite(distant_y).all())
        exp_x = self.grid.Xh[-10:, -10:] - 0.5 * 4.0
        exp_y = self.grid.Yh[-10:, -10:] - 0.5 * (-2.0)
        self.assertLess((distant_x - exp_x).abs().max().item(), 1e-4)
        self.assertLess((distant_y - exp_y).abs().max().item(), 1e-4)

        # All-NaN input field must fail closed everywhere with nonfinite_pct == 100.0
        m_all_nan = torch.full((2, self.H, self.W), float("nan"), dtype=torch.float32, device=CPU)
        xa, ya, da = slm.safe_back_lookback(m_all_nan, 0.5, self.grid)
        self.assertTrue(torch.isnan(xa).all() and torch.isnan(ya).all())
        self.assertAlmostEqual(da["nonfinite_pct"], 100.0, places=4)

    def test_clean_nonfinite_v_and_weight_no_zero_zero_poisoning(self) -> None:
        """NaN/Inf in v and NaN in weight must sanitize safely with zero (0,0) JFA seed poisoning."""
        H, W = self.H, self.W
        fg = torch.zeros((H, W), dtype=torch.bool, device=CPU)
        fg[24:44, 36:60] = True
        v = torch.zeros((2, H, W), dtype=torch.float32, device=CPU)
        # Put a distinct sentinel velocity at (0,0) corner to catch any (0,0) JFA seed poisoning
        v[0, :6, :6] = 50.0
        v[1, :6, :6] = -30.0
        # Put valid foreground velocity in bottom-right region
        v[0, 24:44, 36:60] = -60.0
        v[1, 24:44, 36:60] = 20.0
        # Inject NaN / +Inf / -Inf in v inside and outside fg
        v[0, 30, 45] = float("nan")
        v[1, 31, 46] = float("inf")
        v[0, 32, 47] = float("-inf")
        v[0, 10, 10] = float("nan")
        w = fg.float()
        w[33, 48] = float("nan")

        mm, diag = slm.clean_single_thing_motion(v, fg, weight=w, t_ref=0.5)
        self.assertTrue(torch.isfinite(mm).all(), "clean_single_thing_motion emitted NaN/Inf")
        self.assertGreater(diag["input_nonfinite_pixels"], 0)
        # Bottom-right region must stay near (-60, +20), never poisoned by (0,0)'s (+50, -30)
        self.assertLess((mm[0, 36:44, 52:60] + 60.0).abs().max().item(), 5.0)
        self.assertLess((mm[1, 36:44, 52:60] - 20.0).abs().max().item(), 5.0)
        self.assertFalse(((mm[0, 24:44, 36:60] - 50.0).abs() < 5.0).any(), "(0,0) JFA seed poisoned fg output")

        # Also check clean_thing_motion_field rolls up input_nonfinite_pixels
        ma_c, mb_c, d_pair = slm.clean_thing_motion_field(v, v.clone(), fg, weight_a=w, weight_b=w, t_ref=0.5)
        self.assertTrue(torch.isfinite(ma_c).all() and torch.isfinite(mb_c).all())
        self.assertGreater(d_pair["input_nonfinite_pixels"], 0)
        self.assertIn("output_nonfinite_replaced", d_pair)

    def test_speed_aware_stiff_inlier_gate_and_corrupt_stiff_models(self) -> None:
        """Speed-aware stiff gate accepts err=6 at |v|=160 (tol=7.9>4.0), rejects err=10, drops corrupt models."""
        fg = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        fg[8:40, 8:56] = True
        v = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        v[0].fill_(160.0)
        # motion_tolerance(160) = 1.5 + 0.04 * 160 = 7.9 > 4.0
        self.assertAlmostEqual(float(slm.motion_tolerance(torch.tensor([160.0, 0.0])).item()), 7.9, places=4)
        m_ok = torch.tensor([166.0, 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)   # err 6.0 < 7.9
        m_bad = torch.tensor([170.0, 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)  # err 10.0 > 7.9
        _, d_ok = slm.clean_single_thing_motion(v, fg, stiff_models=[m_ok], t_ref=0.5)
        self.assertFalse(d_ok["stiff_fallback_no_good"], "Speed-aware stiff gate wrongly rejected err=6.0 at |v|=160")
        _, d_bad = slm.clean_single_thing_motion(v, fg, stiff_models=[m_bad], t_ref=0.5)
        self.assertTrue(d_bad["stiff_fallback_no_good"], "Speed-aware stiff gate wrongly accepted err=10.0 at |v|=160")

        # Corrupt/non-finite stiff models dropped cleanly
        m_nan = torch.tensor([float("nan"), 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        m_inf = torch.tensor([float("inf"), 0.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        mm_c, d_c = slm.clean_single_thing_motion(v, fg, stiff_models=[m_ok, m_nan, m_inf], t_ref=0.5)
        self.assertTrue(torch.isfinite(mm_c).all())
        self.assertEqual(d_c["n_stiff_models_input"], 3)
        self.assertEqual(d_c["n_stiff_models_dropped"], 2)
        self.assertEqual(d_c["n_stiff_models"], 1)

    def test_api_validation_helpers_and_compute_diagnostics_false(self) -> None:
        """Verify shape/param validation, custom xyh, safe_back_half/coords, compute_diagnostics=False, return_frame_motion."""
        m = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        # m.shape != (grid.H, grid.W) raises ValueError
        with self.assertRaises(ValueError):
            slm.safe_back_lookback(torch.zeros((2, self.H + 2, self.W)), 0.5, self.grid)

        # clean_single_thing_motion validates shapes & finite fine_sig >= 0
        fg = torch.ones((self.H, self.W), dtype=torch.bool, device=CPU)
        with self.assertRaises(ValueError):
            slm.clean_single_thing_motion(m, torch.ones((self.H + 1, self.W), dtype=torch.bool))
        with self.assertRaises(ValueError):
            slm.clean_single_thing_motion(m, fg, weight=torch.ones((self.H, self.W + 1)))
        with self.assertRaises(ValueError):
            slm.clean_single_thing_motion(m, fg, o={"fine": -1.0})
        with self.assertRaises(ValueError):
            slm.clean_single_thing_motion(m, fg, o={"fine": float("nan")})

        # Custom xyh_x, xyh_y on arbitrary non-grid coordinates
        cx, cy = self.W / 2.0, self.H / 2.0
        A = torch.tensor([[0.2, -0.3], [0.3, 0.2]], dtype=torch.float32, device=CPU)
        v0 = torch.tensor([3.0, -2.0], dtype=torch.float32, device=CPU)
        ma = _make_affine_field(A, v0, self.grid.X, self.grid.Y, cx, cy)
        xq = torch.tensor([[20.25, 32.75], [40.1, 45.6]], dtype=torch.float32, device=CPU)
        yq = torch.tensor([[15.5, 24.25], [30.0, 33.8]], dtype=torch.float32, device=CPU)
        xs_c, ys_c = _analytic_affine_inverse(A, v0, xq, yq, cx, cy, 0.5)
        xo_c, yo_c, _ = slm.safe_back_lookback(ma, 0.5, self.grid, xyh_x=xq, xyh_y=yq)
        self.assertEqual(tuple(xo_c.shape), tuple(xq.shape))
        self.assertLess(float(torch.hypot(xo_c - xs_c, yo_c - ys_c).max().item()), 1e-4)

        # safe_back_half and safe_back_coords helpers
        self.assertTrue(hasattr(slm, "safe_back_half"))
        self.assertTrue(hasattr(slm, "safe_back_coords"))
        xh, yh, _ = slm.safe_back_half(ma, 0.5, self.grid)
        xs_h, ys_h = _analytic_affine_inverse(A, v0, self.grid.X, self.grid.Y, cx, cy, 0.5)
        int_h = (xs_h > 2.0) & (xs_h < self.W - 2.0) & (ys_h > 2.0) & (ys_h < self.H - 2.0)
        int_h &= (self.grid.X > 2.0) & (self.grid.X < self.W - 2.0) & (self.grid.Y > 2.0) & (self.grid.Y < self.H - 2.0)
        self.assertEqual(tuple(xh.shape), (self.H, self.W))
        self.assertLess(float(torch.hypot(xh - xs_h, yh - ys_h)[int_h].max().item()), 1e-4)
        xc, yc = slm.safe_back_coords(ma, 0.5, self.grid)
        xb_ref, yb_ref, _ = slm.safe_back_lookback(ma, 0.5, self.grid)
        self.assertTrue(torch.allclose(xc, xb_ref, atol=1e-6))
        self.assertTrue(torch.allclose(yc, yb_ref, atol=1e-6))

        # compute_diagnostics=False yields identical numerical outputs across entrypoints
        xo_nd, yo_nd, d_nd = slm.safe_back_lookback(ma, 0.5, self.grid, compute_diagnostics=False)
        self.assertTrue(torch.equal(xo_nd, xb_ref) and torch.equal(yo_nd, yb_ref))
        self.assertIsInstance(d_nd, dict)
        fg4_P = torch.zeros((2 * self.H, 2 * self.W), dtype=torch.bool, device=CPU)
        p0 = slm.safe_paste_b_lookback(ma, 0.5, fg4_P, self.grid, compute_diagnostics=True)
        p1 = slm.safe_paste_b_lookback(ma, 0.5, fg4_P, self.grid, compute_diagnostics=False)
        self.assertTrue(torch.equal(p0[0], p1[0]) and torch.equal(p0[1], p1[1]))
        self.assertTrue(torch.equal(p0[2], p1[2]) and torch.equal(p0[3], p1[3]))
        c0, _ = slm.clean_single_thing_motion(ma, fg, t_ref=0.5, compute_diagnostics=True)
        c1, _ = slm.clean_single_thing_motion(ma, fg, t_ref=0.5, compute_diagnostics=False)
        self.assertTrue(torch.equal(c0, c1))
        f0 = slm.clean_thing_motion_field(ma, -ma, fg, t_ref=0.5, compute_diagnostics=True)
        f1 = slm.clean_thing_motion_field(ma, -ma, fg, t_ref=0.5, compute_diagnostics=False)
        self.assertTrue(torch.equal(f0[0], f1[0]) and torch.equal(f0[1], f1[1]))

        # apply_clean_thing_motion_from_cut(..., return_frame_motion=True)
        cut = _make_synthetic_cut_state(self.H, self.W, ma, -ma, fg, sc=10.0)
        I_frame = torch.zeros((3, self.H, self.W), dtype=torch.float32, device=CPU)
        switches = {"thing_outlier_rule": True, "bg_no_vote_in_thing": True, "thing_stiff_referee": True}
        ftm, d_cut = slm.apply_clean_thing_motion_from_cut(
            cut, I_frame, None, None, switches, self.grid, CPU, dict(ops.PLAIN_D0), return_frame_motion=True
        )
        self.assertIsInstance(ftm, FrameThingMotion)
        self.assertTrue(torch.isfinite(ftm.ma).all() and torch.isfinite(ftm.mb).all())
        for k in ("thrown_pct_a", "thrown_pct_b", "stiff_b_irls_fallback_count", "input_nonfinite_count", "card_ms_basis"):
            self.assertIn(k, d_cut, f"Missing apply_clean diag key {k!r}")

    def test_return_masks_match_percentages_exactly(self) -> None:
        m = _make_positive_cliff_field(self.H, self.W, slope=25.25, v_lim=65.0, x_center=32.25)
        _, _, diag = slm.safe_back_lookback(m, 0.5, self.grid, return_masks=True)
        self.assertIn("damped_mask", diag)
        self.assertIn("unconverged_mask", diag)
        self.assertIn("discont_mask", diag)
        dm = diag["damped_mask"]
        um = diag["unconverged_mask"]
        disc = diag["discont_mask"]
        self.assertEqual(dm.dtype, torch.bool)
        self.assertEqual(um.dtype, torch.bool)
        self.assertEqual(disc.dtype, torch.bool)
        self.assertEqual(tuple(dm.shape), (2 * self.H, 2 * self.W))
        self.assertEqual(tuple(um.shape), (2 * self.H, 2 * self.W))
        self.assertEqual(tuple(disc.shape), (2 * self.H, 2 * self.W))
        self.assertTrue(dm.any(), "Cliff field must trigger damped_mask.any()")
        self.assertTrue(disc.any(), "Cliff field must trigger discont_mask.any()")
        total = float(2 * self.H * 2 * self.W)
        self.assertAlmostEqual(diag["damped_pct"], 100.0 * float(dm.sum().item()) / total, places=4)
        self.assertAlmostEqual(diag["unconverged_pct"], 100.0 * float(um.sum().item()) / total, places=4)
        for k in ("exact_newton_pct", "lm_pct", "iter_nonfinite_pct", "card_ms_basis"):
            self.assertIn(k, diag, f"Missing diag key {k!r}")

    def test_empty_and_single_pixel_fg_do_not_crash_or_nan(self) -> None:
        v = torch.randn((2, self.H, self.W), dtype=torch.float32, device=CPU) * 5.0
        fg_empty = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        fg_one = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        fg_one[self.H // 2, self.W // 2] = True
        for name, fg in (("empty", fg_empty), ("single_pixel", fg_one)):
            with self.subTest(fg=name):
                mm, diag = slm.clean_single_thing_motion(v, fg, t_ref=0.5)
                self.assertEqual(tuple(mm.shape), tuple(v.shape))
                self.assertTrue(torch.isfinite(mm).all(), f"{name} fg produced NaN/Inf")
                self.assertIn(diag["card_form"], settings.VALID_CARD_FORMS)
                self.assertGreater(diag["card_ms_est"], 0.0)

    def test_stiff_fallback_no_good_flag_is_honest(self) -> None:
        """When stiff_models have zero 'good' pixels near v, stiff_fallback_no_good MUST be True."""
        v = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        v[0].fill_(100.0)
        fg = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        fg[8:40, 8:56] = True
        # Stiff model is 100 px away from v -> zero good pixels
        bad_model = torch.tensor([-50.0, 50.0, 0.0, 0.0], dtype=torch.float32, device=CPU)
        mm, diag = slm.clean_single_thing_motion(v, fg, stiff_models=[bad_model], t_ref=0.5)
        self.assertTrue(torch.isfinite(mm).all())
        self.assertTrue(
            diag["stiff_fallback_no_good"],
            "Expected stiff_fallback_no_good=True when stiff_models has zero good pixels",
        )

    def test_jfa_nearest_source_extrapolate_no_averaging(self) -> None:
        """Two opposing velocities (-60 on left, +70 on right): JFA copies exact nearest value, never +5 midpoint."""
        mm = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        valid = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        valid[:, 10] = True
        mm[0, :, 10] = -60.0
        mm[1, :, 10] = 3.0
        valid[:, 50] = True
        mm[0, :, 50] = 70.0
        mm[1, :, 50] = -7.0

        # Negative control: pyramid fill averages -60 and +70 to ~+5 in the middle!
        filled = ops.fill(mm, valid.float(), 1e-3)
        mid_avg_bad = int(((filled[0] - 5.0).abs() < 20.0).sum().item())
        self.assertGreater(mid_avg_bad, 100, "Negative control failed: ops.fill did not average opposing values")

        ext = slm.jfa_nearest_source_extrapolate(mm, valid)
        self.assertTrue(torch.isfinite(ext).all())
        # Zero pixels should lie anywhere near the midpoint +5.0
        mid_avg_ok = int(((ext[0] - 5.0).abs() < 20.0).sum().item())
        self.assertEqual(mid_avg_ok, 0, f"JFA produced {mid_avg_ok} averaged pixels near +5 midpoint!")
        # Exact values preserved on left/right sides of Voronoi bisector x=30
        self.assertTrue(torch.allclose(ext[0, :, :29], torch.full((self.H, 29), -60.0)))
        self.assertTrue(torch.allclose(ext[0, :, 32:], torch.full((self.H, self.W - 32), 70.0)))

    def test_jfa_2d_voronoi_no_averaging(self) -> None:
        """Four 2D corner seeds copy exact nearest-source vectors with zero cross-seed averaging."""
        mm = torch.zeros((2, self.H, self.W), dtype=torch.float32, device=CPU)
        valid = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        seeds = [
            (8, 8, (-60.0, -40.0)),
            (8, self.W - 9, (70.0, -40.0)),
            (self.H - 9, 8, (-60.0, 50.0)),
            (self.H - 9, self.W - 9, (70.0, 50.0)),
        ]
        for r, c, (vx, vy) in seeds:
            valid[r, c] = True
            mm[0, r, c] = vx
            mm[1, r, c] = vy
        ext = slm.jfa_nearest_source_extrapolate(mm, valid)
        self.assertTrue(torch.isfinite(ext).all())
        # Every pixel must EXACTLY equal one of the 4 seed vectors (zero interpolation/averaging!)
        matches = torch.zeros((self.H, self.W), dtype=torch.bool, device=CPU)
        for _, _, (vx, vy) in seeds:
            matches |= (ext[0] == vx) & (ext[1] == vy)
        self.assertTrue(matches.all(), "2D JFA produced averaged/non-seed values")
        # Quadrants strictly away from bisectors map to their own corner seed
        self.assertTrue((ext[0, : self.H // 2 - 2, : self.W // 2 - 2] == -60.0).all())
        self.assertTrue((ext[1, : self.H // 2 - 2, : self.W // 2 - 2] == -40.0).all())
        self.assertTrue((ext[0, self.H // 2 + 2 :, self.W // 2 + 2 :] == 70.0).all())
        self.assertTrue((ext[1, self.H // 2 + 2 :, self.W // 2 + 2 :] == 50.0).all())


# ---------------------------------------------------------------------------
# Test 4: Real-field READ-ONLY CPU validation on cached Jockey_593 & B21 data
# ---------------------------------------------------------------------------
class Test4RealCachedFieldsCPU(unittest.TestCase):
    def _crop_interior_moderate_cliff(
        self, v: torch.Tensor, patch_sz: int, lo_g: float = 20.0, hi_g: float = 35.0
    ) -> Tuple[torch.Tensor, Tuple[int, int]]:
        """Select an interior crop centered on a 20-35 px/px cliff with minimal local velocity norm
        so most pixels actually have in-bounds fixed points (no border-clamped crop illusion)."""
        H, W = v.shape[-2:]
        half = patch_sz // 2
        dx = (v[:, :, 1:] - v[:, :, :-1]).norm(dim=0)
        dy = (v[:, 1:, :] - v[:, :-1, :]).norm(dim=0)
        score = torch.zeros((H, W), dtype=torch.float32)
        score[:, :-1] = torch.maximum(score[:, :-1], dx)
        score[:-1, :] = torch.maximum(score[:-1, :], dy)
        cand = (score >= lo_g) & (score <= hi_g)
        cand[:half, :] = False
        cand[H - half :, :] = False
        cand[:, :half] = False
        cand[:, W - half :] = False
        if cand.any():
            v_norm = v.norm(dim=0)
            masked_norm = torch.where(cand, v_norm, torch.full_like(v_norm, float("inf")))
            flat_idx = int(masked_norm.argmin().item())
        else:
            sub = score[half : H - half, half : W - half]
            fi = int(sub.argmax().item())
            ry, rx = divmod(fi, W - 2 * half)
            flat_idx = (ry + half) * W + (rx + half)
        cy, cx = divmod(flat_idx, W)
        y0 = max(0, min(H - patch_sz, cy - half))
        x0 = max(0, min(W - patch_sz, cx - half))
        return v[:, y0 : y0 + patch_sz, x0 : x0 + patch_sz].contiguous(), (cy, cx)

    def _run_real_field_check(self, label: str, patch: torch.Tensor, center: Tuple[int, int]) -> None:
        pH, pW = patch.shape[-2:]
        grid = ops.get_grid(pH, pW, CPU)
        t = 0.5
        fg = torch.ones((pH, pW), dtype=torch.bool, device=CPU)

        # Build physically honest masks at full-res (2*pH, 2*pW):
        #  - interior: both Xh and one-step lookback Xh - t*v(Xh) stay strictly inside [4, pW-4] x [4, pH-4]
        v_at_xh = ops.bil(patch, grid.Xh, grid.Yh)
        x_est = grid.Xh - t * v_at_xh[0]
        y_est = grid.Yh - t * v_at_xh[1]
        margin = 4.0
        interior = (
            (grid.Xh > margin) & (grid.Xh < pW - margin)
            & (grid.Yh > margin) & (grid.Yh < pH - margin)
            & (x_est > margin) & (x_est < pW - margin)
            & (y_est > margin) & (y_est < pH - margin)
        )
        #  - smooth_inbounds: interior AND local half-res gradient norm well inside contraction bound
        hi_bound = 13.0 / (7.0 * t)
        dx_h = (patch[:, :, 1:] - patch[:, :, :-1]).norm(dim=0)
        dy_h = (patch[:, 1:, :] - patch[:, :-1, :]).norm(dim=0)
        g_h = torch.zeros((pH, pW), dtype=torch.float32)
        g_h[:, :-1] = torch.maximum(g_h[:, :-1], dx_h)
        g_h[:, 1:] = torch.maximum(g_h[:, 1:], dx_h)
        g_h[:-1, :] = torch.maximum(g_h[:-1, :], dy_h)
        g_h[1:, :] = torch.maximum(g_h[1:, :], dy_h)
        # Smooth within a 4-px radius along the ENTIRE segment from Xh to x_est (coherent smooth motion sheet)
        # so pixels jumping across an occlusion wall between two separate smooth regions are NOT misclassified.
        smooth_h = (g_h < hi_bound * 0.5).float()
        smooth_h = ((-torch.nn.functional.max_pool2d(-smooth_h[None, None], 9, 1, 4)[0, 0]) > 0.5).float()
        smooth_inbounds = interior.clone()
        for alpha in (0.0, 0.25, 0.5, 0.75, 1.0):
            xs_k = grid.Xh + alpha * (x_est - grid.Xh)
            ys_k = grid.Yh + alpha * (y_est - grid.Yh)
            smooth_inbounds &= ops.bil(smooth_h[None], xs_k, ys_k)[0] > 0.99
            if alpha > 0.0:
                v_k = ops.bil(patch, xs_k, ys_k)
                smooth_inbounds &= ops.like(v_at_xh, v_k)

        # Baseline unprotected ops.back
        xb_bad, yb_bad = ops.back(patch, t, grid)
        res_bad = _independent_fp_residual(patch, xb_bad, yb_bad, t, grid)

        # Clean with is_already_smoothed=True
        raw_cliffs = _independent_cliff_count(patch, t_ref=t, mask=fg)
        patch_clean, cdiag = slm.clean_single_thing_motion(
            patch, fg, is_already_smoothed=True, t_ref=t
        )
        clean_cliffs = _independent_cliff_count(patch_clean, t_ref=t, mask=fg)
        self.assertGreater(raw_cliffs, 0, f"{label}: fixture must contain cliffs")
        self.assertLess(
            clean_cliffs,
            raw_cliffs,
            f"{label}: patch_clean failed independent cliff drop ({clean_cliffs} vs raw {raw_cliffs})",
        )
        # Smooth-interior preservation of patch_clean
        smooth_core_h = (g_h < hi_bound * 0.25).float()
        smooth_core_h = (-torch.nn.functional.max_pool2d(-smooth_core_h[None, None], 9, 1, 4)[0, 0]) > 0.5
        self.assertTrue(smooth_core_h.any(), f"{label}: smooth half-res interior core is empty")
        smooth_clean_drift = float((patch_clean - patch)[:, smooth_core_h].norm(dim=0).max().item())
        self.assertLess(
            smooth_clean_drift,
            0.5,
            f"{label}: patch_clean altered smooth coherent interior by {smooth_clean_drift:.4f} px >= 0.5",
        )

        # Safe lookback on raw field AND cleaned field
        xb_raw, yb_raw, d_raw = slm.safe_back_lookback(patch, t, grid)
        res_safe_raw = _independent_fp_residual(patch, xb_raw, yb_raw, t, grid)
        xb_clean, yb_clean, d_clean = slm.safe_back_lookback(patch_clean, t, grid)
        res_safe_clean = _independent_fp_residual(patch_clean, xb_clean, yb_clean, t, grid)

        # Honest full-frame residual diagnostic consistency
        indep_unconv_all = 100.0 * float((res_safe_raw >= slm.UNCONVERGED_RES_PX).float().mean().item())
        self.assertAlmostEqual(
            d_raw["unconverged_pct"],
            indep_unconv_all,
            delta=0.1,
            msg=f"{label}: diag unconverged_pct={d_raw['unconverged_pct']:.3f} vs independent {indep_unconv_all:.3f}",
        )
        indep_unconv_clean_all = 100.0 * float((res_safe_clean >= slm.UNCONVERGED_RES_PX).float().mean().item())
        self.assertAlmostEqual(
            d_clean["unconverged_pct"],
            indep_unconv_clean_all,
            delta=0.1,
            msg=f"{label}: clean diag unconverged_pct={d_clean['unconverged_pct']:.3f} vs indep {indep_unconv_clean_all:.3f}",
        )

        # Summary metrics on ALL pixels and strictly INTERIOR non-clipped pixels
        bad_all_max = float(res_bad.max().item())
        bad_all_p99 = float(res_bad.quantile(0.99).item())
        bad_all_unconv = 100.0 * float((res_bad >= slm.UNCONVERGED_RES_PX).float().mean().item())
        ok_all_max = float(res_safe_raw.max().item())
        ok_all_p99 = float(res_safe_raw.quantile(0.99).item())

        self.assertTrue(interior.any(), f"{label}: no interior non-clipped pixels found")
        rb_int = res_bad[interior]
        ro_int = res_safe_raw[interior]
        rc_int = res_safe_clean[interior]
        bad_int_max = float(rb_int.max().item())
        bad_int_p99 = float(rb_int.quantile(0.99).item())
        bad_int_unconv = 100.0 * float((rb_int >= slm.UNCONVERGED_RES_PX).float().mean().item())
        ok_int_max = float(ro_int.max().item())
        ok_int_p99 = float(ro_int.quantile(0.99).item())
        ok_int_unconv = 100.0 * float((ro_int >= slm.UNCONVERGED_RES_PX).float().mean().item())
        cl_int_p99 = float(rc_int.quantile(0.99).item())
        cl_int_unconv = 100.0 * float((rc_int >= slm.UNCONVERGED_RES_PX).float().mean().item())

        smooth_max = float(res_safe_raw[smooth_inbounds].max().item()) if smooth_inbounds.any() else 0.0
        smooth_clean_max = float(res_safe_clean[smooth_inbounds].max().item()) if smooth_inbounds.any() else 0.0
        print(
            f"[REAL-CPU {label}] center={center} shape={pH}x{pW} "
            f"max_j={cdiag['max_jacobian_before']:.2f}->{cdiag['max_jacobian_after']:.2f} "
            f"cliffs={raw_cliffs}->{clean_cliffs} (diag {cdiag['cliff_pixels_before']}->{cdiag['cliff_pixels_after']}) | "
            f"ALL ops.back(max={bad_all_max:.2f},p99={bad_all_p99:.2f},unconv={bad_all_unconv:.2f}%) "
            f"vs safe(max={ok_all_max:.2f},p99={ok_all_p99:.2f},unconv={indep_unconv_all:.2f}%) | "
            f"INT({int(interior.sum().item())}px) ops.back(max={bad_int_max:.2f},p99={bad_int_p99:.2f},unconv={bad_int_unconv:.2f}%) "
            f"vs safe_raw(p99={ok_int_p99:.2f},unconv={ok_int_unconv:.2f}%) "
            f"vs safe_clean(p99={cl_int_p99:.2f},unconv={cl_int_unconv:.2f}%) | "
            f"SMOOTH({int(smooth_inbounds.sum().item())}px) raw={smooth_max:.4f}px clean={smooth_clean_max:.4f}px drift={smooth_clean_drift:.4f}px"
        )

        self.assertTrue(torch.isfinite(patch_clean).all(), f"{label}: cleaned patch has NaN/Inf")
        self.assertTrue(torch.isfinite(xb_raw).all() and torch.isfinite(yb_raw).all(), f"{label}: safe_back(raw) has NaN/Inf")
        self.assertTrue(torch.isfinite(xb_clean).all() and torch.isfinite(yb_clean).all(), f"{label}: safe_back(clean) has NaN/Inf")
        # Strict superiority over unprotected ops.back on real interior non-clipped pixels
        self.assertLess(
            ok_int_p99,
            bad_int_p99,
            f"{label}: safe_back interior p99 ({ok_int_p99:.3f}) did not beat ops.back ({bad_int_p99:.3f})",
        )
        self.assertLess(
            ok_int_unconv,
            bad_int_unconv,
            f"{label}: safe_back interior unconverged_pct ({ok_int_unconv:.2f}%) did not beat ops.back ({bad_int_unconv:.2f}%)",
        )
        self.assertLessEqual(
            ok_int_max,
            bad_int_max + 1e-4,
            f"{label}: safe_back interior max ({ok_int_max:.3f}) degraded vs ops.back ({bad_int_max:.3f})",
        )
        # patch_clean -> safe_back_lookback strictly beats ops.back, stays in the safe_raw half
        # of [safe_raw, ops.back] on both p99 and unconv, and preserves/improves at least one
        # metric vs raw safe_back (erasing fake ramp roots on uncleaned flow outliers can sharpen
        # a single step without degrading smooth coherent regions, which stay < 0.5 px below).
        self.assertLess(
            cl_int_p99,
            bad_int_p99,
            f"{label}: safe_back(clean) interior p99 ({cl_int_p99:.3f}) did not beat ops.back ({bad_int_p99:.3f})",
        )
        self.assertLess(
            cl_int_unconv,
            bad_int_unconv,
            f"{label}: safe_back(clean) interior unconv ({cl_int_unconv:.2f}%) did not beat ops.back ({bad_int_unconv:.2f}%)",
        )
        mid_p99 = 0.5 * (ok_int_p99 + bad_int_p99)
        mid_unconv = 0.5 * (ok_int_unconv + bad_int_unconv)
        self.assertLess(
            cl_int_p99,
            mid_p99,
            f"{label}: safe_back(clean) interior p99 ({cl_int_p99:.3f}) drifted past midpoint ({mid_p99:.3f})",
        )
        self.assertLess(
            cl_int_unconv,
            mid_unconv,
            f"{label}: safe_back(clean) interior unconv ({cl_int_unconv:.2f}%) drifted past midpoint ({mid_unconv:.2f}%)",
        )
        self.assertTrue(
            (cl_int_p99 <= ok_int_p99 + 1e-4) or (cl_int_unconv <= ok_int_unconv + 1e-4),
            f"{label}: safe_back(clean) did not preserve/improve either p99 ({cl_int_p99:.3f} vs {ok_int_p99:.3f}) "
            f"or unconv ({cl_int_unconv:.2f}% vs {ok_int_unconv:.2f}%)",
        )
        # On the genuinely smooth, coherent, in-bounds subset, residual MUST be < 0.5 px (never vacuous!)
        self.assertGreater(int(smooth_inbounds.sum().item()), 0, f"{label}: coherent smooth sheet subset is empty")
        self.assertLess(
            smooth_max,
            0.5,
            f"{label}: smooth in-bounds subset max residual={smooth_max:.4f} >= 0.5 px",
        )
        self.assertLess(
            smooth_clean_max,
            0.5,
            f"{label}: cleaned smooth in-bounds subset max residual={smooth_clean_max:.4f} >= 0.5 px",
        )

    def test_synthetic_ghost_root_rejected_cpu(self) -> None:
        """Verify safe_back_lookback triggers cross_seam/is_ghost when probing across a seam
        into an orientation-reversing fold (det_c <= 0.0), rejects jumping into the fold,
        and converges cleanly on the contractive plateau."""
        h, w = 24, 64
        grid = ops.get_grid(h, w, CPU)
        t_val = 0.5
        # 1D x-motion field (pixel centers at x = arange(w) + 0.5):
        #   - right contractive plateau (x >= 16.5): m_x = 6.0 (det = 1.0 > 0, rho = 0.0 < 1.0).
        #   - orientation-reversing fold (11.5 <= x < 16.5): linear ramp from 26.0 down to 6.0
        #     (slope dm_x/dx = -4.0 -> det_c = 1 + 0.5 * (-4.0) = -1.0 <= 0.0).
        #   - left plateau (x < 11.5): m_x = 26.0.
        # For near-seam plateau queries (Xh in [17.0, 18.5]), bv=(6.0,0) is contractive and
        # the initial Newton step (Xh - 3.0) / relaxed FP step (Xh - 2.1) probe directly across
        # x = 16 into the det_c <= 0.0 fold where ~ops.like(vc_s, bv_safe) holds.
        m = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)
        xs = torch.arange(w, dtype=torch.float32, device=CPU) + 0.5
        mx = torch.clamp(6.0 + 4.0 * (16.5 - xs), min=6.0, max=26.0)
        m[0, :, :] = mx[None, :]
        xo, yo, diag = slm.safe_back_lookback(m, t_val, grid, n=8, return_masks=True, compute_diagnostics=True)

        # Near-seam plateau queries MUST trigger discontinuity/ghost detection and refuse the fold.
        seam_mask = (grid.Xh >= 17.5) & (grid.Xh <= 18.5) & (grid.Yh >= 4.0) & (grid.Yh <= h - 4.0)
        self.assertGreater(int(seam_mask.sum().item()), 0)
        self.assertTrue(torch.isfinite(xo[seam_mask]).all() and torch.isfinite(yo[seam_mask]).all())
        self.assertTrue(
            bool(diag["discont_mask"][seam_mask].any().item()),
            "Expected near-seam plateau queries to trigger cross_seam/discont_mask when probing the fold",
        )
        # On a C0 ramp with slope -4.0 starting at x = 16.5, ops.like(vc, (6.0, 0))
        # holds across the exact transition band of width (2.0 + 0.04 * 6.0) / 4.0 = 0.56 px
        # down to x_seam = 15.94; cross_seam/is_ghost (which is ops.like-gated by contract)
        # MUST reject any jump past x_seam into the orientation-reversing fold.
        x_like_seam = 16.5 - (2.0 + 0.04 * 6.0) / 4.0
        self.assertTrue(
            bool((xo[seam_mask] >= x_like_seam).all().item()),
            f"Near-seam pixel jumped past ops.like seam ({x_like_seam:.3f}) into ghost fold: min_x={float(xo[seam_mask].min().item()):.3f}",
        )

        # Far-right plateau pixels stay on the contractive branch and converge to Xh - t * 6.0.
        plat_mask = (grid.Xh >= 22.0) & (grid.Xh <= 48.0) & (grid.Yh >= 4.0) & (grid.Yh <= h - 4.0)
        self.assertGreater(int(plat_mask.sum().item()), 0)
        expected_x = grid.Xh[plat_mask] - t_val * 6.0
        max_err = float((xo[plat_mask] - expected_x).abs().max().item())
        self.assertLess(max_err, 1e-3, f"Plateau failed to converge to nearby root: max_err={max_err:.6f}")

    def test_synthetic_steep_seam_true_ghost_root_rejected_with_negative_control_cpu(self) -> None:
        """Steep ~ops.like discontinuity onto a det_c <= 0 fold containing an EXACT zero-residual
        ghost root: safe_back_lookback MUST reject jumping across the seam into the ghost root
        (staying >= 16.5), while the same-input negative control with ops.like patched to True
        (disabling cross_seam/is_ghost) genuinely jumps across x = 16.5 into the ghost root."""
        h, w = 24, 64
        grid = ops.get_grid(h, w, CPU)
        t_val = 0.5
        # Right contractive plateau (xs >= 16.5): m_x = 6.0 (det = +1.0).
        # Left orientation-reversing fold (xs < 16.5): immediate jump to m_x = 2.0 at xs = 15.5,
        # ramping steeply downward with slope dm_x/dx = -6.0 (det_c = 1 + 0.5*(-6.0) = -2.0 <= 0.0):
        #   m_x(x) = 2.0 - 6.0 * (x - 15.5) = 95.0 - 6.0 * x for x <= 15.5.
        # Note |m_x(15.5) - 6.0| = 4.0 > tol(6.0)=2.24 (~ops.like across x = 16.5!).
        # For query Xh = 18.0: on the fold (x <= 15.5), fixed-point equation
        #   x + 0.5 * (95.0 - 6.0 * x) = 18.0  =>  -2.0 * x = -29.5  =>  x_ghost = 14.75!
        # At x_ghost = 14.75: m_x = 6.5 (det_c = -2.0 <= 0.0), residual r(14.75) = 0.000 px!
        # Wait: ensure ~ops.like AT x_ghost too! Put right plateau m_x = 6.0 and fold
        # m_x(x) = 14.0 - 6.0 * (x - 14.5) for x <= 15.5 -> at x = 15.5, m_x = 8.0? No, use
        # m_x(x) = 14.0 + 6.0 * (15.5 - x) for x <= 15.5 (slope -6.0, det_c = -2.0):
        #   At x = 15.5: m_x = 14.0 (|14 - 6| = 8.0 >> 2.24, ~ops.like!).
        #   For Xh = 22.5? Wait: on plateau Xh - 3 = 19.5 is a root; pick Xh = 19.0?
        #   Check r(x) = Xh - 0.5*(14 + 6*(15.5 - x)) - x = Xh - 53.5 + 2*x = 0 => x_ghost = (53.5 - Xh)/2.
        #   For Xh = 18.5: x_ghost = 17.5 (outside fold). We need x_ghost < 15.5 AND no root >= 16.5!
        #   For no root >= 16.5, need Xh - 3.0 < 16.5 => Xh < 19.5 (say Xh = 18.5).
        #   At Xh = 18.5, x_ghost = 14.5 requires t * m_x(14.5) = 18.5 - 14.5 = 4.0 => m_x(14.5) = 8.0?
        #   Wait |8.0 - 6.0| = 2.0 < 2.24! Use plateau m_x = 12.0 (t*m = 6.0, tol = 2.48)!
        #   For Xh = 19.0: plateau has Xh - 6.0 = 13.0 < 16.5 (NO contractive root on >= 16.5!).
        #   On fold x <= 15.5: m_x(x) = 20.0 + 6.0 * (15.5 - x) -> at x = 15.5 m_x = 20.0 (|20-12|=8 >> 2.48).
        #   Even cleaner: m_x(x) = 2.0 + 6.0 * (15.5 - x) -> at x = 15.5 m_x = 2.0 (|2-12|=10 >> 2.08!).
        #   Then r(x) = Xh - 0.5*(2.0 + 6.0*(15.5 - x)) - x = Xh - 47.5 + 2.0*x = 0 => x_ghost = (47.5 - Xh)/2.
        #   Wait: at Xh = 19.5, x_ghost = 14.0 -> m_x(14.0) = 11.0 (close to 12.0).
        #   Instead set m_x(x) = -4.0 + 6.0 * (15.5 - x) for x <= 15.5 (slope -6.0, det_c = -2.0 <= 0.0):
        #   For Xh = 19.5: x_ghost = (44.5 - 19.5)/2 = 12.5? Let's verify:
        #   r(x) = 19.5 - 0.5*(-4.0 + 6.0*(15.5 - x)) - x = 19.5 - (-2.0 + 46.5 - 3x) - x = -25.0 + 2x = 0 => x_ghost = 12.5!
        #   Check m_x(12.5) = -4.0 + 6.0*3.0 = 14.0? Wait |14 - 12| = 2.0!
        #   Notice why: at ANY root x_ghost < 16.5 for Xh = 19.5, m_x(x_ghost) = (Xh - x_ghost) / 0.5 = 2*(19.5 - x_ghost)!
        #   At x_ghost = 11.5: m_x(11.5) = 2*(19.5 - 11.5) = 16.0 -> |16.0 - 12.0| = 4.0 > tol(12.0)=2.48 (~ops.like!).
        #   So pick m_x(x) = 16.0 - 6.0 * (x - 11.5) = 85.0 - 6.0 * x for x <= 15.5 (clamped to [-8, 40])!
        #   Wait at x = 15.5: m_x = -8.0 (|(-8)-12|=20 >> 2.48). At x = 11.5: m_x = 16.0 (|16-12|=4.0 > 2.48, ~ops.like!).
        #   AND initial Newton step from Xh = 19.5 lands at 19.5 - 6.0 = 13.5 where m_x = 4.0 (|4-12|=8 >> 2.16, ~ops.like, det_c = -2.0)!
        #   AND at x = 11.5, r(11.5) = 19.5 - 0.5 * 16.0 - 11.5 = 0.0 EXACTLY!
        m = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)
        xs = torch.arange(w, dtype=torch.float32, device=CPU) + 0.5
        fold_mx = torch.clamp(16.0 - 6.0 * (xs - 11.5), min=-8.0, max=40.0)
        mx = torch.where(xs >= 16.5, torch.full_like(xs, 12.0), fold_mx)
        m[0, :, :] = mx[None, :]

        xo_safe, yo_safe, diag_safe = slm.safe_back_lookback(
            m, t_val, grid, n=8, return_masks=True, compute_diagnostics=True
        )
        # Negative control on the EXACT SAME field: disable cross_seam/is_ghost by making ops.like always True.
        with mock.patch.object(ops, "like", side_effect=lambda a, b, k=1.0: torch.ones(a.shape[-2:], dtype=torch.bool, device=a.device)):
            xo_unprotected, _yo_unprotected, _diag_unprotected = slm.safe_back_lookback(
                m, t_val, grid, n=8, return_masks=True, compute_diagnostics=True
            )

        q_mask = (grid.Xh >= 19.0) & (grid.Xh <= 20.0) & (grid.Yh >= 4.0) & (grid.Yh <= h - 4.0)
        self.assertGreater(int(q_mask.sum().item()), 0)
        self.assertTrue(bool(diag_safe["discont_mask"][q_mask].any().item()))
        # Protected solver MUST refuse jumping across the steep seam into the det_c <= 0 ghost fold.
        self.assertTrue(
            bool((xo_safe[q_mask] >= 16.5).all().item()),
            f"safe_back_lookback jumped across steep seam into ghost fold: min_x={float(xo_safe[q_mask].min().item()):.3f}",
        )
        # Negative control MUST actually fall into the ghost root inside the fold (< 15.0) on the same input.
        self.assertTrue(
            bool((xo_unprotected[q_mask] < 15.0).any().item()),
            f"Negative control did not fall into ghost root (min_x={float(xo_unprotected[q_mask].min().item()):.3f})",
        )

    def test_real_jockey_593_cpu(self) -> None:
        self.assertTrue(os.path.exists(JOCKEY_PATH), f"Missing real cached field: {JOCKEY_PATH}")
        data = torch.load(JOCKEY_PATH, map_location="cpu", weights_only=False)
        for key in ("va", "vb"):
            with self.subTest(key=key):
                patch, center = self._crop_interior_moderate_cliff(data[key].float(), patch_sz=256)
                self._run_real_field_check(f"Jockey_593_0:{key}", patch, center)

    def test_real_b21_cpu(self) -> None:
        target = os.path.join(B21_DIR, "B21_1_2.npz")
        self.assertTrue(os.path.exists(target), f"Missing real cached field: {target}")
        z = np.load(target)
        for key in ("fwd", "bwd"):
            with self.subTest(key=key):
                self.assertIn(key, z.files, f"B21_1_2.npz missing {key!r}")
                arr = z[key].astype(np.float32)[..., :2]
                self.assertTrue(np.isfinite(arr).all(), f"B21_1_2.npz:{key} contains non-finite entries")
                v_full = torch.from_numpy(np.transpose(arr, (2, 0, 1)).copy())
                # Run full frame (135x240) so raw cell vectors have maximum in-bounds solvability
                self._run_real_field_check(
                    f"B21_1_2.npz:{key}[full]", v_full, (v_full.shape[1] // 2, v_full.shape[2] // 2)
                )


# ---------------------------------------------------------------------------
# Test 5: AST Lint Check on stations/safe_lookback_motion.py
# ---------------------------------------------------------------------------
class Test5ASTLintSafeLookbackModule(unittest.TestCase):
    def _scan_source(self, src: str, filename: str) -> List[str]:
        import importlib.util
        try:
            from ast_lint_helper import scan_algorithm_source
        except ImportError:
            _hp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ast_lint_helper.py")
            _sp = importlib.util.spec_from_file_location("ast_lint_helper", _hp)
            assert _sp is not None and _sp.loader is not None
            _mod = importlib.util.module_from_spec(_sp)
            _sp.loader.exec_module(_mod)
            scan_algorithm_source = _mod.scan_algorithm_source
        return scan_algorithm_source(src, filename)

    def test_lint_negative_control(self) -> None:
        bad = 'import opt6_pieces\nCLIP = "Jockey"\nPLACE = "B21"\nW = 1920\n'
        viols = self._scan_source(bad, "<synthetic_bad>")
        self.assertGreaterEqual(len(viols), 4, f"Lint negative control missed violations: {viols}")
        # Negative control for underscore-adjacent identifiers (where \b would miss!)
        bad_under = 'clip_Jockey_1 = 0\nplace_B21_x = 0\n'
        viols_under = self._scan_source(bad_under, "<synthetic_bad_underscore>")
        self.assertTrue(any("Jockey" in v for v in viols_under), f"Missed underscore-adjacent clip name: {viols_under}")
        self.assertTrue(any("B21" in v for v in viols_under), f"Missed underscore-adjacent place ID: {viols_under}")

    def test_safe_lookback_motion_passes_ast_lint(self) -> None:
        target = os.path.join(DJ_ROOT, "stations", "safe_lookback_motion.py")
        self.assertTrue(os.path.exists(target), f"Missing target module: {target}")
        with open(target, "r", encoding="utf-8") as fh:
            viols = self._scan_source(fh.read(), os.path.relpath(target, DJ_ROOT))
        self.assertEqual(viols, [], "AST lint violations in safe_lookback_motion.py:\n" + "\n".join(viols))


if __name__ == "__main__":
    unittest.main()
