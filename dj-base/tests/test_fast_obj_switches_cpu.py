"""test_fast_obj_switches_cpu.py: Pure-CPU unit + negative-control test suite for Entry #22 switches.

Tests (strictly CPU-only, zero GPU usage, zero stray cache files):
  1. Metadata & AST lint verification on `stations/fast_obj_switches.py` (with lint negative control).
  2. Item 8 (`cam_residual`): moving object vs stationary white post, hidden-mask abstention,
     near-fence parallax depth-step guard (with same-input negative control proving hazard is real),
     1-direction-only & opposite-sign flicker negative controls, and bounded never-sole-judge blending.
  3. Item 9 (`face_whole`): `kFaceMask` binary file roundtrip + explicit absence diagnostics,
     confident slow-moving face protected from scene drop and spurious interior cuts,
     covering/occlusion over half a face STILL cuts cleanly (not a hard ban), and wrong-mask
     negative controls on plain & camera-consistent static walls (zero spurious foreground ghosting).
  4. Item 10 (`thing_ids`): exact Hungarian optimality vs greedy negative control + >32 objects
     (no small-blob cap), 12-frame sequence with 3 moving objects (2-frame occlusion -> "expected, not seen"
     with render_weight=0.0 -> exact ID re-acquisition; 1 split & 1 join marked unsure; exact
     `id_retention_10f` verified on both full and partial retention), occlusion hold retirement,
     and hard reset at scene cut with zero leakage.
  5. Shutter & motion-blur length candidate (`estimate_shutter_and_blur_length` + `deconvolve_blob_blur_moments`):
     synthetic box-blurred moving edges at known blur lengths (2, 6, 10 px) in horizontal, diagonal,
     and normalized ranges recover monotonic blur length & shutter estimate cleanly, plus sharp-edge
     and static-frame negative controls.
"""
from __future__ import annotations

import os

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["ME_DEV"] = "cpu"
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

import ast
import math
import re
import struct
import sys
import tempfile
import unittest
from typing import List, Tuple

import torch
import torch.nn.functional as Fn

# Hard pure-CPU guard (ZERO GPU execution allowed!)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

DJ_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
if DJ_ROOT not in sys.path:
    sys.path.insert(0, DJ_ROOT)

from settings import VALID_CARD_FORMS
from stations import fast_obj_switches as fos


# ==============================================================================
# 1. Metadata, AST Lint & Hygiene Tests
# ==============================================================================
class TestMetadataAndASTLint(unittest.TestCase):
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

    def test_ast_lint_negative_control_catches_violations(self):
        bad = 'import opt6_pieces\nX = "Jockey"\nP = "B21"\nH = 1080\n'
        viols = self._scan_source(bad, "<bad>")
        self.assertGreaterEqual(len(viols), 4, f"Expected >= 4 violations, got {viols}")

    def test_fast_obj_switches_passes_zero_clip_names_and_sizes_ast_lint(self):
        target = os.path.join(DJ_ROOT, "stations", "fast_obj_switches.py")
        with open(target, "r", encoding="utf-8") as fh:
            src = fh.read()
        viols = self._scan_source(src, "stations/fast_obj_switches.py")
        self.assertEqual(viols, [], f"AST lint violations:\n" + "\n".join(viols))

    def test_switch_card_metadata_valid_and_honest(self):
        self.assertEqual(set(fos.SWITCH_METADATA.keys()), {"cam_residual", "face_whole", "thing_ids"})
        self.assertEqual(fos.SWITCH_METADATA["cam_residual"].card_form, "half size")
        self.assertEqual(fos.SWITCH_METADATA["face_whole"].card_form, "cells")
        self.assertEqual(fos.SWITCH_METADATA["thing_ids"].card_form, "cells")
        self.assertTrue(fos.SWITCH_METADATA["thing_ids"].marked_only)

        for name, meta in list(fos.SWITCH_METADATA.items()) + [("shutter", fos.SHUTTER_BLUR_CANDIDATE_META)]:
            self.assertIn(meta.card_form, VALID_CARD_FORMS, f"{name} invalid card_form={meta.card_form!r}")
            self.assertTrue(math.isfinite(meta.card_ms_est) and meta.card_ms_est > 0.0, f"{name} bad card_ms_est")
            self.assertTrue(meta.card_ms_basis.strip(), f"{name} missing card_ms_basis")

    def test_zero_stray_cache_files_for_new_modules(self):
        st_pyc = os.path.join(DJ_ROOT, "stations", "__pycache__")
        te_pyc = os.path.join(DJ_ROOT, "tests", "__pycache__")
        if os.path.isdir(st_pyc):
            bad_st = [fn for fn in os.listdir(st_pyc) if "fast_obj_switches" in fn]
            self.assertEqual(bad_st, [], f"Stray bytecode found in stations/__pycache__: {bad_st}")
        if os.path.isdir(te_pyc):
            bad_te = [fn for fn in os.listdir(te_pyc) if "test_fast_obj_switches" in fn]
            self.assertEqual(bad_te, [], f"Stray bytecode found in tests/__pycache__: {bad_te}")


