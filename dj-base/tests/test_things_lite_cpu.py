"""test_things_lite_cpu.py: Pure-CPU unit + negative-control verification suite for stations/things_lite.py.

Strictly pure CPU (CUDA_VISIBLE_DEVICES=-1, OMP_NUM_THREADS=1, MKL_NUM_THREADS=1).
Verifies:
  1. Thin-line survival (Entry #25 #1): synthetic bars of 2, 3, and 4 px width at 0, 45, and 90 deg
     (both 4K-scale and half-res) survive 100% intact under isolated-pixel-only cleanup while truly
     isolated single-pixel noise IS removed, AND an in-test 3x3 majority-pass negative control
     destroys/erodes 2-px bars on the exact same inputs; plus end-to-end Step 4 thin-bar recovery.
  2. Unseen-everywhere `unknown` guard (Entry #25 #2): occluded white-post fixture where ALL
     candidates exceed `3.0 * sc * scale` is marked `unknown` and falls back to scene (never least-bad
     error), while an in-test naive-argmin negative control picks the wrong foreground candidate; plus
     colour-matching rim continuation stays marked `unknown`.
  3. Chaining-drift diagnostics & 0.7x / 1.0x / 1.3x sensitivity sweeps (Entry #25 #3 & #4):
     drifting ramp + multi-object fixture proves largest-piece areas & motion spreads (max-min & p95-p05)
     are accurate, and all three threshold scales shift sensitivity monotonically; plus Step 1
     no-camera 9x9 regional median, hysteresis, trust < 0.5, and NaN safety.
  4. Non-rigid bending motion (Step 3) + Colour-blind Front/Behind motion-boundary order (Step 5)
     + Sparse tile pool overflow visibility (Step 4): bending cloth retains non-rigid gradient while
     rejecting outliers with zero cross-ID/scene bleed (with rigid negative control); colour-blind
     front/behind distinguishes front vs behind without colour cues and marks undecided (OOB, bar,
     missing neighbour, tangential) visibly with thing-before-scene default; tight tile cap triggers
     exact non-zero visible overflow counter.
  5. Zero clip names / place IDs / hardcoded sizes / numpy/cv2 AST check on things_lite.py +
     metadata contract parity (`card_form="outline tiles"`, `card_ms_est=1.3`) + end-to-end
     Stations 1 -> 2 -> things_lite (3&4) -> 5 -> 6 -> 7 handoff + zero stray cache writes.
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"

import ast
import math
import re
import sys
import unittest
from typing import Dict, List, Tuple

import torch
import torch.nn.functional as Fn

# Hard pure-CPU guard (ZERO CUDA usage)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from contracts import (
    BackgroundOutput,
    DrawingOutput,
    FinalOutput,
    FrameCutState,
    FrameThingMotion,
    ThingMotionOutput,
    ThingsOrderOutput,
)
from datasets import SyntheticSource
import ops
from settings import VALID_CARD_FORMS, load_registry
from stations.station1_time import run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import run_station7_limits_checks
from stations import things_lite as tl


def _majority_3x3_pass(mask_bool: torch.Tensor, passes: int = 2) -> torch.Tensor:
    """In-test negative control: classic 3x3 majority filter (`>= 5/9`) banned by Entry #25 #1."""
    cur = mask_bool.float()
    for _ in range(passes):
        cnt = Fn.avg_pool2d(Fn.pad(cur[None, None], (1, 1, 1, 1), mode="constant", value=0.0), 3, 1)[0, 0] * 9.0
        cur = (cnt >= 5.0 - 1e-4).float()
    return cur > 0.5