# ==============================================================================
# 2. Item 8 — cam_residual Tests
# ==============================================================================
class TestCamResidualCPU(unittest.TestCase):
    def _make_pan_triplet(
        self,
        H: int = 64,
        W: int = 96,
        cam_vx: float = 4.0,
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        """Build 3 panning frames with a stationary white post on bg plane + an independent mover."""
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )

        def _bg(x: torch.Tensor, y: torch.Tensor) -> torch.Tensor:
            y_p = 240.0 + 45.0 * torch.sin(x * 0.25) + 35.0 * torch.cos(y * 0.22)
            u_p = 500.0 + 20.0 * torch.cos(x * 0.18)
            v_p = 520.0 + 20.0 * torch.sin(y * 0.19)
            return torch.stack([y_p, u_p, v_p], dim=0)

        frames = []
        post_x0_cur, post_y0 = 28.0, 22.0
        mover_x0_cur, mover_y0_cur = 62.0, 32.0
        mover_vx_rel, mover_vy_rel = 0.0, 8.0  # Moves vertically independent of horizontal pan!

        for dt in (-1, 0, 1):
            bg = _bg(xx - cam_vx * dt, yy)
            # Stationary white post anchored to background plane (moves strictly with camera!)
            px = post_x0_cur + cam_vx * dt
            post_m = ((xx - px).abs() <= 4.0) & ((yy - post_y0).abs() <= 10.0)
            post_col = torch.tensor([860.0, 512.0, 512.0])[:, None, None]
            img = torch.where(post_m[None], post_col, bg)

            # Independent mover (distinct bright compact/textured patch moving vertically)
            mx = mover_x0_cur + (cam_vx + mover_vx_rel) * dt
            my = mover_y0_cur + mover_vy_rel * dt
            mov_m = ((xx - mx).abs() <= 3.5) & ((yy - my).abs() <= 3.5)
            mov_col = torch.tensor([820.0, 360.0, 680.0])[:, None, None]
            img = torch.where(mov_m[None], mov_col, img)
            frames.append(img)

        cam_to_prev = torch.zeros((2, H, W), dtype=torch.float32)
        cam_to_prev[0] = -cam_vx
        cam_to_next = torch.zeros((2, H, W), dtype=torch.float32)
        cam_to_next[0] = cam_vx

        post_mask_cur = ((xx - post_x0_cur).abs() <= 3.0) & ((yy - post_y0).abs() <= 9.0)
        mover_mask_cur = ((xx - mover_x0_cur).abs() <= 2.5) & ((yy - mover_y0_cur).abs() <= 2.5)
        return frames[0], frames[1], frames[2], cam_to_prev, cam_to_next, post_mask_cur, mover_mask_cur

    def test_mover_vs_stationary_white_post_and_hidden_guard(self):
        Ip, Ic, In, wb, wa, post_m, mov_m = self._make_pan_triplet()
        pieces = torch.zeros(post_m.shape, dtype=torch.int64)
        pieces[post_m] = 1
        pieces[mov_m] = 2

        out = fos.run_cam_residual(Ip, Ic, In, wb, wa, sc=8.0, piece_labels=pieces)

        # Mover gets strong dual-direction same-sign residual -> thing_vote high, scene_vote zero.
        self.assertGreater(float(out.residual_score[mov_m].mean().item()), 10.0)
        self.assertGreater(float(out.thing_vote[mov_m].mean().item()), 0.95)
        self.assertAlmostEqual(float(out.scene_vote[mov_m].mean().item()), 0.0, places=5)

        # Stationary white post gets ~0 residual -> scene_vote high, thing_vote zero.
        self.assertLess(float(out.residual_score[post_m].mean().item()), 0.25)
        self.assertAlmostEqual(float(out.thing_vote[post_m].mean().item()), 0.0, places=5)
        self.assertGreater(float(out.scene_vote[post_m].mean().item()), 0.9)

        # Piece summaries agree with pixel votes.
        self.assertGreater(out.piece_votes[1]["scene_vote"], 0.85)
        self.assertLess(out.piece_votes[1]["thing_vote"], 0.05)
        self.assertGreater(out.piece_votes[2]["thing_vote"], 0.95)
        self.assertLess(out.piece_votes[2]["scene_vote"], 0.05)

        # Hidden guard: marking the stationary white post as hidden (`un`) MUST suppress scene_vote to 0!
        out_hid = fos.run_cam_residual(Ip, Ic, In, wb, wa, sc=8.0, hidden_mask=post_m, piece_labels=pieces)
        self.assertAlmostEqual(float(out_hid.scene_vote[post_m].max().item()), 0.0, places=6)
        self.assertAlmostEqual(out_hid.piece_votes[1]["scene_vote"], 0.0, places=6)
        self.assertGreater(out_hid.piece_votes[1]["hidden_frac"], 0.99)
        # Unhidden mover is unaffected.
        self.assertGreater(out_hid.piece_votes[2]["thing_vote"], 0.95)

    def test_near_fence_parallax_depth_guard_with_negative_control(self):
        H, W = 64, 96
        cam_vx = 4.0
        fence_parallax_px = 3.0  # Near fence moves at 4 + 3 = 7 px along camera pan
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )

        frames = []
        fence_x_cur = 36.5
        mover_x_cur, mover_y_cur = 68.0, 32.0
        for dt in (-1, 0, 1):
            bg = torch.stack(
                [
                    220.0 + 30.0 * torch.sin((xx - cam_vx * dt) * 0.2),
                    torch.full((H, W), 512.0),
                    torch.full((H, W), 512.0),
                ],
                dim=0,
            )
            # Narrow near fence picket (3 px wide: 35.5, 36.5, 37.5) shifting by cam_vx + 3 = 7 px/frame!
            # Under background-only camera warp (4 px), the picket clears its own footprint by 3 px in BOTH
            # prev and next frames, creating a strong same-polarity false residual without depth-step guard!
            fx = fence_x_cur + (cam_vx + fence_parallax_px) * dt
            fence_m = ((xx - fx).abs() <= 1.1) & (yy >= 12.0) & (yy <= 52.0)
            img = torch.where(fence_m[None], torch.tensor([840.0, 512.0, 512.0])[:, None, None], bg)

            # Independent mover moving vertically (+7 px/frame) on the exact same frame.
            mx = mover_x_cur + cam_vx * dt
            my = mover_y_cur + 7.0 * dt
            mov_m = ((xx - mx).abs() <= 3.0) & ((yy - my).abs() <= 3.0)
            img = torch.where(mov_m[None], torch.tensor([820.0, 400.0, 660.0])[:, None, None], img)
            frames.append(img)

        wb = torch.zeros((2, H, W), dtype=torch.float32)
        wb[0] = -cam_vx
        wa = torch.zeros((2, H, W), dtype=torch.float32)
        wa[0] = cam_vx
        fence_cur = ((xx - fence_x_cur).abs() <= 1.1) & (yy >= 14.0) & (yy <= 50.0)
        mover_cur = ((xx - mover_x_cur).abs() <= 2.0) & ((yy - mover_y_cur).abs() <= 2.0)

        # NEGATIVE CONTROL: depth_step_px = 0.0 -> near fence triggers strong FALSE thing_vote!
        out_unprotected = fos.run_cam_residual(frames[0], frames[1], frames[2], wb, wa, sc=8.0, depth_step_px=0.0)
        self.assertGreater(
            float(out_unprotected.thing_vote[fence_cur].mean().item()),
            0.9,
            "Negative control must show near-fence parallax creates false residual without depth-step allowance",
        )
        self.assertFalse(bool(out_unprotected.near_fence_depth_guard[fence_cur].any()))

        # PROTECTED: depth_step_px = 4.0 -> near fence is caught by depth guard & NOT voted as mover,
        # while the independent vertical mover on the EXACT same frame still votes strongly as mover!
        out_guarded = fos.run_cam_residual(frames[0], frames[1], frames[2], wb, wa, sc=8.0, depth_step_px=4.0)
        self.assertGreater(float(out_guarded.near_fence_depth_guard[fence_cur].float().mean().item()), 0.95)
        self.assertLess(float(out_guarded.thing_vote[fence_cur].mean().item()), 0.05)
        self.assertFalse(bool(out_guarded.near_fence_depth_guard[mover_cur].any()))
        self.assertGreater(float(out_guarded.thing_vote[mover_cur].mean().item()), 0.95)

    def test_one_direction_only_and_opposite_sign_negative_controls(self):
        H, W = 48, 64
        base = torch.full((3, H, W), 300.0)
        Ip = base.clone()
        Ic = base.clone()
        In = base.clone()

        # Patch A: 1-direction-only difference (only I_prev differs, e.g. single-sided occlusion/noise)
        patch_a = torch.zeros((H, W), dtype=torch.bool)
        patch_a[10:20, 10:20] = True
        Ip[0, patch_a] = 700.0  # dm = -400, dp = 0

        # Patch B: opposite-sign temporal flicker (I_prev brighter, I_next darker)
        patch_b = torch.zeros((H, W), dtype=torch.bool)
        patch_b[26:36, 34:44] = True
        Ip[0, patch_b] = 650.0  # dm = -350
        In[0, patch_b] = 50.0   # dp = +250 (opposite sign!)

        z_cam = torch.zeros((2, H, W), dtype=torch.float32)

        # Negative control: naive single-pair |I_cur - I_prev| / sc is huge (> 40 sigma) on BOTH patches!
        naive_single_dir_a = float(((Ic[0] - Ip[0]).abs()[patch_a] / 8.0).mean().item())
        naive_single_dir_b = float(((Ic[0] - Ip[0]).abs()[patch_b] / 8.0).mean().item())
        self.assertGreater(naive_single_dir_a, 40.0)
        self.assertGreater(naive_single_dir_b, 40.0)

        # Dual-direction same-sign check MUST completely reject both patches!
        out = fos.run_cam_residual(Ip, Ic, In, z_cam, z_cam, sc=8.0)
        self.assertAlmostEqual(float(out.signed_luma_residual[patch_a].abs().max().item()), 0.0, places=6)
        self.assertAlmostEqual(float(out.thing_vote[patch_a].max().item()), 0.0, places=6)
        self.assertAlmostEqual(float(out.signed_luma_residual[patch_b].abs().max().item()), 0.0, places=6)
        self.assertAlmostEqual(float(out.thing_vote[patch_b].max().item()), 0.0, places=6)

    def test_never_sole_judge_bounded_vote_combination(self):
        Ip, Ic, In, wb, wa, post_m, mov_m = self._make_pan_triplet()
        out = fos.run_cam_residual(Ip, Ic, In, wb, wa, sc=8.0)
        self.assertLess(out.max_vote_weight, 0.5)

        # Strong Station 3 foreground (1.0) on stationary post cannot be overturned below 0.5 by cam_residual alone.
        base_fg = torch.ones(post_m.shape, dtype=torch.float32)
        blended_fg = fos.combine_cam_residual_station3_vote(base_fg, out)
        self.assertGreater(float(blended_fg[post_m].min().item()), 0.5)

        # Strong Station 3 scene (0.0) on mover cannot be overturned above 0.5 by cam_residual alone.
        base_bg = torch.zeros(mov_m.shape, dtype=torch.float32)
        blended_bg = fos.combine_cam_residual_station3_vote(base_bg, out)
        self.assertLess(float(blended_bg[mov_m].max().item()), 0.5)

        # Borderline Station 3 evidence (0.5) IS cleanly nudged toward thing on mover and scene on post.
        borderline = torch.full(post_m.shape, 0.5, dtype=torch.float32)
        blended_mid = fos.combine_cam_residual_station3_vote(borderline, out)
        self.assertGreater(float(blended_mid[mov_m].mean().item()), 0.62)
        self.assertLess(float(blended_mid[post_m].mean().item()), 0.38)

    def test_nan_inf_resilience_static_camera_sc_zero_and_ranges(self):
        Ip, Ic, In, wb, wa, post_m, mov_m = self._make_pan_triplet()

        # 1) Inject NaN and Inf into camera warps AND input frame pixels -> zero crash, zero NaN/Inf output!
        wb_bad = wb.clone()
        wa_bad = wa.clone()
        wb_bad[0, 5:8, 5:8] = float("nan")
        wa_bad[1, 10:13, 10:13] = float("inf")
        Ic_bad = Ic.clone()
        Ic_bad[0, 2:4, 2:4] = float("nan")
        Ip_bad = Ip.clone()
        Ip_bad[0, 60:62, 60:62] = float("inf")
        pieces = torch.zeros(post_m.shape, dtype=torch.int64)
        pieces[post_m] = 1
        pieces[mov_m] = 2
        pieces[5:8, 5:8] = 3

        out_nan = fos.run_cam_residual(Ip_bad, Ic_bad, In, wb_bad, wa_bad, sc=8.0, piece_labels=pieces)
        for name, t in (
            ("thing_vote", out_nan.thing_vote),
            ("scene_vote", out_nan.scene_vote),
            ("residual_score", out_nan.residual_score),
            ("raw_residual_score", out_nan.raw_residual_score),
            ("signed_luma_residual", out_nan.signed_luma_residual),
        ):
            self.assertTrue(bool(torch.isfinite(t).all().item()), f"{name} contained non-finite values!")
        # Corrupted warp region must be marked invalid with 0 votes.
        self.assertFalse(bool(out_nan.valid_mask[5:8, 5:8].any().item()))
        self.assertAlmostEqual(float(out_nan.thing_vote[5:8, 5:8].max().item()), 0.0, places=6)
        self.assertAlmostEqual(float(out_nan.scene_vote[5:8, 5:8].max().item()), 0.0, places=6)
        # Clean mover remains accurately detected!
        self.assertGreater(float(out_nan.thing_vote[mov_m].mean().item()), 0.95)

        # 2) Static camera (0 flow) + sc = 0.0 -> zero NaN/Inf, clean separation on both [0,1] and [0,255] ranges!
        z_cam = torch.zeros_like(wa)
        H, W = post_m.shape
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32) + 0.5, torch.arange(W, dtype=torch.float32) + 0.5, indexing="ij")
        for scale in (1.0, 255.0):
            bg_s = torch.full((3, H, W), 0.25 * scale)
            f0, f1, f2 = bg_s.clone(), bg_s.clone(), bg_s.clone()
            f0[0, ((xx - 20).abs() <= 2) & ((yy - 32).abs() <= 2)] = 0.85 * scale
            f1[0, ((xx - 30).abs() <= 2) & ((yy - 32).abs() <= 2)] = 0.85 * scale
            f2[0, ((xx - 40).abs() <= 2) & ((yy - 32).abs() <= 2)] = 0.85 * scale
            m_cur = ((xx - 30).abs() <= 1.5) & ((yy - 32).abs() <= 1.5)
            bg_cur = ((xx - 70).abs() <= 3.0) & ((yy - 32).abs() <= 3.0)
            out_s = fos.run_cam_residual(f0, f1, f2, z_cam, z_cam, sc=0.0, depth_step_px=3.0)
            self.assertTrue(bool(torch.isfinite(out_s.residual_score).all().item()))
            self.assertGreater(float(out_s.thing_vote[m_cur].mean().item()), 0.95)
            self.assertGreater(float(out_s.scene_vote[bg_cur].mean().item()), 0.95)
            self.assertFalse(bool(out_s.near_fence_depth_guard.any().item()))

        # 3) Scalar NaN parameter resilience (sc=nan, cam_sigma_px=nan, max_vote_weight=nan, vote_weight=nan)
        out_snan = fos.run_cam_residual(
            Ip, Ic, In, wb, wa, sc=float("nan"), cam_sigma_px=float("nan"), max_vote_weight=float("nan")
        )
        self.assertTrue(bool(torch.isfinite(out_snan.thing_vote).all().item()))
        self.assertTrue(bool(torch.isfinite(out_snan.scene_vote).all().item()))
        self.assertTrue(math.isfinite(out_snan.max_vote_weight) and 0.0 < out_snan.max_vote_weight < 0.5)
        blended_snan = fos.combine_cam_residual_station3_vote(
            torch.full(post_m.shape, 0.5), out_snan, vote_weight=float("nan")
        )
        self.assertTrue(bool(torch.isfinite(blended_snan).all().item()))

    def test_accelerating_camera_near_fence_parallax(self):
        """Camera accelerates: prev step = 2 px, next step = 6 px; near fence at alpha = 0.5
        shifts by 3 px backward (2 + 1) and 9 px forward (6 + 3)."""
        H, W = 64, 112
        cam_prev_step = 2.0  # k -> k-1: wb_x = -2.0
        cam_next_step = 6.0  # k -> k+1: wa_x = +6.0
        alpha = 0.5          # Z_bg / Z_fence - 1 = 0.5 -> fence moves -3.0 toward k-1 and +9.0 toward k+1!
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        fence_x_cur = 40.5
        shifts_bg = (-cam_prev_step, 0.0, cam_next_step)
        frames = []
        for s_bg in shifts_bg:
            bg = torch.stack(
                [
                    210.0 + 25.0 * torch.sin((xx - s_bg) * 0.2),
                    torch.full((H, W), 512.0),
                    torch.full((H, W), 512.0),
                ],
                dim=0,
            )
            # 1-px thin fence picket (x = 40.5 at cur) clears itself in BOTH directions even with 1-px parallax!
            fx = fence_x_cur + (1.0 + alpha) * s_bg
            fm = ((xx - fx).abs() <= 0.55) & (yy >= 12.0) & (yy <= 52.0)
            img = torch.where(fm[None], torch.tensor([850.0, 512.0, 512.0])[:, None, None], bg)
            frames.append(img)

        wb = torch.zeros((2, H, W), dtype=torch.float32)
        wb[0] = -cam_prev_step
        wa = torch.zeros((2, H, W), dtype=torch.float32)
        wa[0] = cam_next_step
        fence_cur = ((xx - fence_x_cur).abs() <= 0.55) & (yy >= 14.0) & (yy <= 50.0)

        # Negative control: without depth_step_px, accelerating near fence triggers false mover vote.
        out_raw = fos.run_cam_residual(frames[0], frames[1], frames[2], wb, wa, sc=8.0, depth_step_px=0.0)
        self.assertGreater(float(out_raw.thing_vote[fence_cur].mean().item()), 0.9)

        # Protected: max parallax offset = alpha * max(2, 6) = 3.0 <= depth_step_px = 3.5 -> guarded!
        out_acc = fos.run_cam_residual(frames[0], frames[1], frames[2], wb, wa, sc=8.0, depth_step_px=3.5)
        self.assertGreater(
            float(out_acc.near_fence_depth_guard[fence_cur].float().mean().item()),
            0.95,
            "Proportional inverse-depth search must guard near-fence parallax under accelerating camera",
        )
        self.assertLess(float(out_acc.thing_vote[fence_cur].mean().item()), 0.05)


# ==============================================================================
# 3. Item 9 — face_whole Tests
# ==============================================================================
class TestFaceWholeCPU(unittest.TestCase):
    def _make_textured_face_luma(self, H: int, W: int, face_box: Tuple[int, int, int, int]) -> torch.Tensor:
        """Create a synthetic frame with a plain wall background and a textured face inside face_box."""
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        y0, x0, y1, x1 = face_box
        img = torch.full((H, W), 380.0, dtype=torch.float32)  # Plain flat wall
        in_face = (yy >= y0) & (yy < y1) & (xx >= x0) & (xx < x1)
        # Facial features (eyes/brows/mouth/contour contrast well above 2*sc)
        face_tex = 520.0 + 110.0 * torch.sin((xx - x0) * 0.45) * torch.cos((yy - y0) * 0.45)
        img = torch.where(in_face, face_tex, img)
        return img

    def test_kfacemask_binary_roundtrip_and_explicit_absence(self):
        src_w, src_h = 128, 96
        boxes = [(32.0, 16.0, 80.0, 64.0, 0.92)]
        payload = fos.pack_kfacemask_bytes(src_w, src_h, boxes, detector_ran=True, include_soft=True)
        with tempfile.TemporaryDirectory() as tmp:
            bin_path = os.path.join(tmp, "frame0.facemask")
            with open(bin_path, "wb") as fh:
                fh.write(payload)
            rec = fos.load_kfacemask(bin_path)
            self.assertTrue(rec.valid)
            self.assertTrue(rec.detector_ran)
            self.assertEqual(rec.absence_reason, "present")
            self.assertEqual((rec.cells_h, rec.cells_w), (6, 8))
            self.assertEqual(len(rec.boxes), 1)
            self.assertAlmostEqual(rec.boxes[0][4], 0.92, places=4)
            # Cell (cy=2, cx=3) covers [48..64] x [32..48], 100% inside box -> score ~ 0.92.
            self.assertAlmostEqual(float(rec.face_prob[2, 3].item()), 0.92, delta=0.01)
            self.assertAlmostEqual(float(rec.face_prob[0, 0].item()), 0.0, places=5)
            self.assertIsNotNone(rec.soft_mask)

            # Missing & corrupt files must fail visibly (Rule 4: zero silent fallbacks).
            missing = fos.load_kfacemask(os.path.join(tmp, "does_not_exist.facemask"))
            self.assertFalse(missing.valid)
            self.assertEqual(missing.absence_reason, "file_not_found")
            corrupt = fos.load_kfacemask(b"BAD_HEADER")
            self.assertFalse(corrupt.valid)
            self.assertEqual(corrupt.absence_reason, "truncated_header")

    def test_kfacemask_1080p_and_non_mult16_soft_mask_and_corrupt_soft_error(self):
        # 1) 1920x1080: cells=120x68, soft=480x270 (1080 is NOT a multiple of 16 -> 480*270 != 480*272!)
        payload_1080 = fos.pack_kfacemask_bytes(1920, 1080, [(400.0, 200.0, 560.0, 360.0, 0.88)], detector_ran=True, include_soft=True)
        rec_infer = fos.load_kfacemask(payload_1080)
        self.assertTrue(rec_infer.valid, f"1080p kFaceMask failed: {rec_infer.absence_reason}")
        self.assertEqual((rec_infer.cells_h, rec_infer.cells_w), (68, 120))
        self.assertIsNotNone(rec_infer.soft_mask, "1080p soft_mask was silently dropped!")
        self.assertEqual(tuple(rec_infer.soft_mask.shape), (270, 480))
        self.assertGreater(float(rec_infer.soft_mask[70, 120].item()), 0.8)

        # Explicit src_hw=(1080, 1920) also succeeds.
        rec_exp = fos.load_kfacemask(payload_1080, src_hw=(1080, 1920))
        self.assertTrue(rec_exp.valid)
        self.assertIsNotNone(rec_exp.soft_mask)
        self.assertEqual(tuple(rec_exp.soft_mask.shape), (270, 480))

        # 2) Non-multiple-of-16 (100x100): cells=7x7, soft=25x25
        payload_100 = fos.pack_kfacemask_bytes(100, 100, [(20.0, 20.0, 60.0, 60.0, 0.80)], detector_ran=True, include_soft=True)
        rec_100 = fos.load_kfacemask(payload_100)
        self.assertTrue(rec_100.valid, f"100x100 kFaceMask failed: {rec_100.absence_reason}")
        self.assertEqual((rec_100.cells_h, rec_100.cells_w), (7, 7))
        self.assertIsNotNone(rec_100.soft_mask)
        self.assertEqual(tuple(rec_100.soft_mask.shape), (25, 25))

        # 3) Truncated kSoftMask payload MUST return valid=False with explicit absence_reason (NO silent drop!)
        trunc_payload = payload_100[:-10]
        rec_trunc = fos.load_kfacemask(trunc_payload)
        self.assertFalse(rec_trunc.valid, "Truncated kSoftMask payload must NOT return valid=True!")
        self.assertNotEqual(rec_trunc.absence_reason, "present")

        # 4) Corrupt .npz file returns explicit absence and closes file handle cleanly on Windows
        with tempfile.TemporaryDirectory() as tmp:
            bad_npz = os.path.join(tmp, "corrupt.npz")
            with open(bad_npz, "wb") as fh:
                fh.write(b"NOT_A_VALID_ZIP_NPZ")
            rec_bad = fos.load_kfacemask(bad_npz)
            self.assertFalse(rec_bad.valid)
            self.assertEqual(rec_bad.absence_reason, "corrupt_npz_file")

        # 5) Independent raw struct.pack kFaceMask fixture (Rule 3: non-self-referenced FaceMask.h binary check!)
        #    src=64x48 -> cells=4x3 (12 B), soft=16x12 (192 B), 1 box at (16, 16, 48, 32), score=0.80, flags=0x03.
        raw_hdr = struct.pack("<IHBBHHHBB", 0x45434146, 1, 16, 0x03, 4, 3, 1, 4, 0)
        raw_boxes = struct.pack("<5f", 16.0, 16.0, 48.0, 32.0, 0.80) + bytes(31 * 20)
        raw_cells = bytearray(4 * 3)
        raw_cells[1 * 4 + 1] = 204  # 0.80 * 255
        raw_cells[1 * 4 + 2] = 204
        raw_soft = bytes([128] * (16 * 12))
        rec_raw = fos.load_kfacemask(raw_hdr + raw_boxes + bytes(raw_cells) + raw_soft)
        self.assertTrue(rec_raw.valid)
        self.assertTrue(rec_raw.single_plane)
        self.assertEqual((rec_raw.cells_h, rec_raw.cells_w), (3, 4))
        self.assertAlmostEqual(float(rec_raw.face_prob[1, 1].item()), 204.0 / 255.0, places=5)
        self.assertIsNotNone(rec_raw.soft_mask)
        self.assertEqual(tuple(rec_raw.soft_mask.shape), (12, 16))

        # 6) Valid payload with detector_ran=False MUST report explicit "detector_did_not_run" diagnostic!
        raw_norun = fos.pack_kfacemask_bytes(64, 64, [], detector_ran=False, include_soft=True)
        out_norun = fos.run_face_whole(raw_norun, (32, 32))
        self.assertEqual(out_norun.absence_reason, "detector_did_not_run")
        self.assertEqual(out_norun.diagnostics.get("reason"), "detector_did_not_run")

    def test_binary_kfacemask_single_plane_scores_055_and_065_not_squared(self):
        # Entry #35 YuNet [0.50, 0.90] confidence ramp (no binary 0.50 cut ban, no score^2 squaring):
        # - Marginal score=0.55 just above YuNet's 0.50 floor gets weak proportional hint weight (<0.35),
        #   does NOT hard-ban cuts, and does NOT force fg promotion.
        # - High-confidence single-plane score=0.85 & 0.90 MUST NOT be squared (effective_weight >= 0.85),
        #   protect the slow moving face (>0.95), and suppress spurious interior cuts (== 0).
        H, W = 64, 64  # Half-res; source = 128x128
        face_box = (16, 16, 48, 48)
        luma = self._make_textured_face_luma(H, W, face_box)
        face_px = torch.zeros((H, W), dtype=torch.bool)
        face_px[16:48, 16:48] = True
        motion_diff = torch.zeros((H, W), dtype=torch.float32)
        motion_diff[face_px] = 2.1  # Below motion_tol = 3.0
        base_fg = motion_diff > 3.0
        spurious_cut = torch.zeros((H, W), dtype=torch.bool)
        spurious_cut[16:48, 31:33] = True

        weights = {}
        for score in (0.55, 0.70, 0.85, 0.90):
            raw = fos.pack_kfacemask_bytes(128, 128, [(32.0, 32.0, 96.0, 96.0, score)], detector_ran=True)
            out = fos.run_face_whole(
                raw,
                (H, W),
                motion_diff=motion_diff,
                motion_tol=3.0,
                base_fg=base_fg,
                proposed_interior_cut=spurious_cut,
                luma=luma,
                sc=8.0,
            )
            w_mean = float(out.effective_weight[face_px].mean().item())
            weights[score] = w_mean
            if score == 0.55:
                self.assertLess(w_mean, 0.35, f"Marginal 0.55 score got excessive weight {w_mean:.3f}")
                self.assertGreater(
                    int(out.updated_interior_cut[spurious_cut].sum().item()),
                    0,
                    "Marginal 0.55 score must NOT hard-ban interior cuts!",
                )
            elif score >= 0.85:
                self.assertGreaterEqual(
                    w_mean,
                    0.84,
                    f"High single-plane score={score} degraded/squared to {w_mean:.3f}!",
                )
                self.assertGreater(
                    float(out.updated_fg[face_px].float().mean().item()),
                    0.95,
                    f"High single-plane kFaceMask score={score} failed to protect slow face!",
                )
                self.assertEqual(
                    int(out.updated_interior_cut[spurious_cut].sum().item()),
                    0,
                    f"High single-plane kFaceMask score={score} failed to suppress spurious interior cut!",
                )
        self.assertLess(weights[0.55], weights[0.70])
        self.assertLess(weights[0.70], weights[0.85])
        self.assertLess(weights[0.85], weights[0.90])

    def test_confident_face_protected_from_scene_drop_and_spurious_cut(self):
        H, W = 64, 64  # Half-res; 16-px source cell == 8 half-px cell -> 8x8 cell grid
        face_box = (16, 16, 48, 48)  # cells [2..6, 2..6]
        luma = self._make_textured_face_luma(H, W, face_box)

        face_cells = torch.zeros((2, 8, 8), dtype=torch.float32)
        face_cells[0, 2:6, 2:6] = 0.95  # face_prob
        face_cells[1, 2:6, 2:6] = 0.92  # confidence

        face_mask_px = torch.zeros((H, W), dtype=torch.bool)
        face_mask_px[16:48, 16:48] = True

        # Face has small real motion (2.0 half-px), below Station 3 motion_tol = 3.0 half-px.
        motion_diff = torch.zeros((H, W), dtype=torch.float32)
        motion_diff[face_mask_px] = 2.0
        motion_tol = 3.0

        # Naive motion-only Station 3 drops the entire slow face to scene (negative control!).
        base_fg = motion_diff > motion_tol
        self.assertEqual(int(base_fg[face_mask_px].sum().item()), 0, "Negative control: slow face dropped without face_whole")

        # Proposed spurious interior cut slicing vertically through the middle of the face (NO covering!).
        spurious_cut = torch.zeros((H, W), dtype=torch.bool)
        spurious_cut[16:48, 31:33] = True

        out = fos.run_face_whole(
            face_cells,
            (H, W),
            motion_diff=motion_diff,
            motion_tol=motion_tol,
            base_fg=base_fg,
            proposed_interior_cut=spurious_cut,
            covering_evidence=torch.zeros((H, W), dtype=torch.float32),
            luma=luma,
            sc=8.0,
        )

        # Protected from scene drop (threshold raised smoothly, NOT a hard ban <= 2.0).
        self.assertGreater(float(out.scene_drop_threshold_scale[face_mask_px].mean().item()), 1.7)
        self.assertLessEqual(float(out.scene_drop_threshold_scale[face_mask_px].max().item()), 2.0)
        self.assertIsNotNone(out.updated_fg)
        self.assertGreater(float(out.updated_fg[face_mask_px].float().mean().item()), 0.99)

        # Spurious interior cut through uncovered face is suppressed!
        self.assertIsNotNone(out.updated_interior_cut)
        self.assertEqual(int(out.updated_interior_cut[spurious_cut].sum().item()), 0)

    def test_covering_over_half_face_still_cuts_cleanly(self):
        H, W = 64, 64
        face_box = (16, 16, 48, 48)
        luma = self._make_textured_face_luma(H, W, face_box)

        face_cells = torch.zeros((2, 8, 8), dtype=torch.float32)
        face_cells[0, 2:6, 2:6] = 0.95
        face_cells[1, 2:6, 2:6] = 0.95

        motion_diff = torch.zeros((H, W), dtype=torch.float32)
        motion_diff[16:48, 16:48] = 2.2
        base_fg = torch.zeros((H, W), dtype=torch.bool)
        base_fg[16:48, 16:48] = True

        # Covering/occluder passes over the RIGHT half of the face (x >= 32), creating a real cut at x=32..33,
        # while a spurious cut exists on the uncovered LEFT half at x=22..23.
        covering = torch.zeros((H, W), dtype=torch.float32)
        covering[16:48, 32:48] = 1.0

        proposed_cut = torch.zeros((H, W), dtype=torch.bool)
        real_occluder_cut = torch.zeros((H, W), dtype=torch.bool)
        real_occluder_cut[16:48, 32:34] = True
        spurious_left_cut = torch.zeros((H, W), dtype=torch.bool)
        spurious_left_cut[16:48, 22:24] = True
        proposed_cut = real_occluder_cut | spurious_left_cut

        out = fos.run_face_whole(
            face_cells,
            (H, W),
            motion_diff=motion_diff,
            motion_tol=3.0,
            base_fg=base_fg,
            proposed_interior_cut=proposed_cut,
            covering_evidence=covering,
            luma=luma,
            sc=8.0,
        )

        # Covering MUST override face continuity -> real occluder cut survives 100%!
        self.assertTrue(bool(out.covering_override_mask[real_occluder_cut].all()))
        self.assertAlmostEqual(float(out.cut_suppression[real_occluder_cut].max().item()), 0.0, places=6)
        self.assertEqual(
            int(out.updated_interior_cut[real_occluder_cut].sum().item()),
            int(real_occluder_cut.sum().item()),
            "Covering over half a face MUST still cut cleanly (not a hard ban!)",
        )
        # Uncovered left half STILL suppresses the spurious interior cut!
        self.assertEqual(int(out.updated_interior_cut[spurious_left_cut].sum().item()), 0)

    def test_moderate_covering_override_consistency_and_textured_wall_noisy_motion_veto(self):
        H, W = 64, 64
        face_box = (16, 16, 48, 48)
        luma = self._make_textured_face_luma(H, W, face_box)
        face_cells = torch.zeros((2, 8, 8), dtype=torch.float32)
        face_cells[0, 2:6, 2:6] = 0.95
        face_cells[1, 2:6, 2:6] = 0.95

        # 1) Moderate covering (cov = 0.35 and 0.40): covering_override_mask MUST agree with updated_interior_cut!
        occl_cut = torch.zeros((H, W), dtype=torch.bool)
        occl_cut[16:48, 32:34] = True
        for cov_val in (0.35, 0.40):
            cov = torch.zeros((H, W), dtype=torch.float32)
            cov[16:48, 32:48] = cov_val
            out_mod = fos.run_face_whole(
                face_cells,
                (H, W),
                motion_diff=torch.full((H, W), 2.2),
                motion_tol=3.0,
                base_fg=torch.ones((H, W), dtype=torch.bool),
                proposed_interior_cut=occl_cut,
                covering_evidence=cov,
                luma=luma,
                sc=8.0,
            )
            self.assertTrue(bool(out_mod.covering_override_mask[occl_cut].all().item()))
            self.assertEqual(
                int(out_mod.updated_interior_cut[occl_cut].sum().item()),
                int(occl_cut.sum().item()),
                f"Contradiction at cov={cov_val}: covering_override_mask=True yet updated_interior_cut killed cut!",
            )

        # 2) Textured static wall with noisy sub-threshold matcher motion (2.2 half-px) + cam_residual_thing_vote = 0.0:
        #    MUST veto false face mask and produce ZERO spurious foreground pixels!
        tex_wall = self._make_textured_face_luma(H, W, (0, 0, H, W))
        wall_box = torch.zeros((H, W), dtype=torch.bool)
        wall_box[16:48, 16:48] = True
        noisy_motion = torch.zeros((H, W), dtype=torch.float32)
        noisy_motion[wall_box] = 2.2
        out_tex_wall = fos.run_face_whole(
            face_cells,
            (H, W),
            motion_diff=noisy_motion,
            motion_tol=3.0,
            base_fg=torch.zeros((H, W), dtype=torch.bool),
            luma=tex_wall,
            cam_residual_thing_vote=torch.zeros((H, W), dtype=torch.float32),
            sc=8.0,
        )
        self.assertTrue(bool(out_tex_wall.wall_guard_suppressed[wall_box].all().item()))
        self.assertEqual(
            int(out_tex_wall.updated_fg.sum().item()),
            0,
            "False face mask on textured static wall with noisy matcher flow promoted wall to foreground!",
        )

        # 3) Positive contrast check: real slow-moving textured face with patchy cam_residual (extrema firing
        #    on checkerboard texture peaks, 0 on zero-crossings) MUST remain whole and NOT be carved!
        patchy_cr = torch.zeros((H, W), dtype=torch.float32)
        patchy_cr[16:48:4, 16:48:4] = 0.85
        out_real_patchy = fos.run_face_whole(
            face_cells,
            (H, W),
            motion_diff=noisy_motion,
            motion_tol=3.0,
            base_fg=torch.zeros((H, W), dtype=torch.bool),
            luma=luma,
            cam_residual_thing_vote=patchy_cr,
            sc=8.0,
        )
        self.assertFalse(bool(out_real_patchy.wall_guard_suppressed[wall_box].any().item()))
        self.assertGreater(float(out_real_patchy.updated_fg[wall_box].float().mean().item()), 0.95)

        # 4) NaN inside cam_residual_thing_vote on a slow-moving textured face MUST NOT silently veto face as static wall!
        nan_cr = torch.full((H, W), float("nan"), dtype=torch.float32)
        out_nan_cr = fos.run_face_whole(
            face_cells,
            (H, W),
            motion_diff=noisy_motion,
            motion_tol=3.0,
            base_fg=torch.zeros((H, W), dtype=torch.bool),
            luma=luma,
            cam_residual_thing_vote=nan_cr,
            sc=8.0,
        )
        self.assertFalse(
            bool(out_nan_cr.wall_guard_suppressed[wall_box].any().item()),
            "NaN in cam_residual_thing_vote silently vetoed real face as static wall!",
        )
        self.assertGreater(float(out_nan_cr.updated_fg[wall_box].float().mean().item()), 0.95)

        # 5) Genuine 2-plane (2, H, W) tensor keeps joint face_prob * confidence (0.6 * 0.6 = 0.36, NOT 0.6!)
        two_plane = torch.zeros((2, 8, 8), dtype=torch.float32)
        two_plane[0, 2:6, 2:6] = 0.6
        two_plane[1, 2:6, 2:6] = 0.6
        out_2p = fos.run_face_whole(
            two_plane,
            (H, W),
            motion_diff=noisy_motion,
            motion_tol=3.0,
            base_fg=torch.zeros((H, W), dtype=torch.bool),
            luma=luma,
            sc=8.0,
        )
        self.assertAlmostEqual(float(out_2p.effective_weight[wall_box].mean().item()), 0.36, places=4)

    def test_wrong_mask_on_plain_and_static_wall_does_zero_harm(self):
        H, W = 64, 64
        # Plain flat wall (zero texture) with a FALSE high-confidence face mask placed on it!
        plain_wall_luma = torch.full((H, W), 400.0, dtype=torch.float32)
        false_face = torch.zeros((2, 8, 8), dtype=torch.float32)
        false_face[0, 2:6, 2:6] = 0.95
        false_face[1, 2:6, 2:6] = 0.95
        wall_box = torch.zeros((H, W), dtype=torch.bool)
        wall_box[16:48, 16:48] = True

        # Even if noisy matcher produced fake sub-threshold motion (2.2 px) on the plain wall while
        # camera photometric residual is 0.0:
        noisy_wall_motion = torch.zeros((H, W), dtype=torch.float32)
        noisy_wall_motion[wall_box] = 2.2
        base_fg = torch.zeros((H, W), dtype=torch.bool)
        cam_err = torch.zeros((H, W), dtype=torch.float32)

        # Negative control: an unguarded face mask lowering motion_tol by 1/(1+0.9) = 0.526 -> 1.58 < 2.2
        # WOULD falsely turn all 1024 plain-wall pixels into spurious foreground ghosts!
        naive_false_fg = noisy_wall_motion > (3.0 / (1.0 + 0.95 * 0.95))
        self.assertEqual(int(naive_false_fg[wall_box].sum().item()), 32 * 32)

        # Protected run_face_whole MUST suppress the wrong mask on the plain wall -> ZERO ghosting!
        out_plain = fos.run_face_whole(
            false_face,
            (H, W),
            motion_diff=noisy_wall_motion,
            motion_tol=3.0,
            base_fg=base_fg,
            luma=plain_wall_luma,
            cam_photometric_err=cam_err,
            sc=8.0,
        )
        self.assertTrue(bool(out_plain.wall_guard_suppressed[wall_box].all()))
        self.assertAlmostEqual(float(out_plain.effective_weight.max().item()), 0.0, places=6)
        self.assertEqual(int(out_plain.updated_fg.sum().item()), 0, "Wrong mask on plain wall caused spurious fg!")

        # Case 2: Textured static wall (moving strictly with camera: motion_diff = 0.0, base_fg = False).
        tex_wall = self._make_textured_face_luma(H, W, (0, 0, H, W))
        out_static = fos.run_face_whole(
            false_face,
            (H, W),
            motion_diff=torch.zeros((H, W), dtype=torch.float32),
            motion_tol=3.0,
            base_fg=base_fg,
            luma=tex_wall,
            cam_residual_thing_vote=torch.zeros((H, W), dtype=torch.float32),
            sc=8.0,
        )
        self.assertTrue(bool(out_static.wall_guard_suppressed[wall_box].all()))
        self.assertAlmostEqual(float(out_static.effective_weight.max().item()), 0.0, places=6)
        self.assertEqual(int(out_static.updated_fg.sum().item()), 0)

        # Case 3: Low-confidence false face mask (conf = 0.20) does zero harm even on textured moving region.
        low_conf = false_face.clone()
        low_conf[1, 2:6, 2:6] = 0.20
        out_low = fos.run_face_whole(
            low_conf,
            (H, W),
            motion_diff=noisy_wall_motion,
            motion_tol=3.0,
            base_fg=base_fg,
            luma=tex_wall,
            sc=8.0,
        )
        self.assertAlmostEqual(float(out_low.effective_weight.max().item()), 0.0, places=6)
        self.assertEqual(int(out_low.updated_fg.sum().item()), 0)