def _make_bar_mask(h: int, w: int, width_px: int, angle_deg: int) -> torch.Tensor:
    """Draw a clean synthetic bar of exact width `width_px` at 0, 45, or 90 deg inside (h, w)."""
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32),
        torch.arange(w, dtype=torch.float32),
        indexing="ij",
    )
    cy, cx = h // 2, w // 2
    half_len = min(h, w) // 3
    if angle_deg == 0:
        y0 = cy - width_px // 2
        return (yy >= y0) & (yy < y0 + width_px) & (xx >= cx - half_len) & (xx < cx + half_len)
    if angle_deg == 90:
        x0 = cx - width_px // 2
        return (xx >= x0) & (xx < x0 + width_px) & (yy >= cy - half_len) & (yy < cy + half_len)
    if angle_deg == 45:
        # Diagonal bar spanning exact `width_px` parallel diagonals along (y + x) = const
        d = (yy - cy) + (xx - cx)
        u = (xx - cx) - (yy - cy)
        d0 = -(width_px // 2)
        return (d >= d0) & (d < d0 + width_px) & (u.abs() <= half_len)
    if angle_deg == 135:
        # Anti-diagonal bar spanning exact `width_px` parallel diagonals along (y - x) = const
        d = (yy - cy) - (xx - cx)
        u = (xx - cx) + (yy - cy)
        d0 = -(width_px // 2)
        return (d >= d0) & (d < d0 + width_px) & (u.abs() <= half_len)
    raise ValueError(f"Unsupported angle_deg={angle_deg}")


class TestStep4ThinLineSurvivalAndNegativeControl(unittest.TestCase):
    """Mandatory Test 1: Entry #25 #1 thin-line survival (1, 2, 3, 4 px at 0/45/90/135 deg) + 3x3 majority neg control."""

    def test_thin_bars_1_2_3_4px_at_0_45_90_135_full_and_half_res_plus_majority_negative_control(self):
        # Test 4K-scale pixel widths (1, 2, 3, 4 px directly on full-res canvas) across ALL 4 axes (0, 45, 90, 135 deg)
        # AND their half-res representation (width_half = max(1, width_4k // 2) -> 2-px 4K bar = 1-px half-res bar!)
        h4, w4 = 64, 64
        h_half, w_half = 32, 32
        tid = 7

        for width_4k in (1, 2, 3, 4):
            for angle in (0, 45, 90, 135):
                # --- A. 4K-scale full-res bar + isolated single-pixel noise ---
                bar4 = _make_bar_mask(h4, w4, width_4k, angle)
                self.assertGreater(int(bar4.sum()), 10)
                lbl4 = torch.where(bar4, torch.full((h4, w4), tid, dtype=torch.int64), torch.zeros((h4, w4), dtype=torch.int64))

                # Inject 4 truly isolated single-pixel noise speckles strictly away from the bar
                speck_coords = [(4, 4), (4, w4 - 5), (h4 - 5, 4), (h4 - 5, w4 - 5)]
                for sy, sx in speck_coords:
                    self.assertFalse(bool(bar4[sy, sx]))
                    lbl4[sy, sx] = tid

                cleaned4, removed4 = tl.isolated_pixel_cleanup(lbl4)
                # 100% of bar pixels MUST survive intact!
                self.assertTrue(
                    bool((cleaned4[bar4] == tid).all()),
                    f"4K-scale bar w={width_4k} angle={angle} lost pixels under isolated_pixel_cleanup!",
                )
                # 100% of truly isolated single-pixel noise MUST be removed!
                self.assertEqual(removed4, len(speck_coords))
                for sy, sx in speck_coords:
                    self.assertEqual(int(cleaned4[sy, sx].item()), 0, f"Isolated noise ({sy},{sx}) survived!")

                # Negative control: 3x3 majority destroys 100% of 1-px full-res bars and erodes 2-px bars!
                if width_4k == 1:
                    maj1 = _majority_3x3_pass(bar4, passes=2)
                    self.assertEqual(
                        int((maj1 & bar4).sum().item()),
                        0,
                        f"Negative control failed: 3x3 majority did not destroy 1-px full-res angle={angle} bar!",
                    )
                elif width_4k == 2:
                    maj4 = _majority_3x3_pass(bar4, passes=2)
                    kept_frac4 = float((maj4 & bar4).float().sum() / bar4.float().sum())
                    self.assertLess(
                        kept_frac4,
                        1.0,
                        f"Negative control failed: 3x3 majority should erode 4K 2-px angle={angle} bar, got {kept_frac4:.3f}",
                    )

                # --- B. Half-res representation (2-px 4K bar -> 1-px half-res bar!) ---
                width_h = max(1, width_4k // 2)
                bar_h = _make_bar_mask(h_half, w_half, width_h, angle)
                lbl_h = torch.where(bar_h, torch.full((h_half, w_half), tid, dtype=torch.int64), torch.zeros((h_half, w_half), dtype=torch.int64))
                lbl_h[2, 2] = tid
                lbl_h[h_half - 3, w_half - 3] = tid

                cleaned_h, removed_h = tl.isolated_pixel_cleanup(lbl_h)
                self.assertTrue(
                    bool((cleaned_h[bar_h] == tid).all()),
                    f"Half-res bar (4K w={width_4k} -> half w={width_h}) angle={angle} lost pixels!",
                )
                self.assertEqual(removed_h, 2)
                self.assertEqual(int(cleaned_h[2, 2].item()), 0)
                self.assertEqual(int(cleaned_h[h_half - 3, w_half - 3].item()), 0)

                # Mandatory In-Test Negative Control: 3x3 majority DESTROYS 100% of half-res 2-px (1-px) bars!
                if width_4k == 2:
                    maj_h = _majority_3x3_pass(bar_h, passes=2)
                    self.assertEqual(
                        int((maj_h & bar_h).sum().item()),
                        0,
                        f"Negative control failed: 3x3 majority did not destroy 2-px (half-res 1-px) angle={angle} bar!",
                    )

    def test_step4_end_to_end_recovers_moving_2px_bar_without_majority_erosion(self):
        """End-to-end Step 4 photometric refinement + isolated cleanup recovers a moving 2-px bar at 0, 45, 90 deg."""
        H, W = 32, 32
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        yy, xx = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")

        # Textured dark background moving by 0, bright thin bar moving perpendicular to its axis by 4 full-px (2 half-px)
        bg = 200.0 + 40.0 * torch.sin(xx * 0.35) + 35.0 * torch.cos(yy * 0.29)
        tid = 11

        cases = [
            (0, 0.0, 2.0),     # 0 deg horizontal bar moving vertically (+4 full-px in y)
            (90, 2.0, 0.0),    # 90 deg vertical bar moving horizontally (+4 full-px in x)
            (45, 2.0, 2.0),    # 45 deg diagonal bar moving perpendicular (+4 full-px in x and y)
            (135, 2.0, -2.0),  # 135 deg anti-diagonal bar moving perpendicular (+4, -4 full-px)
        ]
        for angle, vx_h, vy_h in cases:
            bar_k = _make_bar_mask(H4, W4, 2, angle)
            # Shift bar exactly by (2*vx_h, 2*vy_h) in k+1 and (-2*vx_h, -2*vy_h) in k-1
            dx4, dy4 = int(round(2.0 * vx_h)), int(round(2.0 * vy_h))
            bar_n = torch.roll(bar_k, shifts=(dy4, dx4), dims=(0, 1))
            bar_p = torch.roll(bar_k, shifts=(-dy4, -dx4), dims=(0, 1))

            Y4 = torch.where(bar_k, torch.full_like(bg, 860.0), bg)
            J4 = torch.where(bar_n, torch.full_like(bg, 860.0), bg)
            K4 = torch.where(bar_p, torch.full_like(bg, 860.0), bg)

            # Coarse cells overlapping the bar carry thing_id = tid
            bar_cell = Fn.max_pool2d(bar_k[None, None].float(), 8)[0, 0] > 0.5
            thing_id = torch.where(bar_cell, torch.full((HC, WC), tid, dtype=torch.int64), torch.zeros((HC, WC), dtype=torch.int64))
            is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
            ma_c = torch.zeros((2, HC, WC))
            ma_c[0] = vx_h
            ma_c[1] = vy_h
            mb_c = -ma_c
            wa_c = torch.zeros((2, HC, WC))
            wb_c = torch.zeros((2, HC, WC))

            res4 = tl.step4_outline_refinement(
                Y4=Y4,
                UV_half=None,
                J4=J4,
                J_uv=None,
                K4=K4,
                K_uv=None,
                thing_id=thing_id,
                is_unsure=is_unsure,
                ma_cell=ma_c,
                mb_cell=mb_c,
                wa_cell=wa_c,
                wb_cell=wb_c,
                sc=8.0,
                threshold_scale=1.0,
                tile_pool_cap_frac=1.0,
            )
            bar_recall = float((res4.label4[bar_k] == tid).float().mean())
            bg_clean = float((res4.label4[~bar_k] == 0).float().mean())
            self.assertEqual(bar_recall, 1.0, f"Step 4 lost pixels on moving 2-px angle={angle} bar (recall={bar_recall})")
            self.assertGreater(bg_clean, 0.99, f"Step 4 leaked fg onto bg for angle={angle} (bg_clean={bg_clean})")


class TestStep4UnseenEverywhereUnknownGuard(unittest.TestCase):
    """Mandatory Test 2: Entry #25 #2 unseen-everywhere `unknown` guard + naive-argmin negative control."""

    def test_white_post_occluded_in_both_neighbours_marked_unknown_and_never_takes_bad_argmin(self):
        H, W = 32, 32
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        sc = 8.0

        # Background scene (Y=200), moving foreground body (Y=520, vx=+4 half-px = +8 full-px),
        # and an occluded bright white post (Y=920) present ONLY in frame k — occluded in BOTH k+1 and k-1!
        Y4 = torch.full((H4, W4), 200.0)
        J4 = torch.full((H4, W4), 200.0)
        K4 = torch.full((H4, W4), 200.0)

        # Foreground block sits to the left of the white post in k (cell cols 1..2 -> full-res cols 8..22),
        # and the bright white post (Y=920) occupies cell col 3 (full-res [24:40, 24:32]) so EVERY pixel of
        # post_k (including its 1-px rim!) has BOTH Scene (0) and Thing (tid=5) in its 3x3 cell neighborhood!
        fg_k = torch.zeros((H4, W4), dtype=torch.bool)
        fg_k[16:48, 8:22] = True
        Y4[fg_k] = 520.0

        post_k = torch.zeros((H4, W4), dtype=torch.bool)
        post_k[24:40, 24:32] = True
        Y4[post_k] = 920.0

        # In J4 (k+1): foreground shifted right by +8 px ([16:48, 16:30]), and a mid-grey occluder covers
        # post's Scene landing [20:44, 24:32] (Y=640, err=280 >> 3*sc=24) and Thing landing [20:44, 32:40]
        # (Y=760, err=160 >> 3*sc=24 — SMALLER than 280, still BAD!).
        J4[16:48, 16:30] = 520.0
        J4[20:44, 24:32] = 640.0
        J4[20:44, 32:40] = 760.0

        # Same in K4 (k-1): foreground shifted left by -8 px ([16:48, 0:14]), post area also occluded (Y=620/740)
        K4[16:48, 0:14] = 520.0
        K4[20:44, 24:32] = 620.0
        K4[20:44, 16:24] = 740.0

        tid = 5
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[2:6, 1:3] = tid  # fg block cells (cols 1..2 -> reaches cell col 3 in 3x3!)
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        is_unsure[3:5, 3:4] = True  # post cells (col 3) unsure from Step 1

        ma_c = torch.zeros((2, HC, WC))
        ma_c[0] = 4.0  # +8 full-px
        mb_c = -ma_c
        wa_c = torch.zeros((2, HC, WC))
        wb_c = torch.zeros((2, HC, WC))

        res4 = tl.step4_outline_refinement(
            Y4=Y4,
            UV_half=None,
            J4=J4,
            J_uv=None,
            K4=K4,
            K_uv=None,
            thing_id=thing_id,
            is_unsure=is_unsure,
            ma_cell=ma_c,
            mb_cell=mb_c,
            wa_cell=wa_c,
            wb_cell=wb_c,
            sc=sc,
            threshold_scale=1.0,
            tile_pool_cap_frac=1.0,
        )

        # 1. Every white-post pixel (INCLUDING its 1-px rim!) MUST be marked unknown4 == True and fall back to Scene (0)!
        self.assertTrue(
            bool(res4.unknown4[post_k].all()),
            "Occluded white post (including 1-px rim) was NOT marked unknown!",
        )
        self.assertGreater(res4.unknown_pct, 0.0)
        # 2. Because neither decided rim matches Y=920, white post (including 1-px rim) MUST fall back to Scene (0)!
        self.assertTrue(
            bool((res4.label4[post_k] == 0).all()),
            f"Unseen white post took wrong bad-match foreground label: {res4.label4[post_k].unique().tolist()}",
        )

        # 3. Mandatory In-Test Negative Control using Step 4's ACTUAL 5x5 edge-weighted scorer with unseen guard disabled
        #    (threshold_scale=1e6 preserves identical w = exp(-|I_c - I_nb| / (2*sc)) weights while turning off > 3*sc*scale!)
        res4_naive_argmin = tl.step4_outline_refinement(
            Y4=Y4,
            UV_half=None,
            J4=J4,
            J_uv=None,
            K4=K4,
            K_uv=None,
            thing_id=thing_id,
            is_unsure=is_unsure,
            ma_cell=ma_c,
            mb_cell=mb_c,
            wa_cell=wa_c,
            wb_cell=wb_c,
            sc=sc,
            threshold_scale=1e6,
            tile_pool_cap_frac=1.0,
        )
        self.assertFalse(bool(res4_naive_argmin.unknown4[post_k].any()))
        self.assertTrue(
            bool((res4_naive_argmin.label4[post_k] == tid).all()),
            f"Negative control failed: Step 4's actual 5x5 naive argmin did not misfire to tid on post_k "
            f"(got {res4_naive_argmin.label4[post_k].unique().tolist()})!",
        )

    def test_unseen_patch_with_matching_decided_rim_continues_rim_while_staying_marked_unknown(self):
        """When an unseen strip shares the exact colour of a continuing decided thing rim, rim continuation carries
        that label across the strip while STILL preserving `unknown4 == True` for Station 7."""
        H, W = 32, 32
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        sc = 8.0

        # Thing block [16:48, 12:36] has Y=700, moves right +8 full-px (+4 half-px).
        # Strip [28:34, 32:34] is occluded in BOTH J4 and K4 under EVERY candidate (v=0, v=+8, v=-8),
        # while the same-colour thing rim immediately above/below (rows 23..25 and 36..38) matches cleanly!
        Y4 = torch.full((H4, W4), 200.0)
        J4 = torch.full((H4, W4), 200.0)
        K4 = torch.full((H4, W4), 200.0)
        Y4[16:48, 12:36] = 700.0
        J4[16:48, 20:44] = 700.0
        K4[16:48, 4:28] = 700.0
        # Block all 5x5 patches on strip [28:34, 32:34] under v=0 (cols 30..36 in J4; K4 is already 200),
        # under v=+8 (cols 38..44 in J4), and under v=-8 (cols 22..28 in K4)
        J4[26:36, 30:36] = 100.0
        J4[26:36, 38:44] = 100.0
        K4[26:36, 22:28] = 100.0

        tid = 3
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[2:6, 2:5] = tid
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        is_unsure[3:5, 4:5] = True

        ma_c = torch.zeros((2, HC, WC))
        ma_c[0] = 4.0
        mb_c = -ma_c
        wa_c = torch.zeros((2, HC, WC))
        wb_c = torch.zeros((2, HC, WC))

        res4 = tl.step4_outline_refinement(
            Y4=Y4, UV_half=None, J4=J4, J_uv=None, K4=K4, K_uv=None,
            thing_id=thing_id, is_unsure=is_unsure,
            ma_cell=ma_c, mb_cell=mb_c, wa_cell=wa_c, wb_cell=wb_c,
            sc=sc, threshold_scale=1.0, tile_pool_cap_frac=1.0,
        )
        strip = torch.zeros((H4, W4), dtype=torch.bool)
        strip[28:34, 32:34] = True
        # Verify fixture physics: every candidate genuinely has error >> 3 * sc on strip
        self.assertGreater(float((Y4[strip] - J4[strip]).abs().mean()), 3.0 * sc)
        self.assertGreater(float((Y4[strip] - K4[strip]).abs().mean()), 3.0 * sc)
        self.assertGreater(float((Y4[strip] - torch.roll(J4, -8, dims=1)[strip]).abs().mean()), 3.0 * sc)
        self.assertGreater(float((Y4[strip] - torch.roll(K4, +8, dims=1)[strip]).abs().mean()), 3.0 * sc)
        self.assertTrue(bool(res4.unknown4[strip].all()), "Occluded strip must stay marked unknown!")
        self.assertTrue(bool((res4.label4[strip] == tid).all()), "Same-colour continuing rim should continue tid!")


class TestStep1AndStep2ChainingDriftAndSensitivitySweeps(unittest.TestCase):
    """Mandatory Test 3: Chaining-drift diagnostics + 0.7x/1.0x/1.3x monotonic sweeps + Step 1 edge cases."""

    def test_step1_hysteresis_trust_nan_and_no_camera_regional_median(self):
        HC, WC = 12, 16
        v_cam = torch.zeros((2, HC, WC))
        v_cam[0] = 10.0  # ||v_cam|| = 10 -> depth_step = 0.04 * 1.0 * 10 = 0.4
        e_c = torch.full((HC, WC), 2.0)  # thresh = 2.4; scene <= 1.8; unsure in (1.8, 2.4]; thing > 2.4
        trust = torch.ones((HC, WC))

        v_c = v_cam.clone()
        v_c[0, 2, 2] = 10.0 + 1.0   # diff=1.0 <= 1.8 -> Scene
        v_c[0, 2, 4] = 10.0 + 2.1   # diff=2.1 in (1.8, 2.4] -> Unsure
        v_c[0, 2, 6] = 10.0 + 3.5   # diff=3.5 > 2.4 -> Thing
        v_c[0, 2, 8] = 10.0 + 5.0
        trust[2, 8] = 0.49          # trust < 0.5 -> Unsure even with huge diff!
        v_c[0, 2, 10] = float("nan")  # NaN -> Unsure safely!

        r1 = tl.step1_thing_vs_scene(v_c, v_cam, e_c, trust, threshold_scale=1.0)
        self.assertFalse(r1.used_regional_median)
        self.assertTrue(bool(r1.is_scene[2, 2]))
        self.assertTrue(bool(r1.is_unsure[2, 4]))
        self.assertTrue(bool(r1.is_thing[2, 6]))
        self.assertTrue(bool(r1.is_unsure[2, 8]))
        self.assertTrue(bool(r1.is_unsure[2, 10]))
        self.assertFalse(bool(r1.is_thing[2, 10]))

        # No camera (`v_cam=None`): uses 9x9 regional median and still detects localized moving object!
        v_nocam = torch.zeros((2, 14, 14))
        v_nocam[0] = 2.0
        v_nocam[0, 5:8, 5:8] = 9.0  # 3x3 = 9 cells inside 9x9=81 window -> median is still 2.0!
        r_nc = tl.step1_thing_vs_scene(v_nocam, None, None, None, threshold_scale=1.0)
        self.assertTrue(r_nc.used_regional_median)
        self.assertTrue(bool(r_nc.is_thing[5:8, 5:8].all()))
        self.assertTrue(bool(r_nc.is_scene[0:3, 0:3].all()))

    def test_chaining_drift_spread_stats_and_07_10_13_monotonic_sweeps(self):
        HC, WC = 16, 24
        v_c = torch.zeros((2, HC, WC))
        thing_mask = torch.zeros((HC, WC), dtype=torch.bool)

        # Piece A (drifting ramp): 4 rows x 10 cols (40 cells), vx drifts by +1.8 half-px per column:
        #   vx = 4.0, 5.8, 7.6, ..., 20.2 (total span = 16.2 half-px!)
        #   At step=1.8:
        #     - scale=0.7 -> lim(min=4) = (2.2 + 0.04*4)*0.7 = 1.652 < 1.8 -> SPLITS into multiple pieces!
        #     - scale=1.0 -> lim(min=4) = 2.36 >= 1.8 -> CHAINS into 1 single piece of 40 cells with spread=16.2!
        #     - scale=1.3 -> lim(min=4) = 3.068 >= 1.8 -> CHAINS into 1 single piece of 40 cells with spread=16.2!
        thing_mask[2:6, 2:12] = True
        for c_i in range(10):
            v_c[0, 2:6, 2 + c_i] = 4.0 + 1.8 * c_i

        # Piece B (rigid block): 4 rows x 5 cols (20 cells), constant vx = -9.0 (spread = 0.0!)
        thing_mask[10:14, 15:20] = True
        v_c[0, 10:14, 15:20] = -9.0

        res_07 = tl.step2_connected_things(v_c, thing_mask, threshold_scale=0.7)
        res_10 = tl.step2_connected_things(v_c, thing_mask, threshold_scale=1.0)
        res_13 = tl.step2_connected_things(v_c, thing_mask, threshold_scale=1.3)

        # Verify 1.0x chaining-drift stats are exact!
        self.assertEqual(res_10.num_pieces, 2)
        self.assertEqual(len(res_10.largest_pieces), 2)
        p_big, p_small = res_10.largest_pieces[0], res_10.largest_pieces[1]
        self.assertEqual(p_big.cell_count, 40)
        self.assertEqual(p_big.pixel_area_half, 40 * 16)
        self.assertEqual(p_big.pixel_area_full, 40 * 64)
        self.assertAlmostEqual(p_big.spread_max_min, 16.2, places=3)
        self.assertGreater(p_big.spread_p95_p05, 12.0)
        self.assertLessEqual(p_big.spread_p95_p05, p_big.spread_max_min + 1e-5)

        self.assertEqual(p_small.cell_count, 20)
        self.assertAlmostEqual(p_small.spread_max_min, 0.0, places=5)
        self.assertAlmostEqual(p_small.spread_p95_p05, 0.0, places=5)

        # Verify 0.7 / 1.0 / 1.3 monotonic sensitivity on Step 2 chaining!
        self.assertGreater(res_07.num_pieces, res_10.num_pieces)
        self.assertGreaterEqual(res_10.num_pieces, res_13.num_pieces)
        self.assertLess(res_07.largest_pieces[0].spread_max_min, res_10.largest_pieces[0].spread_max_min)

        # Verify 0.7 / 1.0 / 1.3 monotonic sensitivity on Step 1 Thing vs Scene!
        v_cam = torch.zeros((2, HC, WC))
        v_cam[0] = 0.0
        v_sweep = torch.zeros((2, HC, WC))
        # Borderline motion cells: diffs 1.8, 2.4, 3.2
        v_sweep[0, 2:5, 2:5] = 1.8   # Thing at 0.7 (thr=1.54), Scene/Unsure at 1.0 (thr=2.2) & 1.3 (thr=2.86)
        v_sweep[0, 6:9, 2:5] = 2.4   # Thing at 0.7 & 1.0, Unsure at 1.3
        v_sweep[0, 10:13, 2:5] = 3.5 # Thing at all 3 scales
        s1_07 = tl.step1_thing_vs_scene(v_sweep, v_cam, None, None, threshold_scale=0.7)
        s1_10 = tl.step1_thing_vs_scene(v_sweep, v_cam, None, None, threshold_scale=1.0)
        s1_13 = tl.step1_thing_vs_scene(v_sweep, v_cam, None, None, threshold_scale=1.3)
        n07 = int(s1_07.is_thing.sum().item())
        n10 = int(s1_10.is_thing.sum().item())
        n13 = int(s1_13.is_thing.sum().item())
        self.assertGreater(n07, n10)
        self.assertGreater(n10, n13)
        self.assertEqual((n07, n10, n13), (27, 18, 9))


class TestStep3BendingStep5OrderAndTileOverflow(unittest.TestCase):
    """Mandatory Test 4: Non-rigid Step 3 bending + Colour-blind Step 5 order + Step 4 tile overflow."""

    def test_step3_non_rigid_bending_cloth_rejects_outliers_and_has_zero_cross_id_bleed(self):
        H, W = 64, 96
        HC, WC = H // 4, W // 4  # 16 x 24 cells
        grid = ops.get_grid(H, W, torch.device("cpu"))

        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        # Bending cloth Thing 1 occupies rows [3..13), cols [2..14)
        thing_id[3:13, 2:14] = 10
        # Adjacent fast Thing 2 occupies rows [3..13), cols [14..21) (touching Thing 1 directly!)
        thing_id[3:13, 14:21] = 20

        cy_g, cx_g = torch.meshgrid(torch.arange(HC, dtype=torch.float32), torch.arange(WC, dtype=torch.float32), indexing="ij")
        # True non-rigid bending field inside Thing 1: smooth linear + curved bend
        true_vx1 = 3.0 + 0.7 * (cx_g - 2.0)           # ranges 3.0 .. 10.7 half-px
        true_vy1 = 2.0 * torch.sin((cy_g - 3.0) * 0.45)

        v_true_a = torch.zeros((2, HC, WC))
        v_true_a[0] = torch.where(thing_id == 10, true_vx1, torch.where(thing_id == 20, torch.full_like(true_vx1, -8.0), 0.0))
        v_true_a[1] = torch.where(thing_id == 10, true_vy1, torch.where(thing_id == 20, torch.full_like(true_vy1, 4.0), 0.0))

        # Inject severe outlier spikes inside Thing 1 (must be rejected & refilled from same-ID!)
        v_noisy_a = v_true_a.clone()
        v_noisy_a[0, 7, 7] = 45.0
        v_noisy_a[1, 7, 7] = -35.0
        v_noisy_a[0, 9, 10] = -40.0
        v_noisy_b = -v_noisy_a

        res3 = tl.step3_thing_motion(v_noisy_a, v_noisy_b, thing_id, None, grid, threshold_scale=1.0)
        self.assertTrue(bool(torch.isfinite(res3.ma).all()))
        self.assertTrue(bool(torch.isfinite(res3.mb).all()))
        # Both outlier spikes MUST be rejected!
        self.assertTrue(bool(res3.rejected_mask[7, 7]))
        self.assertTrue(bool(res3.rejected_mask[9, 10]))
        self.assertGreater(res3.thrown_pct, 0.0)

        # Evaluate on interior of bending Thing 1 at half-res (rows 16..48, cols 12..52)
        hy, hx = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        true_vx1_h = 3.0 + 0.7 * ((hx - 2.0) / 4.0 - 2.0)
        true_vy1_h = 2.0 * torch.sin(((hy - 2.0) / 4.0 - 3.0) * 0.45)
        inner1 = torch.zeros((H, W), dtype=torch.bool)
        inner1[16:48, 12:52] = True

        err_nonrigid = torch.sqrt(
            ((res3.ma[0, inner1] - true_vx1_h[inner1]) ** 2 + (res3.ma[1, inner1] - true_vy1_h[inner1]) ** 2).mean()
        )
        # In-test Negative Control: flattening Thing 1 to a single rigid mean vector fails badly!
        rigid_vx = res3.ma[0, inner1].mean()
        rigid_vy = res3.ma[1, inner1].mean()
        err_rigid = torch.sqrt(
            ((rigid_vx - true_vx1_h[inner1]) ** 2 + (rigid_vy - true_vy1_h[inner1]) ** 2).mean()
        )
        self.assertLess(float(err_nonrigid), 0.35, f"Step 3 bending error too large: {err_nonrigid:.3f}")
        self.assertGreater(float(err_rigid), 2.0, f"Rigid negative control should fail badly, got {err_rigid:.3f}")

        # Verify ZERO cross-ID bleed from Thing 2 (-8.0) into Thing 1 right at the shared boundary col 13!
        edge1_vx = float(res3.ma_cell[0, 5:11, 13].mean())
        edge2_vx = float(res3.ma_cell[0, 5:11, 14].mean())
        self.assertGreater(edge1_vx, 8.0, f"Thing 1 boundary bled into Thing 2/Scene: {edge1_vx:.2f}")
        self.assertAlmostEqual(edge2_vx, -8.0, places=3, msg=f"Thing 2 bled into Thing 1: {edge2_vx:.2f}")

    def test_step5_colour_blind_front_vs_behind_and_undecided_marking(self):
        """Step 5 distinguishes Thing-in-front vs Scene-in-front strictly from motion boundaries (zero colour inputs!),
        and marks undecided (missing neighbour, OOB, black bar, tangential) visibly defaulting to thing-before-scene."""
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W  # 64 x 96
        HC, WC = H // 4, W // 4  # 8 x 12
        HT, WT = HC // 2, WC // 2  # 4 x 6

        tid = 9
        # Thing moves right by +4 half-px (+8 full-px); Scene is static (0)
        ma_h = torch.zeros((2, H, W))
        ma_h[0] = 4.0
        mb_h = -ma_h
        wa_h = torch.zeros((2, H, W))
        wb_h = torch.zeros((2, H, W))

        # Frame k label4: Thing occupies vertical band x in [32, 64), full height y in [0, 64)
        # (vertical edges at x=32 and x=64 only -> zero tangential horizontal edges!)
        lbl_k = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_k[:, 32:64] = tid
        tid_cell = torch.zeros((HC, WC), dtype=torch.int64)
        tid_cell[:, 4:8] = tid
        act_tiles = torch.ones((HT, WT), dtype=torch.bool)

        # Case A: Thing IN FRONT of Scene -> boundaries move WITH Thing (+8 in k+1, -8 in k-1)
        lbl_next_front = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_next_front[:, 40:72] = tid
        lbl_prev_front = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_prev_front[:, 24:56] = tid

        s5_front = tl.step5_front_behind_order(
            lbl_k, lbl_next_front, lbl_prev_front, ma_h, mb_h, wa_h, wb_h, act_tiles, thing_id_cell=tid_cell
        )
        self.assertGreater(s5_front.decided_front_tiles, 0)
        self.assertEqual(s5_front.decided_back_tiles, 0)
        self.assertEqual(s5_front.undecided_tiles, 0)
        self.assertGreater(s5_front.pair_orders[(tid, 0)], 0.8)
        self.assertTrue(bool((s5_front.q_cell[tid_cell == tid] > 0.8).all()))
        self.assertFalse(bool(s5_front.undecided_order4.any()))

        # Case B: Scene pillar IN FRONT of Thing -> boundaries stay FIXED WITH Scene (x=32, x=64 in k+1 & k-1!)
        lbl_next_back = lbl_k.clone()
        lbl_prev_back = lbl_k.clone()

        s5_back = tl.step5_front_behind_order(
            lbl_k, lbl_next_back, lbl_prev_back, ma_h, mb_h, wa_h, wb_h, act_tiles, thing_id_cell=tid_cell
        )
        self.assertGreater(s5_back.decided_back_tiles, 0)
        self.assertEqual(s5_back.decided_front_tiles, 0)
        self.assertLess(s5_back.pair_orders[(tid, 0)], -0.8)
        self.assertTrue(bool((s5_back.q_cell[tid_cell == tid] < -0.8).all()))

        # Case C: Undecided — missing neighbours (None, None) -> defaults to thing-before-scene & marks undecided_order4!
        s5_none = tl.step5_front_behind_order(
            lbl_k, None, None, ma_h, mb_h, wa_h, wb_h, act_tiles, thing_id_cell=tid_cell
        )
        self.assertGreater(s5_none.undecided_tiles, 0)
        self.assertTrue(bool(s5_none.undecided_order4.any()))
        self.assertGreater(s5_none.undecided_order_pct, 0.0)
        # Thing-before-scene default (> 0) AND below Station 7 ORDER_DECIDED_LEV (0.3)!
        self.assertGreater(s5_none.pair_orders[(tid, 0)], 0.0)
        self.assertLess(s5_none.pair_orders[(tid, 0)], tl.ORDER_DECIDED_LEV)

        # Case D: Undecided — purely tangential sliding edge (horizontal band moving horizontally!)
        lbl_horiz = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_horiz[24:40, :] = tid
        s5_tang = tl.step5_front_behind_order(
            lbl_horiz, lbl_horiz.clone(), lbl_horiz.clone(), ma_h, mb_h, wa_h, wb_h, act_tiles
        )
        self.assertGreater(s5_tang.undecided_tiles, 0)
        self.assertTrue(bool(s5_tang.undecided_order4.any()))

        # Case E: Undecided — black bar covers carry destination!
        bar_full_nb = torch.ones((H4, W4), dtype=torch.bool)
        s5_bar = tl.step5_front_behind_order(
            lbl_k, lbl_next_front, lbl_prev_front, ma_h, mb_h, wa_h, wb_h, act_tiles,
            bar4_next=bar_full_nb, bar4_prev=bar_full_nb, thing_id_cell=tid_cell
        )
        self.assertGreater(s5_bar.undecided_tiles, 0)
        self.assertTrue(bool(s5_bar.undecided_order4.any()))

    def test_step4_tight_tile_cap_reports_visible_overflow_counter(self):
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W  # 64 x 96 -> 4 x 6 = 24 tiles total
        HC, WC = H // 4, W // 4
        Y4 = torch.full((H4, W4), 300.0)
        J4 = Y4.clone()
        K4 = Y4.clone()

        # Checkerboard of distinct thing IDs across all cells -> every tile is active (24 active tiles!)
        cy, cx = torch.meshgrid(torch.arange(HC), torch.arange(WC), indexing="ij")
        thing_id = ((cy + cx) % 2).long() * 5
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        z_c = torch.zeros((2, HC, WC))

        # Tight artificial cap of 4 tiles (far below 24 active tiles!)
        res_tight = tl.step4_outline_refinement(
            Y4=Y4, UV_half=None, J4=J4, J_uv=None, K4=K4, K_uv=None,
            thing_id=thing_id, is_unsure=is_unsure,
            ma_cell=z_c, mb_cell=z_c, wa_cell=z_c, wb_cell=z_c,
            sc=8.0, max_active_tiles=4,
        )
        self.assertEqual(res_tight.total_active_tile_count, 24)
        self.assertEqual(res_tight.tile_pool_cap, 4)
        self.assertEqual(res_tight.active_tile_count, 4)
        self.assertEqual(res_tight.tile_overflow_count, 20)
        self.assertEqual(int(res_tight.overflow_tile_mask.sum().item()), 20)

        # Default 25% pool cap on 24 tiles = 6 tiles -> overflow = 18!
        res_25 = tl.step4_outline_refinement(
            Y4=Y4, UV_half=None, J4=J4, J_uv=None, K4=K4, K_uv=None,
            thing_id=thing_id, is_unsure=is_unsure,
            ma_cell=z_c, mb_cell=z_c, wa_cell=z_c, wb_cell=z_c,
            sc=8.0, tile_pool_cap_frac=0.25,
        )
        self.assertEqual(res_25.tile_pool_cap, 6)
        self.assertEqual(res_25.active_tile_count, 6)
        self.assertEqual(res_25.tile_overflow_count, 18)


class TestASTLintMetadataAndEndToEndPipelineContract(unittest.TestCase):
    """Mandatory Test 5: AST zero clip names/sizes check + metadata parity + full Stations 1..7 CPU run."""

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

        return scan_algorithm_source(
            src,
            filename,
            extra_forbidden_imports=("numpy", "cv2"),
            forbid_numpy_attr=True,
            ast_only_imports=True,
        )

    def test_ast_lint_zero_clip_names_sizes_numpy_and_negative_control(self):
        # Negative control: linter catches every violation class!
        bad_src = 'import numpy as np\nCLIP = "Jockey"\nPLACE = "O15"\nW = 1920\nx = a.numpy()\n'
        bad_viols = self._scan_source(bad_src, "<bad_control>")
        self.assertGreaterEqual(len(bad_viols), 5, f"AST linter negative control missed violations: {bad_viols}")

        target = os.path.join(DJ_ROOT, "stations", "things_lite.py")
        with open(target, "r", encoding="utf-8") as fh:
            src = fh.read()
        viols = self._scan_source(src, "stations/things_lite.py")
        self.assertEqual(viols, [], "things_lite.py lint violations:\n" + "\n".join(viols))

    def test_contract_metadata_and_end_to_end_stations_1_through_7_handoff(self):
        self.assertEqual(tl.CARD_FORM, "outline tiles")
        self.assertIn(tl.CARD_FORM, VALID_CARD_FORMS)
        self.assertAlmostEqual(tl.CARD_MS_EST, 1.3, places=6)
        self.assertEqual(tl.THINGS_LITE_CONTRACT_META["card_form"], "outline tiles")
        self.assertAlmostEqual(tl.THINGS_LITE_CONTRACT_META["card_ms_est"], 1.3, places=6)

        # Build a clean 4-frame synthetic scene on pure CPU
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        yy, xx = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
        bg_vx, fg_vx = 1.0, 4.0

        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        fg_masks_h: List[torch.Tensor] = []
        for t in range(4):
            bg_y = (260.0 + 60.0 * torch.sin((xx - 2.0 * bg_vx * t) * 0.25) + 45.0 * torch.cos(yy * 0.21)).clamp(80.0, 920.0)
            fg_y = (760.0 + 50.0 * torch.cos((xx - 2.0 * fg_vx * t) * 0.37) * torch.sin(yy * 0.31)).clamp(80.0, 920.0)
            cx = 28.0 + 2.0 * fg_vx * t
            fg4 = ((xx - cx).abs() <= 12.0) & ((yy - 32.0).abs() <= 14.0)
            Y4 = torch.where(fg4, fg_y, bg_y)
            UV_h = torch.full((2, H, W), 512.0)
            frames_yu.append((Y4, UV_h))
            fg_masks_h.append(fg4[::2, ::2])

        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        cam_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        for k_i in range(3):
            fc_a = Fn.avg_pool2d(fg_masks_h[k_i][None, None].float(), 4)[0, 0] > 0.5
            fc_b = Fn.avg_pool2d(fg_masks_h[k_i + 1][None, None].float(), 4)[0, 0] > 0.5
            F = torch.zeros((3, HC, WC))
            G = torch.zeros((3, HC, WC))
            F[0] = torch.where(fc_a, fg_vx, bg_vx)
            G[0] = torch.where(fc_b, -fg_vx, -bg_vx)
            F[2] = 2.0
            G[2] = 2.0
            raw_pairs[k_i] = (F, G)
            cf = torch.zeros((2, HC, WC))
            cb = torch.zeros((2, HC, WC))
            cf[0] = bg_vx
            cb[0] = -bg_vx
            cam_pairs[k_i] = (cf, cb)

        src = SyntheticSource(frames_yu=frames_yu, raw_pairs=raw_pairs, camera_pairs=cam_pairs, source_id="syn_tl")
        reg = load_registry()
        _, sw = reg.resolve_preset("L12")
        dev = torch.device("cpu")

        # Run Stations 1 -> 2 -> things_lite (3&4) -> 5 -> 6 -> 7 across all 3 scales (0.7, 1.0, 1.3)!
        for scale in (0.7, 1.0, 1.3):
            st1, eff = run_station1_time(src, 1, 0.4, sw)
            st2 = run_station2_motion_in(eff, st1, sw, dev)
            tl_out = tl.run_things_lite_stations34(eff, st1, st2, sw, dev, threshold_scale=scale)
            self.assertIsInstance(tl_out.things_out, ThingsOrderOutput)
            self.assertIsInstance(tl_out.thing_motion_out, ThingMotionOutput)
            self.assertEqual(tl_out.card_form, "outline tiles")
            self.assertAlmostEqual(tl_out.card_ms_est, 1.3)
            self.assertIn("active_tile_count", tl_out.diagnostics)
            self.assertIn("tile_overflow_count", tl_out.diagnostics)
            self.assertIn("unknown_pct", tl_out.diagnostics)
            self.assertIn("undecided_order_pct", tl_out.diagnostics)
            self.assertIn("largest_pieces", tl_out.diagnostics)
            self.assertGreater(len(tl_out.diagnostics["largest_pieces"]), 0)

            f1 = tl_out.frames[1]
            self.assertIsInstance(f1.cut_state, FrameCutState)
            self.assertIsInstance(f1.thing_motion, FrameThingMotion)
            self.assertEqual(f1.fg4_pre_pull.shape, (H4, W4))
            self.assertTrue(bool(f1.fg4_pre_pull.any()), f"scale={scale}: foreground object was not detected!")
            self.assertEqual(f1.T_mat.shape, (H, W))
            self.assertEqual(f1.thing_id.shape, (HC, WC))
            self.assertEqual(f1.ma_mb[0].shape, (2, H, W))
            self.assertEqual(f1.ma_mb[1].shape, (2, H, W))

            # Drop directly into unmodified Stations 5, 6, 7!
            st5 = run_station5_background(eff, st1, st2, tl_out.things_out, sw, dev)
            self.assertIsInstance(st5, BackgroundOutput)
            st6 = run_station6_drawing(eff, st1, st2, tl_out.things_out, tl_out.thing_motion_out, st5, sw, dev)
            self.assertIsInstance(st6, DrawingOutput)
            st7 = run_station7_limits_checks(eff, st1, tl_out.things_out, tl_out.thing_motion_out, st5, st6, sw, dev, motion_in=st2)
            self.assertIsInstance(st7, FinalOutput)
            self.assertTrue(bool(torch.isfinite(st7.O).all()))
            self.assertTrue(bool(torch.isfinite(st7.C).all()))
            self.assertGreaterEqual(st7.would_need_fallback_pct, 0.0)
            self.assertFalse(bool(f1.undecided_order.any()), f"scale={scale}: clean decided front mover emitted spurious undecided_order4!")

        # Verify `unknown4` warps cleanly onto drawn pixels in Station 7 (`P0-TL2`) and clean decided
        # front movers do NOT emit spurious tangential `undecided_order4` (`P0-TL1`)!
        frames_occl = [(Y.clone(), U.clone()) for Y, U in frames_yu]
        # Inject an unseen bright white patch on Frame 1's foreground object [26:38, 30:42] (drawn via fr == 0 at s=0.4)
        # so Station 7 warps Frame 1's `unknown4` directly onto the shown foreground pixels!
        frames_occl[1][0][26:38, 30:42] = 940.0
        raw_occl = {k_i: (F.clone(), G.clone()) for k_i, (F, G) in raw_pairs.items()}
        # Mark trust=0 on those foreground cells [3:5, 3:6] so Step 1 flags them unsure and Step 4 marks them unknown!
        trust_occl = {
            k_i: (torch.ones((HC, WC)), torch.ones((HC, WC))) for k_i in range(3)
        }
        trust_occl[1][0][3:5, 3:6] = 0.0
        trust_occl[0][1][3:5, 3:6] = 0.0

        class _OcclSource(SyntheticSource):
            def matcher_trust(self, k_idx: int):
                return trust_occl.get(k_idx)

        src_occl = _OcclSource(frames_yu=frames_occl, raw_pairs=raw_occl, camera_pairs=cam_pairs, source_id="syn_occl")
        st1_o, eff_o = run_station1_time(src_occl, 1, 0.4, sw)
        st2_o = run_station2_motion_in(eff_o, st1_o, sw, dev)
        tl_o = tl.run_things_lite_stations34(eff_o, st1_o, st2_o, sw, dev, threshold_scale=1.0)
        self.assertTrue(bool(tl_o.frames[1].unknown.any()), "Expected unknown4 > 0 on injected unseen white patch!")
        st5_o = run_station5_background(eff_o, st1_o, st2_o, tl_o.things_out, sw, dev)
        st6_o = run_station6_drawing(eff_o, st1_o, st2_o, tl_o.things_out, tl_o.thing_motion_out, st5_o, sw, dev)
        st7_o = run_station7_limits_checks(eff_o, st1_o, tl_o.things_out, tl_o.thing_motion_out, st5_o, st6_o, sw, dev, motion_in=st2_o)
        self.assertGreater(st7_o.would_need_fallback_pct, 0.0)
        self.assertTrue(bool(st7_o.unsure_parts4["hook_unsure"].any()), "Station 7 did not warp things_lite unknown4 onto drawn fg!")
        tl_diag = tl_o.things_out.hook_diagnostics.get("things_lite", {})
        self.assertIn("unknown_by_frame", tl_diag)
        self.assertIn("undecided_order_by_frame", tl_diag)

    def test_step5_red_green_kplus1_only_conflict_asymmetric_mixed_tile_and_border_only(self):
        """Red-Green proof of Step 5 MUST-FIX #1 (`va_b` vs `vb_a`) + Hardenings #5 & #6:
          1. k+1-only (`label4_prev=None`) Scene-in-front: FAILS on pre-fix `vb_a` bug, PASSES after `va_b` fix!
          2. k+1 vs k-1 conflict: one says Thing in front, other says Scene in front -> MUST mark undecided!
          3. Non-symmetric motion (`mb != -ma`, non-zero camera `wa != 0`) + mixed Thing-vs-Thing & Thing-vs-Scene in ONE tile!
          4. Border/bar-only Thing (zero Thing-vs-Scene edges) defaults q_cell to UNDECIDED_DEFAULT_Q (+0.15, not +1.0)!
        """
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W  # 64 x 96
        HC, WC = H // 4, W // 4  # 8 x 12
        HT, WT = HC // 2, WC // 2  # 4 x 6

        tid = 9
        lbl_k = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_k[:, 32:64] = tid
        tid_c = torch.zeros((HC, WC), dtype=torch.int64)
        tid_c[:, 4:8] = tid
        act_tiles = torch.ones((HT, WT), dtype=torch.bool)

        # Thing moves right +4 half-px (+8 full-px); Scene is static (0)
        ma_h = torch.zeros((2, H, W))
        ma_h[0] = 4.0
        mb_h = -ma_h
        wa_h = torch.zeros((2, H, W))
        wb_h = torch.zeros((2, H, W))

        # 1. k+1-only (`label4_prev=None`) Scene-in-front:
        #    Boundary stays fixed at x=32, x=64 in k+1 (Scene in front!).
        #    Pre-fix bug passed `vb_a` (-8 full-px) instead of `va_b` (0 full-px), so Side B missed x=32/64!
        s5_k1_back = tl.step5_front_behind_order(
            lbl_k, lbl_k.clone(), None, ma_h, mb_h, wa_h, wb_h, act_tiles, thing_id_cell=tid_c
        )
        self.assertGreater(s5_k1_back.decided_back_tiles, 0, "k+1-only Scene-in-front failed (va_b vs vb_a bug)!")
        self.assertEqual(s5_k1_back.decided_front_tiles, 0)
        self.assertLess(s5_k1_back.pair_orders[(tid, 0)], -0.8)
        self.assertTrue(bool((s5_k1_back.q_cell[tid_c == tid] < -0.8).all()))

        # 2. k+1 vs k-1 CONFLICT:
        #    k+1 has boundary shifted +8 (says Thing in front: vote_n = +1),
        #    k-1 has boundary fixed at 0 (says Scene in front: vote_p = -1) -> MUST conflict -> UNDECIDED!
        lbl_n_front = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_n_front[:, 40:72] = tid
        lbl_p_back = lbl_k.clone()  # Scene-in-front in k-1!
        s5_conflict = tl.step5_front_behind_order(
            lbl_k, lbl_n_front, lbl_p_back, ma_h, mb_h, wa_h, wb_h, act_tiles, thing_id_cell=tid_c
        )
        self.assertEqual(s5_conflict.decided_front_tiles, 0, "Conflicting k+1 vs k-1 must NOT decide front!")
        self.assertEqual(s5_conflict.decided_back_tiles, 0, "Conflicting k+1 vs k-1 must NOT decide back!")
        self.assertGreater(s5_conflict.undecided_tiles, 0)
        self.assertTrue(bool(s5_conflict.undecided_order4.any()))
        self.assertAlmostEqual(s5_conflict.pair_orders[(tid, 0)], tl.UNDECIDED_DEFAULT_Q, places=5)

        # 3. Non-symmetric motion (`mb != -ma`, non-zero `wa != 0`) + MIXED Thing-vs-Thing & Thing-vs-Scene in ONE tile!
        #    Inside tile (ty=1, tx=2) covering y in [16..32), x in [32..48), place two vertical edges with equal counts:
        #      - x = 33 <-> 34: Scene (0) vs Thing 1 (id=5), Thing 1 IN FRONT of Scene (+16 votes)
        #      - x = 41 <-> 42: Thing 1 (id=5) vs Thing 2 (id=20), Thing 2 IN FRONT of Thing 1 (-16 votes since id2 > id1)
        #    Pre-fix tile_net summed (+16 - 16) / 32 = 0.0 -> falsely cancelled to undecided!
        id1, id2 = 5, 20
        lbl_m_k = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_m_k[:, 34:42] = id1
        lbl_m_k[:, 42:64] = id2

        # Motions (asymmetric mb != -ma AND non-zero camera wa != 0!):
        #   Camera:        va = (+1, 0) [+2 full-px], vb = (-1.5, 0) [-3 full-px]
        #   Thing 1 (id=5):  va = (+4, 0) [+8 full-px], vb = (-3.0, 0) [-6 full-px]
        #   Thing 2 (id=20): va = (+8, 0) [+16 full-px], vb = (-5.0, 0) [-10 full-px]
        wa_m = torch.zeros((2, H, W)); wa_m[0] = 1.0
        wb_m = torch.zeros((2, H, W)); wb_m[0] = -1.5
        ma_m = torch.zeros((2, H, W))
        mb_m = torch.zeros((2, H, W))
        is1_h = (lbl_m_k == id1)[::2, ::2]
        is2_h = (lbl_m_k == id2)[::2, ::2]
        ma_m[0, is1_h] = 4.0; mb_m[0, is1_h] = -3.0
        ma_m[0, is2_h] = 8.0; mb_m[0, is2_h] = -5.0

        # Frame k+1: Thing 1 left edge 34 -> 42 (+8), Thing 2 left edge 42 -> 58 (+16)
        lbl_m_n = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_m_n[:, 42:58] = id1
        lbl_m_n[:, 58:80] = id2
        # Frame k-1: Thing 1 left edge 34 -> 28 (-6), Thing 2 left edge 42 -> 32 (-10)
        lbl_m_p = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_m_p[:, 28:32] = id1
        lbl_m_p[:, 32:54] = id2

        act_one = torch.zeros((HT, WT), dtype=torch.bool)
        act_one[1, 2] = True  # ONLY the mixed tile (ty=1, tx=2) covering y in [16..32), x in [32..48)!
        s5_mix = tl.step5_front_behind_order(lbl_m_k, lbl_m_n, lbl_m_p, ma_m, mb_m, wa_m, wb_m, act_one)
        # On the mixed tile: BOTH (id1, 0) AND (id2, id1) MUST be decided with ZERO cancellation!
        self.assertGreater(s5_mix.pair_orders[(id1, 0)], 0.8)
        self.assertGreater(s5_mix.pair_orders[(id2, id1)], 0.8)
        self.assertEqual(s5_mix.undecided_tiles, 0, "Mixed Thing-vs-Scene and Thing-vs-Thing in same tile cancelled out!")
        self.assertFalse(bool(s5_mix.undecided_order4[16:32, 32:48].any()))

        # 4. Border/bar-only Thing (zero Thing-vs-Scene edges) defaults q_cell to UNDECIDED_DEFAULT_Q (+0.15, NOT +1.0)!
        lbl_full = torch.full((H4, W4), tid, dtype=torch.int64)
        tid_full = torch.full((HC, WC), tid, dtype=torch.int64)
        act_empty = torch.zeros((HT, WT), dtype=torch.bool)
        s5_border_only = tl.step5_front_behind_order(
            lbl_full, lbl_full, lbl_full, ma_h, mb_h, wa_h, wb_h, act_empty, thing_id_cell=tid_full
        )
        self.assertTrue(
            bool(torch.allclose(s5_border_only.q_cell, torch.full_like(s5_border_only.q_cell, tl.UNDECIDED_DEFAULT_Q))),
            f"Border-only Thing q_cell should default to UNDECIDED_DEFAULT_Q={tl.UNDECIDED_DEFAULT_Q}, got {s5_border_only.q_cell[0,0].item()}",
        )

    def test_audit_hardenings_step1_vcam_step3_hole_large_id_step4_nan_overflow_and_non_mult4(self):
        """Tests for Hardenings #2, #3, #4, #7 + multi-cell hole refill + overflow fail-closed + non-multiple-of-4."""
        # A. Step 1: NaN & +Inf in v_c mark cell unsure WITHOUT clobbering valid v_cam!
        HC, WC = 8, 10
        v_cam = torch.zeros((2, HC, WC))
        v_cam[0] = 3.5
        v_cam[1] = -1.5
        v_c = v_cam.clone()
        v_c[0, 2, 3] = float("nan")
        v_c[1, 4, 5] = float("inf")
        s1 = tl.step1_thing_vs_scene(v_c, v_cam, None, None, threshold_scale=1.0)
        self.assertTrue(bool(s1.is_unsure[2, 3]))
        self.assertTrue(bool(s1.is_unsure[4, 5]))
        # Valid v_cam MUST survive intact even where v_c was NaN or Inf!
        self.assertAlmostEqual(float(s1.v_cam[0, 2, 3]), 3.5, places=5)
        self.assertAlmostEqual(float(s1.v_cam[1, 2, 3]), -1.5, places=5)
        self.assertAlmostEqual(float(s1.v_cam[0, 4, 5]), 3.5, places=5)
        self.assertAlmostEqual(float(s1.v_cam[1, 4, 5]), -1.5, places=5)

        # B. Step 3: Multi-cell (3x3) interior hole refill + arbitrary large thing_id >= numel() + 2!
        H, W = 48, 64
        HC3, WC3 = H // 4, W // 4  # 12 x 16 = 192 cells
        grid3 = ops.get_grid(H, W, torch.device("cpu"))
        big_id = 10_000_000  # >> HC3 * WC3 + 2 = 194 (tests Hardening #2!)
        tid3 = torch.zeros((HC3, WC3), dtype=torch.int64)
        tid3[1:11, 2:14] = big_id
        va3 = torch.zeros((2, HC3, WC3))
        va3[0, tid3 == big_id] = 6.0
        va3[1, tid3 == big_id] = -2.0
        trust3 = torch.ones((HC3, WC3))
        # Carve a 3x3 interior low-trust hole right inside the thing!
        trust3[4:7, 6:9] = 0.0
        va3[0, 4:7, 6:9] = 99.0  # garbage inside hole must be ignored and refilled from pyramid!

        res3 = tl.step3_thing_motion(va3, -va3, tid3, trust3, grid3, threshold_scale=1.0)
        # 3x3 interior hole MUST be refilled cleanly to (6.0, -2.0)!
        self.assertTrue(bool(torch.allclose(res3.ma_cell[0, 4:7, 6:9], torch.full((3, 3), 6.0), atol=0.1)))
        self.assertTrue(bool(torch.allclose(res3.ma_cell[1, 4:7, 6:9], torch.full((3, 3), -2.0), atol=0.1)))
        # Rim extension MUST work with big_id = 10_000_000 (1 cell outside tid3 at row 0 & col 1 carries big_id)!
        self.assertEqual(int(res3.ext_id[0, 5].item()), big_id)
        self.assertAlmostEqual(float(res3.ma_cell[0, 0, 5].item()), 6.0, places=3)

        # C. Step 4: IEEE-754 0.0 * NaN guard in OOB/bar pixels + overflow tile fail-closed (no -1, no NaN, coarse IDs intact)!
        H4, W4 = 64, 96
        HC4, WC4 = 8, 12
        Y4 = torch.full((H4, W4), 300.0)
        J4 = torch.full((H4, W4), 300.0)
        K4 = torch.full((H4, W4), 300.0)
        bar4_nb = torch.zeros((H4, W4), dtype=torch.bool)
        # Put NaN inside a black-bar row of J4 & K4 (must NEVER poison in-bounds num_j/num_k via 0.0 * NaN!)
        bar4_nb[0:8, :] = True
        J4[0:8, :] = float("nan")
        K4[0:8, :] = float("nan")
        cy4, cx4 = torch.meshgrid(torch.arange(HC4), torch.arange(WC4), indexing="ij")
        tid4 = ((cy4 + cx4) % 2).long() * 7
        uns4 = torch.zeros((HC4, WC4), dtype=torch.bool)
        uns4[3, 5] = True  # also an unsure cell on an overflow tile!
        z4 = torch.zeros((2, HC4, WC4))
        res4_ov = tl.step4_outline_refinement(
            Y4=Y4, UV_half=None, J4=J4, J_uv=None, K4=K4, K_uv=None,
            thing_id=tid4, is_unsure=uns4, ma_cell=z4, mb_cell=z4, wa_cell=z4, wb_cell=z4,
            sc=8.0, bar4_next=bar4_nb, bar4_prev=bar4_nb, max_active_tiles=4,
        )
        # Fail-closed checks: NO -1 in label4 anywhere, coarse IDs intact on overflow tiles!
        self.assertTrue(bool((res4_ov.label4 >= 0).all()), "Overflow/unseen leaked -1 into label4!")
        self.assertGreater(res4_ov.tile_overflow_count, 0)
        # On an active tile right next to bar row 8 (y4=8..10), NaN in bar rows 0..7 must NOT poison match to unknown!
        self.assertFalse(bool(res4_ov.unknown4[8:14, 0:16].any()), "NaN in bar row poisoned active tile via 0.0 * NaN!")

        # D. Non-multiple-of-4 half-res dimension (H=30, W=42 -> H4=60, W4=84, HC=7, WC=10) with active foreground!
        Hn, Wn = 30, 42
        H4n, W4n = 2 * Hn, 2 * Wn
        HCn, WCn = Hn // 4, Wn // 4  # 7 x 10
        yyn, xxn = torch.meshgrid(torch.arange(H4n, dtype=torch.float32), torch.arange(W4n, dtype=torch.float32), indexing="ij")
        bg_n = 240.0 + 40.0 * torch.sin(xxn * 0.25) + 30.0 * torch.cos(yyn * 0.25)
        fg_n = torch.zeros((H4n, W4n), dtype=torch.bool)
        fg_n[16:44, 24:56] = True
        Y4n = torch.where(fg_n, torch.full_like(bg_n, 820.0), bg_n)
        J4n = torch.where(torch.roll(fg_n, shifts=8, dims=1), torch.full_like(bg_n, 820.0), bg_n)
        K4n = torch.where(torch.roll(fg_n, shifts=-8, dims=1), torch.full_like(bg_n, 820.0), bg_n)
        UVn = torch.full((2, Hn, Wn), 512.0)
        Ihn = ops.half_frame(Y4n, UVn)
        Jhn = ops.half_frame(J4n, UVn)
        Khn = ops.half_frame(K4n, UVn)
        van = torch.zeros((2, HCn, WCn))
        van[0, 2:5, 3:7] = 4.0
        wan = torch.zeros((2, HCn, WCn))
        out_n = tl.run_things_lite_frame(
            frame_idx=1, Y4=Y4n, UV_half=UVn, I_half=Ihn, v_a_cell=van, v_b_cell=-van,
            wa_cell=wan, wb_cell=wan, J4=J4n, J_uv=UVn, J_half=Jhn, K4=K4n, K_uv=UVn, K_half=Khn,
            tile_pool_cap_frac=1.0,
        )
        self.assertEqual(out_n.fg4_pre_pull.shape, (H4n, W4n))
        self.assertTrue(bool(out_n.fg4_pre_pull.any()), "Non-multiple-of-4 frame failed to detect foreground!")
        self.assertTrue(bool(torch.isfinite(out_n.ma_mb[0]).all()))

    def test_pass2_audit_int64_max_mixed_scene_q_cell_and_trailing_border_strip(self):
        """Red-Green proof of Pass-2 audit MUST-FIXes #1, #2, #3 + Polishes #4 & #5:
          1. big_id = torch.iinfo(torch.int64).max through step3_thing_motion (outlier rejection via
             64-bit _same_id_masked_median + rim extension without INT64_MAX sentinel collision)
             AND compute_chaining_drift_stats (overflow-proof tie-breaking).
          2. Two distinct Things meeting Scene in the SAME tile (one in front, one behind) retain
             opposite q_cell signs (+1.0 vs -1.0) without cancelling each other.
          3. Trailing border-strip foreground (x4 in [80..83], y4 in [56..59]) on 30x42 -> 60x84
             through run_things_lite_stations34 + single NaN Y4 pixel isolation in Step 4.
        """
        # 1. INT64_MAX through Step 3 (catches BOTH MUST-FIX #1 rim sentinel & MUST-FIX #2 32-bit median truncation!)
        int64_max = torch.iinfo(torch.int64).max
        H, W = 48, 64
        HC, WC = H // 4, W // 4
        grid = ops.get_grid(H, W, torch.device("cpu"))

        tid_max = torch.zeros((HC, WC), dtype=torch.int64)
        tid_max[2:10, 2:12] = int64_max
        va_max = torch.zeros((2, HC, WC))
        va_max[0, tid_max == int64_max] = 5.0
        va_max[1, tid_max == int64_max] = 1.0
        # Inject an outlier spike at (5, 6): MUST be caught by _same_id_masked_median (fails if 32-bit truncated!)
        va_max[0, 5, 6] = 60.0
        va_max[1, 5, 6] = -40.0

        res3_max = tl.step3_thing_motion(va_max, -va_max, tid_max, None, grid, threshold_scale=1.0)
        self.assertTrue(bool(res3_max.rejected_mask[5, 6]), "INT64_MAX outlier spike not rejected (32-bit median truncation)!")
        self.assertAlmostEqual(float(res3_max.ma_cell[0, 5, 6].item()), 5.0, places=1)
        # Rim extension MUST extend int64_max onto row 1 (fails if INT64_MAX collides with large_id sentinel!)
        self.assertEqual(int(res3_max.ext_id[1, 6].item()), int64_max, "INT64_MAX failed _rim_extend_cells sentinel check!")
        self.assertAlmostEqual(float(res3_max.ma_cell[0, 1, 6].item()), 5.0, places=2)

        # Also test compute_chaining_drift_stats with INT64_MAX + smaller equal-area ID (overflow-proof sort!)
        tid_sort = torch.zeros((HC, WC), dtype=torch.int64)
        tid_sort[1:4, 1:4] = int64_max      # 9 cells
        tid_sort[6:9, 6:9] = 42             # 9 cells (tie -> smaller ID 42 MUST sort first!)
        tid_sort[1:5, 8:11] = int64_max - 1 # 12 cells (largest -> MUST sort first!)
        v_sort = torch.zeros((2, HC, WC))
        v_sort[0] = 4.0
        stats_max = tl.compute_chaining_drift_stats(tid_sort, v_sort, top_k=5)
        self.assertEqual([s.thing_id for s in stats_max], [int64_max - 1, 42, int64_max])

        # 2. Two distinct Things meeting Scene inside the EXACT SAME 16x16 tile (ty=1, tx=2: y in [16..32), x in [32..48)):
        #    Full-height vertical strips separated by an 8-px Scene channel [36..44) down the middle of the tile:
        #      - Cell col 4 [x in 32..40]: Thing 1 (id=5) IN FRONT of Scene (+16/16 = +1.0)
        #      - Cell col 5 [x in 40..48]: Thing 2 (id=20) BEHIND Scene (-16/16 = -1.0)
        H2, W2 = 32, 48
        H4, W4 = 2 * H2, 2 * W2
        HC2, WC2 = H2 // 4, W2 // 4
        HT2, WT2 = HC2 // 2, WC2 // 2
        id1, id2 = 5, 20

        lbl_k = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_k[:, 24:36] = id1       # touches Scene at x=36 (inside cell col 4 & tile (1,2))
        lbl_k[:, 44:60] = id2       # touches Scene at x=44 (inside cell col 5 & SAME tile (1,2)!)
        tid_c2 = torch.zeros((HC2, WC2), dtype=torch.int64)
        tid_c2[:, 3:5] = id1        # cell (2, 4) belongs to Thing 1
        tid_c2[:, 5:8] = id2        # cell (3, 5) belongs to Thing 2

        ma2 = torch.zeros((2, H2, W2))
        ma2[0, (lbl_k == id1)[::2, ::2]] = -2.0  # -4 full-px in k+1 (36 -> 32), +4 full-px in k-1 (36 -> 40, 4 px away from x=44)
        ma2[0, (lbl_k == id2)[::2, ::2]] = 4.0   # +8 full-px right
        mb2 = -ma2
        wa2 = torch.zeros((2, H2, W2))
        wb2 = torch.zeros((2, H2, W2))

        lbl_n = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_n[:, 20:32] = id1       # Thing 1 edge moved WITH Thing 1 (36 -> 32) => IN FRONT (+1.0)!
        lbl_n[:, 44:60] = id2       # Thing 2 edge stayed FIXED WITH Scene (44)  => BEHIND (-1.0)!
        lbl_p = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_p[:, 28:40] = id1       # Thing 1 edge moved WITH Thing 1 (36 -> 40) => IN FRONT (+1.0)!
        lbl_p[:, 44:60] = id2       # Thing 2 edge stayed FIXED WITH Scene (44)  => BEHIND (-1.0)!

        act_one = torch.zeros((HT2, WT2), dtype=torch.bool)
        act_one[1, 2] = True
        s5_dual = tl.step5_front_behind_order(
            lbl_k, lbl_n, lbl_p, ma2, mb2, wa2, wb2, act_one, thing_id_cell=tid_c2
        )
        # In the EXACT SAME tile (1, 2), cell (2, 4) (Thing 1) MUST be > +0.8 and cell (3, 5) (Thing 2) MUST be < -0.8!
        self.assertGreater(float(s5_dual.q_cell[2, 4].item()), 0.8, "Thing 1 q_cell cancelled by Thing 2 in same tile!")
        self.assertLess(float(s5_dual.q_cell[3, 5].item()), -0.8, "Thing 2 q_cell cancelled by Thing 1 in same tile!")

        # 3. Trailing border-strip refinement (x4 in [80..83], y4 in [56..59]) on non-mult-4 (30x42 -> 60x84) via run_things_lite_stations34!
        #    Place a REAL foreground/scene edge inside [56:60, 80:84]:
        #      - Cell (6, 9) covering y4=[48..56), x4=[72..80) is 100% foreground -> clamped coarse_id4[56:60, 80:84] is ALL foreground!
        #      - Inside the trailing strip [56:60, 80:84], y4 in [56, 57] is true foreground while y4 in [58, 59] is true static scene!
        #      - Thus [58:60, 80:84] MUST genuinely flip from clamped coarse foreground to scene (fails if tile (3, 5) is omitted!).
        Hn, Wn = 30, 42
        H4n, W4n = 2 * Hn, 2 * Wn  # 60 x 84
        HCn, WCn = Hn // 4, Wn // 4  # 7 x 10 (trailing strip x4=80..83, y4=56..59!)
        yyn, xxn = torch.meshgrid(torch.arange(H4n, dtype=torch.float32), torch.arange(W4n, dtype=torch.float32), indexing="ij")
        bg_vx, fg_vx = 0.0, -3.5  # |fg_vx| = 3.5 > 2.2 half-px Step 1 threshold; moves left -7 full-px so visible in frame 2!
        frames_b: List[Tuple[torch.Tensor, torch.Tensor]] = []
        fg_masks_b: List[torch.Tensor] = []
        for t in range(4):
            bg_y = (240.0 + 70.0 * torch.sin(xxn * 0.41) + 50.0 * torch.cos(yyn * 0.31)).clamp(100.0, 420.0)
            fg_y = (780.0 + 90.0 * torch.sin((xxn - 2.0 * fg_vx * t) * 0.45) + 40.0 * torch.cos(yyn * 0.33)).clamp(620.0, 940.0)
            # In frame t=1: foreground covers y4 in [48..58), x4 in [68..84) -> cell row 5 is Scene, cell row 6 is Thing,
            # forcing trailing tile (ty=3, tx=5) to be ACTIVE and refine the edge at y4=58 inside [56..60, 80..84)!
            x0 = 68.0 + 2.0 * fg_vx * (t - 1)
            fg4_b = (xxn >= x0) & (xxn < x0 + 16.0) & (yyn >= 48.0) & (yyn < 58.0)
            Y4_b = torch.where(fg4_b, fg_y, bg_y)
            UV_b = torch.full((2, Hn, Wn), 512.0)
            frames_b.append((Y4_b, UV_b))
            fg_masks_b.append(fg4_b[::2, ::2])

        raw_b: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        cam_b: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        for k_i in range(3):
            fc_a = Fn.avg_pool2d(fg_masks_b[k_i][None, None].float(), 4)[0, 0] > 0.25
            fc_b = Fn.avg_pool2d(fg_masks_b[k_i + 1][None, None].float(), 4)[0, 0] > 0.25
            F = torch.zeros((3, HCn, WCn)); G = torch.zeros((3, HCn, WCn))
            F[0] = torch.where(fc_a, fg_vx, bg_vx)
            G[0] = torch.where(fc_b, -fg_vx, -bg_vx)
            F[2] = 2.0; G[2] = 2.0
            raw_b[k_i] = (F, G)
            cam_b[k_i] = (torch.zeros((2, HCn, WCn)), torch.zeros((2, HCn, WCn)))

        src_b = SyntheticSource(frames_yu=frames_b, raw_pairs=raw_b, camera_pairs=cam_b, source_id="syn_trail")
        reg = load_registry()
        _, sw = reg.resolve_preset("L12")
        dev = torch.device("cpu")
        st1_b, eff_b = run_station1_time(src_b, 1, 0.4, sw)
        st2_b = run_station2_motion_in(eff_b, st1_b, sw, dev)
        tl_b = tl.run_things_lite_stations34(eff_b, st1_b, st2_b, sw, dev, threshold_scale=1.0, tile_pool_cap_frac=1.0)
        f1_b = tl_b.frames[1]
        self.assertEqual(f1_b.fg4_pre_pull.shape, (H4n, W4n))
        # Verify trailing tile grid allocates column 5 (x4 in [80..83]) and activates tile (3, 5)!
        self.assertEqual(tuple(f1_b.step4.active_tile_mask.shape), (4, 6))
        self.assertTrue(bool(f1_b.step4.active_tile_mask[3, 5]), "Trailing tile (3, 5) covering x4=[80..83] must be active!")
        # Verify clamped coarse_id4 was ALL foreground on [56:60, 80:84] before Step 4 refinement!
        yy_c = torch.div(torch.arange(H4n), tl.CELL_FULL_PX, rounding_mode="floor").clamp(0, HCn - 1)
        xx_c = torch.div(torch.arange(W4n), tl.CELL_FULL_PX, rounding_mode="floor").clamp(0, WCn - 1)
        coarse_id4_b = f1_b.step2.thing_id[yy_c[:, None], xx_c[None, :]]
        self.assertTrue(bool((coarse_id4_b[56:60, 80:84] > 0).all()), "Clamped coarse_id4[56:60, 80:84] must start as all-foreground!")
        # Non-vacuous refinement proof: foreground half [56:58, 80:84] stays fg while scene half [58:60, 80:84] MUST flip to scene!
        self.assertTrue(bool(f1_b.fg4_pre_pull[56:58, 80:84].all()), "Trailing strip foreground half [56:58, 80:84] missed!")
        self.assertFalse(bool(f1_b.fg4_pre_pull[58:60, 80:84].any()), "Trailing strip scene half [58:60, 80:84] failed to flip from clamped coarse foreground to scene!")

        # 4. Single NaN pixel in Y4 stays isolated in Step 4 (does NOT poison valid neighbors via w_nb -> den_tot = NaN!)
        Y4_nan = torch.full((64, 64), 300.0)
        Y4_nan[20, 20] = float("nan")
        tid_n = torch.zeros((8, 8), dtype=torch.int64)
        tid_n[2:6, 2:6] = 3
        z_n = torch.zeros((2, 8, 8))
        res4_nan = tl.step4_outline_refinement(
            Y4=Y4_nan, UV_half=None, J4=torch.full((64, 64), 300.0), J_uv=None,
            K4=torch.full((64, 64), 300.0), K_uv=None,
            thing_id=tid_n, is_unsure=torch.zeros((8, 8), dtype=torch.bool),
            ma_cell=z_n, mb_cell=z_n, wa_cell=z_n, wb_cell=z_n, sc=8.0, tile_pool_cap_frac=1.0,
        )
        # Adjacent valid neighbor (20, 21) MUST NOT be poisoned to unknown by single NaN pixel at (20, 20)!
        self.assertFalse(bool(res4_nan.unknown4[20, 21]), "Single NaN Y4 pixel poisoned adjacent neighbor via w_nb!")

    def test_step2_u_shaped_component_merges_in_12_fixed_rounds(self):
        """A U-shaped moving object (reversing scanline order) merges cleanly into 1 connected ID in R=12 fixed rounds."""
        HC, WC = 16, 20
        thing_mask = torch.zeros((HC, WC), dtype=torch.bool)
        thing_mask[2:14, 2:5] = True    # left arm
        thing_mask[11:14, 2:17] = True  # bottom bridge
        thing_mask[2:14, 14:17] = True  # right arm (higher column indices!)
        v_c = torch.zeros((2, HC, WC))
        v_c[0, thing_mask] = 7.0
        res2 = tl.step2_connected_things(v_c, thing_mask, threshold_scale=1.0, rounds=12)
        self.assertEqual(res2.num_pieces, 1, f"U-shape split into {res2.num_pieces} pieces!")
        self.assertEqual(res2.largest_pieces[0].cell_count, int(thing_mask.sum().item()))

    def test_step5_two_moving_things_subcell_boundary_and_oob_undecided(self):
        """Step 5 resolves Thing 1 vs Thing 2 order even across a sub-cell refined boundary (using cell-level ID lookup)
        without corrupting Thing-vs-Scene q_cell, AND flags OOB carry boundaries as undecided."""
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W  # 64 x 96
        HC, WC = H // 4, W // 4  # 8 x 12
        HT, WT = HC // 2, WC // 2  # 4 x 6

        id1, id2 = 5, 20
        # Coarse cell boundary at cell col 6 (x4 = 48), while Step 4 refined sub-cell boundary sits at x4 = 45 (inside col 5!)
        tid_c = torch.zeros((HC, WC), dtype=torch.int64)
        tid_c[:, 2:6] = id1   # x4 in [16..48)
        tid_c[:, 6:10] = id2  # x4 in [48..80)
        ma_c = torch.zeros((2, HC, WC))
        ma_c[0, tid_c == id1] = 4.0   # +8 full-px right
        ma_c[0, tid_c == id2] = -4.0  # -8 full-px left
        mb_c = -ma_c
        ma_h = Fn.interpolate(ma_c[None], size=(H, W), mode="nearest")[0]
        mb_h = Fn.interpolate(mb_c[None], size=(H, W), mode="nearest")[0]
        wa_h = torch.zeros((2, H, W))
        wb_h = torch.zeros((2, H, W))
        act_tiles = torch.ones((HT, WT), dtype=torch.bool)

        # Frame k: Thing 1 occupies [16:45], Thing 2 occupies [45:80] (sub-cell boundary at x4=45 inside Thing 1's cell!)
        # Thing 2 (id=20) is IN FRONT of Thing 1 (id=5) -> shared boundary moves LEFT by -8 px (to x4=37 in k+1, x4=53 in k-1)!
        lbl_k = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_k[:, 16:45] = id1
        lbl_k[:, 45:80] = id2
        lbl_n = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_n[:, 24:37] = id1
        lbl_n[:, 37:72] = id2
        lbl_p = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_p[:, 8:53] = id1
        lbl_p[:, 53:88] = id2

        s5 = tl.step5_front_behind_order(
            lbl_k, lbl_n, lbl_p, ma_h, mb_h, wa_h, wb_h, act_tiles,
            thing_id_cell=tid_c, ma_cell=ma_c, mb_cell=mb_c, ext_id_cell=tid_c,
        )
        # Thing 2 (id=20) is IN FRONT of Thing 1 (id=5) -> pair_orders[(20, 5)] > 0.8 and (5, 20) < -0.8!
        self.assertGreater(s5.pair_orders[(id2, id1)], 0.8)
        self.assertLess(s5.pair_orders[(id1, id2)], -0.8)
        # Both Thing 1 and Thing 2 are STILL in front of Scene (q_cell > 0.8, NOT flipped negative by id2 > id1!)
        self.assertGreater(s5.pair_orders[(id1, 0)], 0.8)
        self.assertGreater(s5.pair_orders[(id2, 0)], 0.8)
        self.assertTrue(bool((s5.q_cell[tid_c == id1] > 0.8).all()))
        self.assertTrue(bool((s5.q_cell[tid_c == id2] > 0.8).all()))

        # OOB carry test: boundary at x4 = 3 with huge left motion vx = -10 half-px (-20 full-px -> OOB in k+1)
        # and no k-1 neighbour -> carry lands OOB -> undecided_order4 MUST be True!
        lbl_edge = torch.zeros((H4, W4), dtype=torch.int64)
        lbl_edge[:, 0:4] = id1
        ma_oob = torch.zeros((2, H, W))
        ma_oob[0] = -10.0
        s5_oob = tl.step5_front_behind_order(lbl_edge, lbl_edge.clone(), None, ma_oob, -ma_oob, wa_h, wb_h, act_tiles)
        self.assertGreater(s5_oob.undecided_tiles, 0)
        self.assertTrue(bool(s5_oob.undecided_order4.any()))

    def test_odd_non_multiple_of_16_resolution_end_to_end(self):
        """Non-multiple-of-16 / odd-cell resolution (H=28, W=36 -> HC=7, WC=9) executes all 5 steps cleanly."""
        H, W = 28, 36
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4  # 7 x 9 (odd cell dimensions!)
        yy, xx = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
        Y4 = 300.0 + 50.0 * torch.sin(xx * 0.3) + 40.0 * torch.cos(yy * 0.25)
        UV_h = torch.full((2, H, W), 512.0)
        I_h = ops.half_frame(Y4, UV_h)
        v_a = torch.zeros((2, HC, WC))
        v_a[0, 2:5, 3:7] = 5.0
        wa = torch.zeros((2, HC, WC))
        out = tl.run_things_lite_frame(
            frame_idx=0, Y4=Y4, UV_half=UV_h, I_half=I_h, v_a_cell=v_a, v_b_cell=-v_a,
            wa_cell=wa, wb_cell=wa, J4=Y4, J_uv=UV_h, J_half=I_h, K4=Y4, K_uv=UV_h, K_half=I_h,
        )
        self.assertEqual(out.fg4_pre_pull.shape, (H4, W4))
        self.assertEqual(out.T_mat.shape, (H, W))
        self.assertEqual(out.ma_mb[0].shape, (2, H, W))
        self.assertTrue(bool(torch.isfinite(out.ma_mb[0]).all()))
        self.assertTrue(bool(torch.isfinite(out.ma_mb[1]).all()))

    def test_zero_stray_pyc_or_cache_files_written(self):
        """Running with -B leaves zero stray .pyc files for our two files."""
        st_pyc_dir = os.path.join(DJ_ROOT, "stations", "__pycache__")
        if os.path.isdir(st_pyc_dir):
            bad_st = [f for f in os.listdir(st_pyc_dir) if f.startswith("things_lite")]
            self.assertEqual(bad_st, [], f"Stray pyc found in stations/__pycache__: {bad_st}")
        ts_pyc_dir = os.path.join(DJ_ROOT, "tests", "__pycache__")
        if os.path.isdir(ts_pyc_dir):
            bad_ts = [f for f in os.listdir(ts_pyc_dir) if f.startswith("test_things_lite_cpu")]
            self.assertEqual(bad_ts, [], f"Stray pyc found in tests/__pycache__: {bad_ts}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