# ==============================================================================
# 4. Item 10 — thing_ids Tests
# ==============================================================================
class TestThingIdsCPU(unittest.TestCase):
    def test_hungarian_beats_greedy_and_exceeds_32_objects(self):
        # Negative control: greedy picks (0->0: 1.0), forcing (1->1: 100.0) -> total 101.0.
        # Optimal Hungarian picks (0->1: 2.0, 1->0: 1.5) -> total 3.5!
        cost = [[1.0, 2.0], [1.5, 100.0]]
        greedy_r0 = 0 if cost[0][0] < cost[0][1] else 1
        greedy_cost = cost[0][greedy_r0] + cost[1][1 - greedy_r0]
        self.assertAlmostEqual(greedy_cost, 101.0)

        hung = fos.solve_hungarian(cost, forbidden_cost=1e6)
        self.assertEqual(hung, [1, 0])
        self.assertAlmostEqual(cost[0][hung[0]] + cost[1][hung[1]], 3.5)

        # Verify NO 32-blob cap: 40x40 permutation assignment solved identically!
        n_big = 40
        big_cost = [[10.0] * n_big for _ in range(n_big)]
        perm = [(i * 7 + 3) % n_big for i in range(n_big)]
        for r, c in enumerate(perm):
            big_cost[r][c] = 0.1
        self.assertEqual(fos.solve_hungarian(big_cost, forbidden_cost=1e6), perm)

    def test_hungarian_rectangular_empty_infeasible_and_nonfinite_costs(self):
        # Empty cases
        self.assertEqual(fos.solve_hungarian([]), [])
        self.assertEqual(fos.solve_hungarian([[], []]), [-1, -1])

        # Rectangular M > N (3 rows, 2 cols)
        c_tall = [[5.0, 1.0], [1.0, 5.0], [2.0, 2.0]]
        self.assertEqual(fos.solve_hungarian(c_tall, forbidden_cost=100.0), [1, 0, -1])

        # Rectangular M < N (2 rows, 4 cols)
        c_wide = [[9.0, 2.0, 8.0, 1.0], [7.0, 0.5, 6.0, 4.0]]
        self.assertEqual(fos.solve_hungarian(c_wide, forbidden_cost=100.0), [3, 1])

        # All-infeasible
        c_infeas = [[1e9, 1e9], [1e9, 1e9]]
        self.assertEqual(fos.solve_hungarian(c_infeas, forbidden_cost=100.0), [-1, -1])

        # NaN and +Inf entries must NOT blow up potentials or break optimal matching!
        c_nonfin = [
            [float("inf"), 2.0, float("nan")],
            [1.0, float("nan"), float("inf")],
            [float("nan"), float("inf"), float("inf")],
        ]
        self.assertEqual(fos.solve_hungarian(c_nonfin, forbidden_cost=1e6), [1, 0, -1])

        # Large forbidden_cost (1e35) must still work cleanly without potential overflow
        c_huge_forb = [[float("inf"), 3.0], [1.0, float("inf")]]
        self.assertEqual(fos.solve_hungarian(c_huge_forb, forbidden_cost=1e35), [1, 0])

        # Near-DBL_MAX finite costs (1e307, dim=6 where dim*2*1e307 overflows float64 if not normalized first!)
        c_near_max = [[1e307 if r != c else 1e306 for c in range(6)] for r in range(6)]
        c_near_max[0][0], c_near_max[0][1] = 1e307, 1e306
        c_near_max[1][1], c_near_max[1][0] = 1e307, 1e306
        self.assertEqual(fos.solve_hungarian(c_near_max, forbidden_cost=1e308), [1, 0, 2, 3, 4, 5])

        # Ragged rows rejected cleanly
        with self.assertRaises(ValueError):
            fos.solve_hungarian([[1.0, 2.0], [3.0]])

    def test_12_frame_sequence_occlusion_split_join_retention_and_scene_cut(self):
        H, W = 96, 140
        fg_seq: List[torch.Tensor] = []
        mot_seq: List[torch.Tensor] = []
        cut_flags: List[bool] = []

        def _paint_rect(
            fg: torch.Tensor,
            mot: torch.Tensor,
            cy: float,
            cx: float,
            hy: int,
            hx: int,
            vx: float,
            vy: float,
        ) -> None:
            y0 = max(0, int(round(cy)) - hy)
            y1 = min(H, int(round(cy)) + hy)
            x0 = max(0, int(round(cx)) - hx)
            x1 = min(W, int(round(cx)) + hx)
            fg[y0:y1, x0:x1] = True
            mot[0, y0:y1, x0:x1] = vx
            mot[1, y0:y1, x0:x1] = vy

        # Build 12 continuous frames (0..11) with 3 moving objects:
        #  - Obj 1 (front): 18x18 at y=24, x=32 + 3*t, vx=+3 (visible all 12 frames)
        #  - Obj 2 (back):  10x10 at y=24, x=60 - 3*t, vx=-3
        #      * At t=4: x1=44 [35..53], x2=48 [43..53] -> completely hidden behind Obj 1!
        #      * At t=5: x1=47 [38..56], x2=45 [40..50] -> completely hidden behind Obj 1!
        #      * At t=6: x1=50 [41..59], x2=42 -> shift to x2=62 - 4*t so cleanly disjoint at t=3 and t=6!
        # Let's verify exact separation at every frame:
        #   Obj 1: hx=9 (width 18), cx1(t) = 34 + 3*t -> [25+3t, 43+3t)
        #   Obj 2: hx=5 (width 10), cx2(t) = 72 - 5*t -> [67-5t, 77-5t)
        #     t=0: [25,43) & [67,77)  gap=24
        #     t=1: [28,46) & [62,72)  gap=16
        #     t=2: [31,49) & [57,67)  gap=8
        #     t=3: [34,52) & [53,63)  wait: 72-15=57 -> [52,62) touches at 52! Use cx2(t)=74-5*t:
        #       t=3: [34,52) & [54,64)  gap=2 (disjoint!)
        #       t=4: [37,55) & [49,59) -> behind Obj 1 (we occlude Obj 2 completely on t=4, 5!)
        #       t=5: [40,58) & [44,54) -> strictly inside [40,58)!
        #       t=6: [43,61) & [39,49) -> use cx2(t)=73-6*t? Check:
        #         t=3: cx1=43 [34,52), cx2=55 [50,60) touches; try hx1=10 (width 20), hx2=4 (width 8):
        #         cx1(t) = 36 + 3*t -> [26+3t, 46+3t)
        #         cx2(t) = 74 - 5*t -> [70-5t, 78-5t)
        #           t=0: [26,46) & [70,78) gap=24
        #           t=1: [29,49) & [65,73) gap=16
        #           t=2: [32,52) & [60,68) gap=8
        #           t=3: [35,55) & [55,63) touches at 55 -> use cx2(t)=76-5*t:
        #           t=3: [35,55) & [57,65) gap=2 (disjoint!)
        #           t=4: [38,58) & [52,60) -> occluded behind Obj 1 (not drawn!)
        #           t=5: [41,61) & [47,55) -> strictly inside Obj 1 (not drawn!)
        #           t=6: [44,64) & [42,50) -> wait: 76-30=46 [42,50) overlaps [44,64). Use vx2=-6, cx2(t)=78-6*t:
        #           t=3: [35,55) & [56,64) gap=1 (disjoint!)
        #           t=4: [38,58) & [50,58) strictly inside [38,58)! (occluded!)
        #           t=5: [41,61) & [44,52) strictly inside [41,61)! (occluded!)
        #           t=6: [44,64) & [38,46) overlaps by 2 -> use cx1(t)=36+4*t, cx2(t)=80-6*t:
        #           t=3: [38,58) & [58,66) touches -> use cx2(t)=82-6*t:
        #           t=3: [38,58) & [60,68) gap=2 (DISJOINT!)
        #           t=4: [42,62) & [54,62) strictly INSIDE [42,62)! (OCCLUDED!)
        #           t=5: [46,66) & [48,56) strictly INSIDE [46,66)! (OCCLUDED!)
        #           t=6: [50,70) & [42,50) -> wait: 82-36=46 -> [42,50) gap=0! Use cx2(t)=81-6*t, hx2=3 (width 6):
        #           t=3: [38,58) & [60,66) gap=2 (DISJOINT!)
        #           t=4: [42,62) & [54,60) strictly INSIDE [42,62)! (OCCLUDED!)
        #           t=5: [46,66) & [48,54) strictly INSIDE [46,66)! (OCCLUDED!)
        #           t=6: [50,70) & [42,48) gap=2 (DISJOINT!)
        #           t=11: [70,90) & [12,18) both cleanly in-bounds [0, 140)!
        #  - Obj 3 (bottom row y=70, moves vx=+2):
        #      * t=0..2: single bar width 20 (hx=10, hy=5) at cx3(t) = 30 + 2*t
        #      * t=3: SPLITS into two bars: left [cx3-10, cx3-2) (w=8) and right [cx3+2, cx3+10) (w=8) -> gap=4!
        #      * t=4..6: both halves travel cleanly at vx=+2 (same 4-px gap)
        #      * t=7: JOINS back into single merged bar [cx3-10, cx3+10) (w=20)!
        #      * t=8..11: continues smoothly as one bar!
        for t in range(12):
            fg = torch.zeros((H, W), dtype=torch.bool)
            mot = torch.zeros((2, H, W), dtype=torch.float32)

            # Obj 1 (front mover)
            cx1 = 36.0 + 4.0 * t
            _paint_rect(fg, mot, 24.0, cx1, 9, 10, 4.0, 0.0)

            # Obj 2 (back mover, hidden behind Obj 1 on frames 4 and 5)
            cx2 = 81.0 - 6.0 * t
            if t not in (4, 5):
                _paint_rect(fg, mot, 24.0, cx2, 5, 3, -6.0, 0.0)

            # Obj 3 (splits at t=3, rejoins at t=7)
            cx3 = 30.0 + 2.0 * t
            if 3 <= t <= 6:
                _paint_rect(fg, mot, 70.0, cx3 - 6.0, 5, 4, 2.0, 0.0)
                _paint_rect(fg, mot, 70.0, cx3 + 6.0, 5, 4, 2.0, 0.0)
            else:
                _paint_rect(fg, mot, 70.0, cx3, 5, 10, 2.0, 0.0)

            fg_seq.append(fg)
            mot_seq.append(mot)
            cut_flags.append(False)

        # Frame 12: SCENE CUT (`is_cut=True`) with 2 new objects in the new shot!
        fg_cut = torch.zeros((H, W), dtype=torch.bool)
        mot_cut = torch.zeros((2, H, W), dtype=torch.float32)
        _paint_rect(fg_cut, mot_cut, 24.0, 80.0, 9, 10, 4.0, 0.0)
        _paint_rect(fg_cut, mot_cut, 70.0, 54.0, 5, 10, 2.0, 0.0)
        fg_seq.append(fg_cut)
        mot_seq.append(mot_cut)
        cut_flags.append(True)

        outputs, metrics = fos.run_thing_ids_sequence(fg_seq, mot_seq, cut_flags=cut_flags)

        # Verify frame 0 initializes 3 distinct IDs.
        self.assertEqual(len(outputs[0].active_ids), 3)
        id_obj1 = int(outputs[0].id_map[24, 36].item())
        id_obj2 = int(outputs[0].id_map[24, 81].item())
        id_obj3 = int(outputs[0].id_map[70, 30].item())
        self.assertEqual(len({id_obj1, id_obj2, id_obj3}), 3)
        self.assertNotIn(0, {id_obj1, id_obj2, id_obj3})

        # Verify Obj 2 occlusion on frames 4 & 5: "expected, not seen", render_weight == 0.0, NOT a join!
        for t_occ in (4, 5):
            self.assertIn(id_obj2, outputs[t_occ].expected_not_seen_ids)
            self.assertNotIn(id_obj2, outputs[t_occ].active_ids)
            self.assertNotIn(id_obj2, outputs[t_occ].join_ids)
            st_occ = outputs[t_occ].expected_not_seen_states[id_obj2]
            self.assertEqual(st_occ.status, "expected, not seen")
            self.assertEqual(st_occ.render_weight, 0.0, "Expected-not-seen track MUST give zero picture!")
            # Confirm ID is absent from pixel id_map while hidden.
            self.assertEqual(int((outputs[t_occ].id_map == id_obj2).sum().item()), 0)

        # Verify Obj 2 reappears at frame 6 keeping its EXACT original ID!
        self.assertIn(id_obj2, outputs[6].active_ids)
        self.assertEqual(int(outputs[6].id_map[24, int(81 - 6 * 6)].item()), id_obj2)
        self.assertEqual(int(outputs[11].id_map[24, int(81 - 6 * 11)].item()), id_obj2)

        # Verify Obj 1 keeps its exact ID across all 12 frames.
        for t in range(12):
            self.assertEqual(int(outputs[t].id_map[24, int(36 + 4 * t)].item()), id_obj1)

        # Verify SPLIT on frame 3 marked `unsure`!
        self.assertGreaterEqual(len(outputs[3].split_ids), 2)
        self.assertIn(id_obj3, outputs[3].split_ids)
        self.assertTrue(bool(outputs[3].unsure_mask[70, int(30 + 6 - 6)].item()))
        self.assertTrue(bool(outputs[3].unsure_mask[70, int(30 + 6 + 6)].item()))

        # Verify JOIN on frame 7 marked `unsure`!
        self.assertGreaterEqual(len(outputs[7].join_ids), 2)
        self.assertIn(id_obj3, outputs[7].join_ids)
        self.assertTrue(bool(outputs[7].unsure_mask[70, int(30 + 14)].item()))

        # Verify `id_retention_10f` accurately computed (3 non-cut 10-frame windows: 0->9, 1->10, 2->11).
        self.assertTrue(metrics["marked_only"])
        self.assertEqual(metrics["windows_evaluated"], 3)
        self.assertEqual(metrics["eligible_thing_instances"], 9)
        self.assertEqual(metrics["retained_thing_instances"], 9)
        self.assertAlmostEqual(metrics["id_retention_10f"], 1.0, places=6)
        self.assertGreaterEqual(metrics["split_events"], 1)
        self.assertGreaterEqual(metrics["join_events"], 1)
        self.assertGreaterEqual(metrics["expected_not_seen_frame_instances"], 2)

        # Verify SCENE CUT on frame 12: hard reset to zero carried state, ZERO ID leakage!
        pre_cut_ids = set()
        for t in range(12):
            pre_cut_ids.update(outputs[t].active_ids)
            pre_cut_ids.update(outputs[t].expected_not_seen_ids)
        cut_out = outputs[12]
        self.assertTrue(cut_out.is_cut_reset)
        self.assertEqual(cut_out.carried_from_prev_count, 0)
        self.assertEqual(cut_out.expected_not_seen_ids, [])
        self.assertEqual(len(cut_out.active_ids), 2)
        self.assertTrue(
            set(cut_out.active_ids).isdisjoint(pre_cut_ids),
            f"ID leaked across scene cut! pre={pre_cut_ids}, post={cut_out.active_ids}",
        )

    def test_partial_retention_metric_and_occlusion_hold_expiry(self):
        # Negative control on id_retention_10f + occlusion hold retirement:
        # 2 persistent objects; Object 2 vanishes after frame 2 and stays gone > max_occlusion_hold_frames=3.
        H, W = 48, 64
        fg_seq = []
        mot_seq = []
        for t in range(10):
            fg = torch.zeros((H, W), dtype=torch.bool)
            mot = torch.zeros((2, H, W), dtype=torch.float32)
            fg[10:20, 10 + t : 20 + t] = True
            mot[0, 10:20, 10 + t : 20 + t] = 1.0
            if t <= 2:
                fg[30:40, 20:30] = True
            fg_seq.append(fg)
            mot_seq.append(mot)

        outputs, metrics = fos.run_thing_ids_sequence(fg_seq, mot_seq, max_occlusion_hold_frames=3)
        # Vanished obj stays "expected, not seen" on frames 3, 4, 5 (3 frames), then retires on frame 6!
        self.assertEqual(len(outputs[3].expected_not_seen_ids), 1)
        self.assertEqual(len(outputs[5].expected_not_seen_ids), 1)
        self.assertEqual(len(outputs[6].expected_not_seen_ids), 0)
        # Exactly 1 of 2 original tracks survives the 10-frame window (0 -> 9) -> id_retention_10f == 0.5!
        self.assertEqual(metrics["windows_evaluated"], 1)
        self.assertAlmostEqual(metrics["id_retention_10f"], 0.5, places=6)

    def test_cross_cut_window_exclusion_oob_retirement_and_gt32_objects_end_to_end(self):
        # 1) Cut inside a 10-frame span (12 frames, cut at frame 5 -> 0..4 and 5..11):
        #    ZERO non-cut 10-frame windows exist!
        H, W = 48, 64
        fg_cut_seq = []
        cuts = []
        for t in range(12):
            fg = torch.zeros((H, W), dtype=torch.bool)
            fg[10:18, 10:18] = True
            fg_cut_seq.append(fg)
            cuts.append(t == 5)
        _, m_cut = fos.run_thing_ids_sequence(fg_cut_seq, cut_flags=cuts)
        self.assertEqual(m_cut["windows_evaluated"], 0)
        self.assertEqual(m_cut["eligible_thing_instances"], 0)
        self.assertAlmostEqual(m_cut["id_retention_10f"], 0.0, places=6)

        # 2) OOB hold retirement: object moving right exits frame immediately -> retired (NOT kept as expected_not_seen)
        fg_oob = []
        mot_oob = []
        fg0 = torch.zeros((H, W), dtype=torch.bool)
        m0 = torch.zeros((2, H, W), dtype=torch.float32)
        fg0[20:26, 58:64] = True  # Centroid at x=61, moving +8/frame -> predicted x=69 >= W=64!
        m0[0, 20:26, 58:64] = 8.0
        fg_oob.append(fg0)
        mot_oob.append(m0)
        fg_oob.append(torch.zeros((H, W), dtype=torch.bool))
        mot_oob.append(torch.zeros((2, H, W), dtype=torch.float32))
        out_oob, _ = fos.run_thing_ids_sequence(fg_oob, mot_oob, max_occlusion_hold_frames=4)
        self.assertEqual(out_oob[1].expected_not_seen_ids, [], "OOB track must retire immediately!")

        # 3) > 32 simultaneous objects (36 objects) end-to-end through ThingIdTracker over 3 frames (NO 32-blob cap!)
        H_big, W_big = 96, 144
        fg_36 = []
        mot_36 = []
        for t in range(3):
            fg = torch.zeros((H_big, W_big), dtype=torch.bool)
            mot = torch.zeros((2, H_big, W_big), dtype=torch.float32)
            for ry in range(6):
                for rx in range(6):
                    y0 = 4 + ry * 15
                    x0 = 4 + rx * 22 + 2 * t
                    fg[y0 : y0 + 6, x0 : x0 + 6] = True
                    mot[0, y0 : y0 + 6, x0 : x0 + 6] = 2.0
            fg_36.append(fg)
            mot_36.append(mot)
        out_36, _ = fos.run_thing_ids_sequence(fg_36, mot_36)
        self.assertEqual(len(out_36[0].active_ids), 36)
        self.assertEqual(out_36[0].active_ids, out_36[1].active_ids)
        self.assertEqual(out_36[0].active_ids, out_36[2].active_ids)
        self.assertEqual(out_36[2].carried_from_prev_count, 36)

        # 4) Non-contiguous frame_idx gaps must NOT falsely count as a 10-frame window in compute_metrics!
        trk_gap = fos.ThingIdTracker()
        fg_one = torch.zeros((H, W), dtype=torch.bool)
        fg_one[10:20, 10:20] = True
        for f_idx in (0, 2, 4, 6, 8, 10, 12, 14, 16, 18):  # 10 calls, all even -> NO (t, t+9) pair exists!
            trk_gap.step(f_idx, fg_one)
        m_gap = trk_gap.compute_metrics(horizon_frames=10)
        self.assertEqual(m_gap["windows_evaluated"], 0)

        # 5) NaN/Inf inside motion_fwd across 2 frames of ThingIdTracker.step() MUST NOT crash!
        trk_nan = fos.ThingIdTracker()
        fg_f0 = torch.zeros((H, W), dtype=torch.bool)
        fg_f0[10:20, 10:20] = True
        fg_f0[30:40, 30:40] = True
        mot_f0 = torch.zeros((2, H, W), dtype=torch.float32)
        mot_f0[0, 10:20, 10:20] = float("nan")   # Entirely NaN motion on object 1!
        mot_f0[1, 10:20, 10:20] = float("inf")
        mot_f0[0, 30:40, 30:40] = 2.0
        mot_f0[0, 32:34, 32:34] = float("nan")   # Partial NaN inside object 2!
        fg_f1 = torch.zeros((H, W), dtype=torch.bool)
        fg_f1[10:20, 10:20] = True
        fg_f1[30:40, 32:42] = True
        mot_f1 = torch.zeros((2, H, W), dtype=torch.float32)
        mot_f1[0, 30:40, 32:42] = 2.0
        o0 = trk_nan.step(0, fg_f0, mot_f0)
        o1 = trk_nan.step(1, fg_f1, mot_f1)
        self.assertEqual(len(o0.active_ids), 2)
        self.assertEqual(o1.active_ids, o0.active_ids)
        self.assertEqual(o1.carried_from_prev_count, 2)


# ==============================================================================
# 5. Shutter & Motion-Blur Length Estimator Tests (Candidate for Item 7 rim_ramp)
# ==============================================================================
class TestShutterBlurEstimatorCPU(unittest.TestCase):
    def _make_box_blurred_edge(
        self,
        blur_len: int,
        H: int = 80,
        W: int = 120,
        *,
        low_val: float = 160.0,
        high_val: float = 840.0,
        diagonal: bool = False,
    ) -> Tuple[torch.Tensor, Tuple[float, float]]:
        """Synthesize a clean step edge convolved with an exact 1D boxcar of length `blur_len` along motion."""
        yy, xx = torch.meshgrid(
            torch.arange(H, dtype=torch.float32) + 0.5,
            torch.arange(W, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        if not diagonal:
            # Vertical step edge at x = W/2 moving horizontally with speed 12 px/frame.
            vx, vy = 12.0, 0.0
            if blur_len <= 0:
                img = torch.where(xx >= W * 0.5, high_val, low_val)
            else:
                step = torch.where(xx >= W * 0.5, high_val, low_val)
                k = torch.ones((1, 1, 1, blur_len), dtype=torch.float32) / float(blur_len)
                pad_l = blur_len // 2
                pad_r = blur_len - 1 - pad_l
                img = Fn.conv2d(Fn.pad(step[None, None], (pad_l, pad_r, 0, 0), mode="replicate"), k)[0, 0]
            return img, (vx, vy)
        else:
            # Analytic continuous step edge oriented 45 deg, convolved with exact continuous 1D boxcar
            # of length `blur_len` along diagonal motion u = (1/sqrt(2), 1/sqrt(2)), speed = 12 px/frame.
            s_axis = (xx - W * 0.5) * math.sqrt(0.5) + (yy - H * 0.5) * math.sqrt(0.5)
            speed = 12.0
            vx = speed * math.sqrt(0.5)
            vy = speed * math.sqrt(0.5)
            if blur_len <= 0:
                ramp = (s_axis >= 0.0).float()
            else:
                ramp = ((s_axis + 0.5 * float(blur_len)) / float(blur_len)).clamp(0.0, 1.0)
            img = low_val + (high_val - low_val) * ramp
            return img, (vx, vy)

    def test_monotonic_blur_and_shutter_recovery_2_6_10_px(self):
        speed = 12.0
        est_lens = []
        est_taus = []
        for L_true in (2, 6, 10):
            img, vel = self._make_box_blurred_edge(L_true)
            res = fos.estimate_shutter_and_blur_length(img, vel)
            self.assertTrue(res.valid, f"Estimator abstained for L={L_true}: {res.abstain_reason}")
            self.assertGreater(res.sample_count, 20)
            self.assertAlmostEqual(res.blur_length_px, float(L_true), delta=0.55)
            self.assertAlmostEqual(res.shutter_tau, float(L_true) / speed, delta=0.05)
            est_lens.append(res.blur_length_px)
            est_taus.append(res.shutter_tau)

        # Strictly monotonic recovery across 2, 6, 10 px!
        self.assertLess(est_lens[0], est_lens[1])
        self.assertLess(est_lens[1], est_lens[2])
        self.assertLess(est_taus[0], est_taus[1])
        self.assertLess(est_taus[1], est_taus[2])

    def test_diagonal_motion_and_normalized_range_and_controls(self):
        # Diagonal boxcar motion blur (tests orientation-invariant sampling along motion vector u!)
        diag_lens = []
        for L_true in (2, 6, 10):
            img_d, vel_d = self._make_box_blurred_edge(L_true, low_val=0.1, high_val=0.9, diagonal=True)
            res_d = fos.estimate_shutter_and_blur_length(img_d, vel_d)
            self.assertTrue(res_d.valid, f"Diagonal normalized range failed for L={L_true}: {res_d.abstain_reason}")
            self.assertAlmostEqual(res_d.blur_length_px, float(L_true), delta=0.75)
            diag_lens.append(res_d.blur_length_px)
        self.assertLess(diag_lens[0], diag_lens[1])
        self.assertLess(diag_lens[1], diag_lens[2])

        # Sharp unblurred step negative control (L = 0 -> near-zero blur & shutter).
        sharp_img, vel = self._make_box_blurred_edge(0)
        res_sharp = fos.estimate_shutter_and_blur_length(sharp_img, vel)
        self.assertTrue(res_sharp.valid)
        self.assertLess(res_sharp.blur_length_px, 0.5)
        self.assertLess(res_sharp.shutter_tau, 0.05)

        # Static frame abstains visibly (Rule 4: zero silent fabrication).
        res_static = fos.estimate_shutter_and_blur_length(sharp_img, (0.0, 0.0))
        self.assertFalse(res_static.valid)
        self.assertEqual(res_static.abstain_reason, "no_moving_edges")
        self.assertEqual(res_static.shutter_tau, 0.0)

    def test_shutter_under_film_grain_noise_negative_vel_vertical_and_nan(self):
        # 1) Realistic film grain (sigma = 10 on 10-bit step 160..840):
        #    Pre-fix threshold inversion clamped thr below 2*sigma_diff into the noise floor,
        #    breaking recovery on blurred edges under grain!
        gen = torch.Generator(device="cpu").manual_seed(42)
        grain_lens = []
        for L_true in (2, 6, 10):
            img, vel = self._make_box_blurred_edge(L_true, H=96, W=140)
            noise = torch.randn(img.shape, generator=gen) * 10.0
            res_g = fos.estimate_shutter_and_blur_length(img + noise, vel)
            self.assertTrue(res_g.valid, f"Grain edge abstained for L={L_true}: {res_g.abstain_reason}")
            self.assertAlmostEqual(res_g.blur_length_px, float(L_true), delta=1.2)
            grain_lens.append(res_g.blur_length_px)
        self.assertLess(grain_lens[0], grain_lens[1])
        self.assertLess(grain_lens[1], grain_lens[2])

        # 2) Negative velocity (-12, 0) & vertical sharp edge (0, -12) & diagonal L=0 sharp controls
        img_neg, _ = self._make_box_blurred_edge(6)
        res_neg = fos.estimate_shutter_and_blur_length(img_neg, (-12.0, 0.0))
        self.assertTrue(res_neg.valid)
        self.assertAlmostEqual(res_neg.blur_length_px, 6.0, delta=0.55)

        img_vert = img_neg.T.contiguous()
        res_vert = fos.estimate_shutter_and_blur_length(img_vert, (0.0, -12.0))
        self.assertTrue(res_vert.valid)
        self.assertAlmostEqual(res_vert.blur_length_px, 6.0, delta=0.55)

        sharp_diag, vel_diag = self._make_box_blurred_edge(0, diagonal=True)
        res_sd = fos.estimate_shutter_and_blur_length(sharp_diag, vel_diag)
        self.assertTrue(res_sd.valid)
        self.assertLess(res_sd.blur_length_px, 1.0)

        # 3) NaN resilience in image & motion field (zero NaN/Inf output!)
        img_nan = img_neg.clone()
        img_nan[5:10, 5:10] = float("nan")
        v_nan = torch.zeros((2, img_neg.shape[0], img_neg.shape[1]), dtype=torch.float32)
        v_nan[0] = 12.0
        v_nan[0, 12:15, 58:62] = float("nan")
        res_nan = fos.estimate_shutter_and_blur_length(img_nan, v_nan)
        self.assertTrue(res_nan.valid)
        self.assertTrue(math.isfinite(res_nan.blur_length_px))
        self.assertTrue(math.isfinite(res_nan.shutter_tau))
        self.assertTrue(bool(torch.isfinite(res_nan.blur_length_map).all().item()))
        self.assertTrue(bool(torch.isfinite(res_nan.measured_edge_blur_map).all().item()))

        # 4) Buried-in-noise weak edge fails closed cleanly (never inverts threshold into noise floor!)
        weak_img, vel_w = self._make_box_blurred_edge(6, low_val=400.0, high_val=430.0)  # slope ~5 << 2*sigma=50
        res_buried = fos.estimate_shutter_and_blur_length(weak_img, vel_w, sc=25.0)
        self.assertFalse(res_buried.valid)
        self.assertEqual(res_buried.sample_count, 0)

        # 5) Scalar NaN parameters (dt_frames=nan, max_blur_px=nan, min_speed_px=nan) stay finite and valid!
        res_sc_nan = fos.estimate_shutter_and_blur_length(
            img_neg, (12.0, 0.0), dt_frames=float("nan"), max_blur_px=float("nan"), min_speed_px=float("nan")
        )
        self.assertTrue(res_sc_nan.valid)
        self.assertTrue(math.isfinite(res_sc_nan.blur_length_px))
        self.assertTrue(math.isfinite(res_sc_nan.shutter_tau))
        self.assertTrue(bool(torch.isfinite(res_sc_nan.blur_length_map).all().item()))

    def test_blob_second_moment_deconvolution_exact(self):
        # Uniform disc r=3.0 convolved with 1D boxcar L=8.0 rotated by theta=0.4 rad (with zero pitch).
        r_true, l_true, theta_true = 3.0, 8.0, 0.4
        lam2 = (r_true ** 2) / 4.0
        lam1 = lam2 + (l_true ** 2) / 12.0
        c, s = math.cos(theta_true), math.sin(theta_true)
        mxx = lam1 * c * c + lam2 * s * s
        myy = lam1 * s * s + lam2 * c * c
        mxy = (lam1 - lam2) * c * s
        r_est, l_est, ang_est = fos.deconvolve_blob_blur_moments(mxx, myy, mxy, sample_pitch_px=0.0)
        self.assertAlmostEqual(r_est, r_true, places=6)
        self.assertAlmostEqual(l_est, l_true, places=6)
        self.assertAlmostEqual(ang_est, theta_true, places=6)


if __name__ == "__main__":
    unittest.main(verbosity=2)
