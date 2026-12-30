"""Cross-model independent adversarial Red-Team CPU test suite for stations.fast_obj_switches.

Strictly written blind against the public API contract and upstream specs:
  - 2026-12-29_claude-answer-literature.md ("Added 17:00": Items 8-10 + shutter/blur candidate)
  - CLAUDE-CHANGES.md (#22, #23)

Pure CPU only (CUDA_VISIBLE_DEVICES="-1" set before importing torch).
Deterministic seeds, compact synthetic grids, same-input negative controls on every protection.
"""

from __future__ import annotations

import itertools
import math
import os
import sys
import tempfile
import unittest
from pathlib import Path
from typing import List, Sequence, Tuple

os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if REPO_ROOT not in sys.path:
    sys.path.insert(0, REPO_ROOT)

import torch  # noqa: E402
import torch.nn.functional as F  # noqa: E402

from stations.fast_obj_switches import (  # noqa: E402
    FACE_MASK_BOX_BYTES,
    FACE_MASK_CELL_PX,
    FACE_MASK_FIXED_BYTES,
    FACE_MASK_HEADER_BYTES,
    FACE_MASK_MAX_FACES,
    FACE_MASK_SOFT_PX,
    K_BOXCAR_VAR_FACTOR,
    K_DEFAULT_OCCLUSION_HOLD_FRAMES,
    K_MAX_CAM_RESIDUAL_VOTE_WEIGHT,
    SHUTTER_BLUR_CANDIDATE_META,
    SWITCH_METADATA,
    CamResidualOutput,
    FaceMaskRecord,
    ThingIdTracker,
    combine_cam_residual_station3_vote,
    deconvolve_blob_blur_moments,
    estimate_shutter_and_blur_length,
    load_kfacemask,
    pack_kfacemask_bytes,
    run_cam_residual,
    run_face_whole,
    run_thing_ids_sequence,
    solve_hungarian,
)


CPU = torch.device("cpu")


def _make_smooth_texture(h: int, w: int, *, scale: float = 100.0) -> torch.Tensor:
    """Create a richly textured, well-sampled synthetic 2D background (H, W)."""
    ys = torch.linspace(0.0, 1.0, h, dtype=torch.float32, device=CPU).view(h, 1)
    xs = torch.linspace(0.0, 1.0, w, dtype=torch.float32, device=CPU).view(1, w)
    # Multi-frequency smooth sinusoids avoid aliasing and bilinear curvature blow-up.
    tex = (
        0.35 * torch.sin(2.0 * math.pi * (2.0 * xs + 1.0 * ys))
        + 0.25 * torch.cos(2.0 * math.pi * (1.0 * xs - 3.0 * ys))
        + 0.20 * torch.sin(2.0 * math.pi * (4.0 * xs + 2.0 * ys))
        + 0.20 * torch.cos(2.0 * math.pi * (3.0 * xs + 3.0 * ys))
    )
    return scale * (0.5 + 0.45 * tex)


def _eval_smooth_texture(x: torch.Tensor, y: torch.Tensor, h: int, w: int, *, scale: float = 100.0) -> torch.Tensor:
    """Analytically evaluate the smooth background at arbitrary sub-pixel coordinates."""
    xn = x / max(w - 1, 1)
    yn = y / max(h - 1, 1)
    tex = (
        0.35 * torch.sin(2.0 * math.pi * (2.0 * xn + 1.0 * yn))
        + 0.25 * torch.cos(2.0 * math.pi * (1.0 * xn - 3.0 * yn))
        + 0.20 * torch.sin(2.0 * math.pi * (4.0 * xn + 2.0 * yn))
        + 0.20 * torch.cos(2.0 * math.pi * (3.0 * xn + 3.0 * yn))
    )
    return scale * (0.5 + 0.45 * tex)


def _make_grid_xy(h: int, w: int) -> Tuple[torch.Tensor, torch.Tensor]:
    yy, xx = torch.meshgrid(
        torch.arange(h, dtype=torch.float32, device=CPU),
        torch.arange(w, dtype=torch.float32, device=CPU),
        indexing="ij",
    )
    return xx, yy


def _gaussian_blob(xx: torch.Tensor, yy: torch.Tensor, cx: float, cy: float, sigma: float = 2.5) -> torch.Tensor:
    return torch.exp(-((xx - cx) ** 2 + (yy - cy) ** 2) / (2.0 * sigma * sigma))


def _boxcar_blurred_edge(
    h: int,
    w: int,
    *,
    motion_angle_rad: float,
    edge_normal_angle_rad: float,
    blur_length_px: float,
    low_val: float = 20.0,
    high_val: float = 220.0,
    center_xy: Tuple[float, float] | None = None,
) -> torch.Tensor:
    """Exact analytical 2D step edge blurred by a 1D boxcar PSF along motion direction."""
    xx, yy = _make_grid_xy(h, w)
    cx, cy = center_xy if center_xy is not None else ((w - 1) * 0.5, (h - 1) * 0.5)
    ux, uy = math.cos(motion_angle_rad), math.sin(motion_angle_rad)
    nx, ny = math.cos(edge_normal_angle_rad), math.sin(edge_normal_angle_rad)
    ndotu = nx * ux + ny * uy
    if abs(ndotu) < 1e-6:
        # Edge strictly parallel to motion: no blur occurs along motion direction.
        d_perp = (xx - cx) * nx + (yy - cy) * ny
        step = (d_perp >= 0.0).to(torch.float32)
        return low_val + (high_val - low_val) * step
    # Signed distance to edge measured along the motion direction u.
    d_u = ((xx - cx) * nx + (yy - cy) * ny) / ndotu
    if blur_length_px <= 1e-9:
        ramp = (d_u >= 0.0).to(torch.float32)
    else:
        ramp = torch.clamp(d_u / blur_length_px + 0.5, 0.0, 1.0)
    return low_val + (high_val - low_val) * ramp


def _naive_boxcar_width_from_1d_profile(profile: torch.Tensor) -> float:
    """Naive 1D forward-difference second-moment boxcar width sqrt(12 * Var)."""
    diff = profile[1:] - profile[:-1]
    w = diff.abs()
    total = float(w.sum().item())
    if total <= 1e-9:
        return 0.0
    pos = torch.arange(w.numel(), dtype=torch.float32, device=w.device)
    mean = float((pos * w).sum().item()) / total
    var = float((((pos - mean) ** 2) * w).sum().item()) / total
    return math.sqrt(max(0.0, 12.0 * var))


def _make_const_flow(h: int, w: int, dx: float, dy: float) -> torch.Tensor:
    flow = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)
    flow[0].fill_(dx)
    flow[1].fill_(dy)
    return flow


def _bruteforce_hungarian_min_cost(cost: Sequence[Sequence[float]], forbidden_cost: float = 1e9) -> Tuple[int, float]:
    """Exact brute-force max-cardinality minimum-cost bipartite matching allowing unmatched rows."""
    m = len(cost)
    n = len(cost[0]) if m > 0 else 0
    best = float("inf")
    cols = list(range(n))
    # Try every matching of size k = min(m, n) down to 0, preferring max cardinality among feasible.
    max_k = -1
    for k in range(min(m, n), -1, -1):
        found_feasible_k = False
        for row_idx in itertools.combinations(range(m), k):
            for col_perm in itertools.permutations(cols, k):
                total = 0.0
                ok = True
                for r, c in zip(row_idx, col_perm):
                    val = float(cost[r][c])
                    if not math.isfinite(val) or val >= forbidden_cost:
                        ok = False
                        break
                    total += val
                if ok:
                    found_feasible_k = True
                    if k > max_k or (k == max_k and total < best):
                        max_k = k
                        best = total
        if found_feasible_k:
            return max_k, best
    return 0, 0.0


def _assignment_cost(
    cost: Sequence[Sequence[float]],
    assignment: Sequence[int],
    forbidden_cost: float = 1e9,
) -> Tuple[int, float]:
    matched = 0
    total = 0.0
    used_cols = set()
    for r, c in enumerate(assignment):
        if c == -1:
            continue
        assert c not in used_cols, f"Duplicate column assignment {c}"
        used_cols.add(c)
        val = float(cost[r][c])
        assert math.isfinite(val) and val < forbidden_cost, f"Assigned forbidden/non-finite entry ({r},{c})={val}"
        matched += 1
        total += val
    return matched, total


class TestMetadataAndConstants(unittest.TestCase):
    """Verify honest hardware-form metadata and spec-derived constants."""

    def test_switch_metadata_entries_and_marked_only_contract(self) -> None:
        self.assertEqual(set(SWITCH_METADATA.keys()), {"cam_residual", "face_whole", "thing_ids"})
        for key, meta in SWITCH_METADATA.items():
            self.assertEqual(meta.name, key)
            self.assertEqual(meta.station, 3)
            self.assertTrue(meta.card_form.strip())
            self.assertTrue(math.isfinite(meta.card_ms_est) and meta.card_ms_est > 0.0)
            self.assertTrue(meta.card_ms_basis.strip())
        # Entry #22: thing_ids MUST be marked & measured only.
        self.assertTrue(SWITCH_METADATA["thing_ids"].marked_only)
        # Shutter/blur candidate metadata.
        self.assertEqual(SHUTTER_BLUR_CANDIDATE_META.station, 6)
        self.assertTrue(SHUTTER_BLUR_CANDIDATE_META.card_form.strip())
        self.assertTrue(
            math.isfinite(SHUTTER_BLUR_CANDIDATE_META.card_ms_est)
            and SHUTTER_BLUR_CANDIDATE_META.card_ms_est > 0.0
        )
        self.assertTrue(SHUTTER_BLUR_CANDIDATE_META.card_ms_basis.strip())

    def test_fundamental_constants_match_spec_physics(self) -> None:
        self.assertGreater(K_MAX_CAM_RESIDUAL_VOTE_WEIGHT, 0.0)
        self.assertLess(K_MAX_CAM_RESIDUAL_VOTE_WEIGHT, 0.5)
        self.assertAlmostEqual(K_BOXCAR_VAR_FACTOR, 12.0, places=12)
        self.assertEqual(FACE_MASK_CELL_PX, 16)
        self.assertEqual(FACE_MASK_SOFT_PX, 4)
        self.assertEqual(FACE_MASK_MAX_FACES, 32)
        self.assertEqual(FACE_MASK_FIXED_BYTES, FACE_MASK_HEADER_BYTES + FACE_MASK_MAX_FACES * FACE_MASK_BOX_BYTES)


class TestCamResidualAdversarial(unittest.TestCase):
    """Item 8 (`cam_residual`): 3-frame camera-compensated same-polarity residual vote."""

    def _panning_scene(
        self, h: int = 48, w: int = 64, pan_dx: float = 2.0, pan_dy: float = -1.0, scale: float = 100.0
    ) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
        """Background moves by (+pan_dx, +pan_dy) per frame in image space."""
        xx, yy = _make_grid_xy(h, w)
        # I_prev(x,y) = B(x + pan_dx, y + pan_dy); I_cur = B(x,y); I_next = B(x - pan_dx, y - pan_dy).
        # Therefore pixel (x,y) in I_cur maps to (x - pan_dx, y - pan_dy) in I_prev and (x + pan_dx, y + pan_dy) in I_next.
        I_prev = _eval_smooth_texture(xx + pan_dx, yy + pan_dy, h, w, scale=scale)
        I_cur = _eval_smooth_texture(xx, yy, h, w, scale=scale)
        I_next = _eval_smooth_texture(xx - pan_dx, yy - pan_dy, h, w, scale=scale)
        cam_to_prev = _make_const_flow(h, w, -pan_dx, -pan_dy)
        cam_to_next = _make_const_flow(h, w, +pan_dx, +pan_dy)
        return I_prev, I_cur, I_next, cam_to_prev, cam_to_next

    def test_panning_scene_static_vs_bright_and_dark_independent_movers(self) -> None:
        h, w = 56, 72
        pan_dx, pan_dy = 2.0, -1.0
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, pan_dx, pan_dy)
        xx, yy = _make_grid_xy(h, w)

        # Bright mover (+80) and dark mover (-80) moving independently relative to camera.
        amp = 80.0
        bcx, bcy = 22.0, 26.0
        dcx, dcy = 48.0, 28.0
        mvx, mvy = 7.0, 0.0  # well separated from cur across prev/next

        I_cur_m = I_cur + amp * _gaussian_blob(xx, yy, bcx, bcy, 2.2) - amp * _gaussian_blob(xx, yy, dcx, dcy, 2.2)
        I_prev_m = (
            I_prev
            + amp * _gaussian_blob(xx + pan_dx, yy + pan_dy, bcx - mvx, bcy - mvy, 2.2)
            - amp * _gaussian_blob(xx + pan_dx, yy + pan_dy, dcx - mvx, dcy - mvy, 2.2)
        )
        I_next_m = (
            I_next
            + amp * _gaussian_blob(xx - pan_dx, yy - pan_dy, bcx + mvx, bcy + mvy, 2.2)
            - amp * _gaussian_blob(xx - pan_dx, yy - pan_dy, dcx + mvx, dcy + mvy, 2.2)
        )

        # Piece labels: 1 = bright mover patch, 2 = dark mover patch, 3 = static patch
        labels = torch.zeros((h, w), dtype=torch.long, device=CPU)
        labels[24:29, 20:25] = 1
        labels[26:31, 46:51] = 2
        labels[10:18, 30:40] = 3

        out = run_cam_residual(I_prev_m, I_cur_m, I_next_m, cam_to_prev, cam_to_next, sc=2.0, piece_labels=labels)
        self.assertIsInstance(out, CamResidualOutput)
        self.assertEqual(out.card_form, SWITCH_METADATA["cam_residual"].card_form)
        self.assertEqual(out.card_ms_est, SWITCH_METADATA["cam_residual"].card_ms_est)

        # Both bright AND dark movers must trigger strong thing_vote (proves sign-symmetric same-polarity check).
        bright_vote = float(out.thing_vote[26, 22].item())
        dark_vote = float(out.thing_vote[28, 48].item())
        static_thing = float(out.thing_vote[12:16, 32:38].mean().item())
        static_scene = float(out.scene_vote[12:16, 32:38].mean().item())

        self.assertGreater(bright_vote, 0.7, f"Bright independent mover missed: {bright_vote}")
        self.assertGreater(dark_vote, 0.7, f"Dark independent mover missed: {dark_vote}")
        self.assertLess(static_thing, 0.05, f"Static panning background falsely voted mover: {static_thing}")
        self.assertGreater(static_scene, 0.7, f"Static panning background failed to vote scene: {static_scene}")

        # Negative control on polarity metadata: bright residual > 0, dark residual < 0.
        self.assertGreater(float(out.signed_luma_residual[26, 22].item()), 20.0)
        self.assertLess(float(out.signed_luma_residual[28, 48].item()), -20.0)

        # Per-piece vote summaries must separate movers from static scene.
        self.assertIn(1, out.piece_votes)
        self.assertIn(2, out.piece_votes)
        self.assertIn(3, out.piece_votes)
        self.assertGreater(out.piece_votes[1]["thing_vote"], out.piece_votes[3]["thing_vote"] + 0.5)
        self.assertGreater(out.piece_votes[2]["thing_vote"], out.piece_votes[3]["thing_vote"] + 0.5)
        self.assertGreater(out.piece_votes[3]["scene_vote"], out.piece_votes[1]["scene_vote"] + 0.5)

    def test_opposite_polarity_and_one_sided_mismatch_rejected(self) -> None:
        h, w = 56, 80
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, 2.0, 0.0)
        xx, yy = _make_grid_xy(h, w)
        amp = 90.0

        # (a) True 3-frame same-polarity mover at (20, 28): cur = B + A, prev_w = B, next_w = B.
        b_true = amp * _gaussian_blob(xx, yy, 20.0, 28.0, 2.2)
        # (b) Opposite-polarity flash/ramp at (40, 28): cur = B, prev_w = B - A, next_w = B + A.
        b_opp = amp * _gaussian_blob(xx, yy, 40.0, 28.0, 2.2)
        b_opp_p = amp * _gaussian_blob(xx + 2.0, yy, 40.0, 28.0, 2.2)
        b_opp_n = amp * _gaussian_blob(xx - 2.0, yy, 40.0, 28.0, 2.2)
        # (c) One-sided mismatch at (60, 28): cur = B, prev_w = B - A, next_w = B.
        b_one_p = amp * _gaussian_blob(xx + 2.0, yy, 60.0, 28.0, 2.2)

        I_cur_t = I_cur + b_true
        I_prev_t = I_prev - b_opp_p - b_one_p
        I_next_t = I_next + b_opp_n

        out = run_cam_residual(I_prev_t, I_cur_t, I_next_t, cam_to_prev, cam_to_next, sc=2.0)

        # Negative control: prove raw differences genuinely exist at (b) and (c)!
        raw_diff_opp = abs(float((I_cur_t[28, 40] - I_prev_t[28, 38]).item()))
        raw_diff_one = abs(float((I_cur_t[28, 60] - I_prev_t[28, 58]).item()))
        self.assertGreater(raw_diff_opp, 60.0)
        self.assertGreater(raw_diff_one, 60.0)

        # True same-polarity mover votes strongly; opposite-polarity and one-sided mismatch MUST be rejected.
        self.assertGreater(float(out.thing_vote[28, 20].item()), 0.7)
        self.assertLess(float(out.thing_vote[28, 40].item()), 0.05, "Opposite-polarity residual falsely voted mover")
        self.assertLess(float(out.thing_vote[28, 60].item()), 0.05, "One-sided mismatch falsely voted mover")

    def test_hidden_mask_never_votes_scene_with_negative_control(self) -> None:
        h, w = 48, 64
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, 2.0, 1.0)
        hidden = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        hidden[16:30, 16:30] = True
        labels = torch.zeros((h, w), dtype=torch.long, device=CPU)
        labels[16:30, 16:30] = 1  # wholly hidden static piece
        labels[16:30, 36:50] = 2  # visible static piece (negative control)

        out = run_cam_residual(
            I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=2.0, hidden_mask=hidden, piece_labels=labels
        )
        # Hidden pixels must NEVER vote scene even with zero residual.
        self.assertEqual(float(out.scene_vote[hidden].abs().max().item()), 0.0)
        self.assertTrue(torch.equal(out.hidden_mask, hidden))
        self.assertEqual(out.piece_votes[1]["scene_vote"], 0.0)

        # Same-input negative control: visible static region DOES vote scene.
        vis = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        vis[16:30, 36:50] = True
        self.assertGreater(float(out.scene_vote[vis].mean().item()), 0.7)
        self.assertGreater(out.piece_votes[2]["scene_vote"], 0.7)

    def test_near_fence_parallax_depth_guard_all_directions(self) -> None:
        h, w = 64, 64
        cases = [
            ("horizontal", 2.0, 0.0, 1.5, 0.0),
            ("vertical", 0.0, 2.0, 0.0, 1.5),
            ("diagonal", 2.0, 1.0, 1.2, 0.6),
        ]
        for name, pan_dx, pan_dy, par_dx, par_dy in cases:
            with self.subTest(direction=name):
                xx, yy = _make_grid_xy(h, w)
                # Flat dark background isolates parallax fence cleanly without occlusion clutter.
                bg = torch.full((h, w), 30.0, dtype=torch.float32, device=CPU)
                # Near static fence shifts by background pan + parallax step (par_dx, par_dy) per frame.
                fcx, fcy = 32.0, 32.0
                # Fence oriented roughly perpendicular to pan direction.
                fence_cur = 180.0 * _gaussian_blob(xx, yy, fcx, fcy, 2.0)
                fence_prev = 180.0 * _gaussian_blob(xx + pan_dx + par_dx, yy + pan_dy + par_dy, fcx, fcy, 2.0)
                fence_next = 180.0 * _gaussian_blob(xx - pan_dx - par_dx, yy - pan_dy - par_dy, fcx, fcy, 2.0)

                # Independent mover exceeding depth_step_px=2.5 (parallax/speed = 6.0 px/frame).
                mcx, mcy = 18.0, 18.0
                mvx, mvy = -par_dy * 4.5, par_dx * 4.5  # perpendicular to camera pan!
                if math.hypot(mvx, mvy) < 4.5:
                    mvx, mvy = 6.0, 0.0
                mover_cur = 180.0 * _gaussian_blob(xx, yy, mcx, mcy, 2.0)
                mover_prev = 180.0 * _gaussian_blob(xx + pan_dx, yy + pan_dy, mcx - mvx, mcy - mvy, 2.0)
                mover_next = 180.0 * _gaussian_blob(xx - pan_dx, yy - pan_dy, mcx + mvx, mcy + mvy, 2.0)

                I_cur = bg + fence_cur + mover_cur
                I_prev = bg + fence_prev + mover_prev
                I_next = bg + fence_next + mover_next
                cam_to_prev = _make_const_flow(h, w, -pan_dx, -pan_dy)
                cam_to_next = _make_const_flow(h, w, +pan_dx, +pan_dy)

                # Negative control: depth_step_px = 0.0 -> fence MUST trigger mover vote, guard stays empty.
                out_noguard = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=2.0, depth_step_px=0.0)
                self.assertGreater(
                    float(out_noguard.thing_vote[32, 32].item()),
                    0.5,
                    f"[{name}] Negative control failed: unguarded fence did not trigger mover vote",
                )
                self.assertFalse(bool(out_noguard.near_fence_depth_guard.any().item()))

                # Guarded: depth_step_px = 2.5 covers parallax step (~1.34..1.5 px).
                out_guard = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=2.0, depth_step_px=2.5)
                self.assertTrue(
                    bool(out_guard.near_fence_depth_guard[32, 32].item()),
                    f"[{name}] Near fence not caught in near_fence_depth_guard",
                )
                self.assertLess(
                    float(out_guard.thing_vote[32, 32].item()),
                    float(out_noguard.thing_vote[32, 32].item()) - 0.4,
                    f"[{name}] Guard failed to suppress near fence mover vote",
                )
                # True independent mover MUST still vote mover under the guard!
                self.assertGreater(
                    float(out_guard.thing_vote[18, 18].item()),
                    0.7,
                    f"[{name}] Guard wrongly swallowed genuine independent mover",
                )

    def test_never_sole_judge_clamp_under_adversarial_weights(self) -> None:
        h, w = 32, 32
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, 2.0, 0.0)
        xx, yy = _make_grid_xy(h, w)
        I_cur_m = I_cur + 100.0 * _gaussian_blob(xx, yy, 16.0, 16.0, 2.0)

        for bad_w in (0.5, 0.9, 1.5, 100.0):
            out = run_cam_residual(
                I_prev, I_cur_m, I_next, cam_to_prev, cam_to_next, sc=2.0, max_vote_weight=bad_w
            )
            self.assertGreater(out.max_vote_weight, 0.0)
            self.assertLess(out.max_vote_weight, 0.5, f"max_vote_weight={bad_w} was not clamped < 0.5")

            strong_scene = torch.zeros((h, w), dtype=torch.float32, device=CPU)
            strong_thing = torch.ones((h, w), dtype=torch.float32, device=CPU)
            borderline = torch.full((h, w), 0.5, dtype=torch.float32, device=CPU)

            blended_scene = combine_cam_residual_station3_vote(strong_scene, out, vote_weight=0.95)
            blended_thing = combine_cam_residual_station3_vote(strong_thing, out, vote_weight=0.95)
            blended_border = combine_cam_residual_station3_vote(borderline, out, vote_weight=0.95)

            # Strong base verdicts (0.0 and 1.0) MUST NEVER be overturned!
            self.assertLess(float(blended_scene.max().item()), 0.5, "Strong scene verdict overturned by cam_residual")
            self.assertGreater(float(blended_thing.min().item()), 0.5, "Strong thing verdict overturned by cam_residual")
            # Borderline 0.5 IS moved cleanly toward mover vote at (16, 16) and scene vote at static pixel (16, 8).
            self.assertGreater(float(blended_border[16, 16].item()), 0.6)
            self.assertLess(float(blended_border[16, 8].item()), 0.4)

    def test_shapes_coarse_flow_scale_invariance_and_nonfinite_safety(self) -> None:
        h, w = 48, 64
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, 2.0, 0.0)
        xx, yy = _make_grid_xy(h, w)
        blob = 80.0 * _gaussian_blob(xx, yy, 32.0, 24.0, 2.2)
        I_cur_m = I_cur + blob

        # (H, W) vs (3, H, W): dj-base YUV weights (1.0, 0.7, 0.7) -> constant neutral chroma matches luma 1:1,
        # and identical 3-channel replication scales residual by 2.4x (matching sc * 2.4).
        out_gray = run_cam_residual(I_prev, I_cur_m, I_next, cam_to_prev, cam_to_next, sc=2.0)
        neutral_uv = torch.full((2, h, w), 512.0, dtype=torch.float32, device=CPU)
        out_yuv = run_cam_residual(
            torch.cat([I_prev.unsqueeze(0), neutral_uv], dim=0),
            torch.cat([I_cur_m.unsqueeze(0), neutral_uv], dim=0),
            torch.cat([I_next.unsqueeze(0), neutral_uv], dim=0),
            cam_to_prev,
            cam_to_next,
            sc=2.0,
        )
        self.assertGreater(float(out_yuv.thing_vote[24, 32].item()), 0.7)
        self.assertLess(float((out_gray.thing_vote - out_yuv.thing_vote).abs().max().item()), 1e-3)

        out_rgb_rep = run_cam_residual(
            I_prev.unsqueeze(0).repeat(3, 1, 1),
            I_cur_m.unsqueeze(0).repeat(3, 1, 1),
            I_next.unsqueeze(0).repeat(3, 1, 1),
            cam_to_prev,
            cam_to_next,
            sc=2.0 * 2.4,
        )
        self.assertLess(float((out_gray.thing_vote - out_rgb_rep.thing_vote).abs().max().item()), 1e-3)

        # Coarse flow (2, HC, WC)
        cam_p_coarse = _make_const_flow(h // 4, w // 4, -2.0, 0.0)
        cam_n_coarse = _make_const_flow(h // 4, w // 4, +2.0, 0.0)
        out_coarse = run_cam_residual(I_prev, I_cur_m, I_next, cam_p_coarse, cam_n_coarse, sc=2.0)
        self.assertLess(float((out_gray.thing_vote - out_coarse.thing_vote).abs().max().item()), 1e-4)

        # Scale invariance: 4x scale on images and sc must preserve normalized votes/scores closely.
        out_scaled = run_cam_residual(
            I_prev * 4.0, I_cur_m * 4.0, I_next * 4.0, cam_to_prev, cam_to_next, sc=8.0
        )
        self.assertLess(float((out_gray.thing_vote - out_scaled.thing_vote).abs().max().item()), 1e-3)
        self.assertLess(float((out_gray.scene_vote - out_scaled.scene_vote).abs().max().item()), 1e-3)

        # Non-finite resilience: NaN/Inf pixel must not contaminate output or masquerade as scene.
        I_bad = I_cur_m.clone()
        I_bad[10, 10] = float("nan")
        I_bad[10, 12] = float("inf")
        out_bad = run_cam_residual(I_prev, I_bad, I_next, cam_to_prev, cam_to_next, sc=2.0)
        self.assertTrue(bool(torch.isfinite(out_bad.thing_vote).all().item()))
        self.assertTrue(bool(torch.isfinite(out_bad.scene_vote).all().item()))
        self.assertFalse(bool(out_bad.valid_mask[10, 10].item()))
        self.assertFalse(bool(out_bad.valid_mask[10, 12].item()))
        self.assertEqual(float(out_bad.scene_vote[10, 10].item()), 0.0)
        self.assertEqual(float(out_bad.scene_vote[10, 12].item()), 0.0)
        # Clean mover far from NaN stays intact.
        self.assertGreater(float(out_bad.thing_vote[24, 32].item()), 0.7)

    def test_out_of_frame_border_never_votes_scene(self) -> None:
        h, w = 40, 48
        I_prev, I_cur, I_next, cam_to_prev, cam_to_next = self._panning_scene(h, w, 4.0, 0.0)
        out = run_cam_residual(I_prev, I_cur, I_next, cam_to_prev, cam_to_next, sc=2.0)
        # Right border pixels warp past w-1 under cam_to_next = +4.0 -> must be invalid, never scene!
        self.assertFalse(bool(out.valid_mask[:, -1].any().item()))
        self.assertEqual(float(out.scene_vote[:, -1].abs().max().item()), 0.0)
        self.assertEqual(float(out.thing_vote[:, -1].abs().max().item()), 0.0)


class TestFaceWholeAdversarial(unittest.TestCase):
    """Item 9 (`face_whole`): kFaceMask packing/loading + confidence-weighted hint + wall safety."""

    def _make_face_record(
        self,
        cells_h: int = 4,
        cells_w: int = 5,
        face_prob: torch.Tensor | None = None,
        confidence: torch.Tensor | None = None,
    ) -> FaceMaskRecord:
        fp = face_prob if face_prob is not None else torch.zeros((cells_h, cells_w), dtype=torch.float32, device=CPU)
        cf = confidence if confidence is not None else torch.zeros((cells_h, cells_w), dtype=torch.float32, device=CPU)
        return FaceMaskRecord(
            valid=True,
            detector_ran=True,
            absence_reason="present",
            cells_w=cells_w,
            cells_h=cells_h,
            face_prob=fp,
            confidence=cf,
        )

    def test_kfacemask_roundtrip_non_mult16_with_and_without_src_hw(self) -> None:
        norm_boxes = [(0.15, 0.20, 0.55, 0.65, 0.92), (0.60, 0.10, 0.85, 0.45, 0.78)]
        for src_w, src_h in ((70, 53), (67, 51)):
            boxes = [
                (nx0 * src_w, ny0 * src_h, nx1 * src_w, ny1 * src_h, score)
                for nx0, ny0, nx1, ny1, score in norm_boxes
            ]
            exp_cw = math.ceil(src_w / FACE_MASK_CELL_PX)
            exp_ch = math.ceil(src_h / FACE_MASK_CELL_PX)
            exp_sw = math.ceil(src_w / FACE_MASK_SOFT_PX)
            exp_sh = math.ceil(src_h / FACE_MASK_SOFT_PX)

            payload = pack_kfacemask_bytes(src_w, src_h, boxes, detector_ran=True, include_soft=True)
            self.assertGreater(len(payload), FACE_MASK_FIXED_BYTES)

            rec_exact = load_kfacemask(payload, device=CPU, src_hw=(src_h, src_w))
            self.assertTrue(rec_exact.valid, rec_exact.absence_reason)
            self.assertTrue(rec_exact.detector_ran)
            self.assertFalse(rec_exact.truncated)
            self.assertEqual((rec_exact.cells_h, rec_exact.cells_w), (exp_ch, exp_cw))
            self.assertEqual(tuple(rec_exact.face_prob.shape), (exp_ch, exp_cw))
            self.assertEqual(tuple(rec_exact.confidence.shape), (exp_ch, exp_cw))
            self.assertGreater(float(rec_exact.face_prob.max().item()), 0.7)
            self.assertGreater(float(rec_exact.confidence.max().item()), 0.7)
            self.assertIsNotNone(rec_exact.soft_mask)
            self.assertEqual(tuple(rec_exact.soft_mask.shape), (exp_sh, exp_sw))
            self.assertGreater(float(rec_exact.soft_mask.max().item()), 0.7)
            self.assertEqual(len(rec_exact.boxes), 2)

            # Inference path without src_hw.
            rec_inf = load_kfacemask(payload, device=CPU, src_hw=None)
            self.assertTrue(rec_inf.valid, rec_inf.absence_reason)
            self.assertGreater(float(rec_inf.face_prob.max().item()), 0.7)
            self.assertGreater(float(rec_inf.confidence.max().item()), 0.7)
            self.assertIsNotNone(rec_inf.soft_mask)
            self.assertEqual(tuple(rec_inf.soft_mask.shape), (exp_sh, exp_sw))
            self.assertGreater(float(rec_inf.soft_mask.max().item()), 0.7)

            # Round-trip from file on disk.
            with tempfile.TemporaryDirectory() as tmp:
                p = Path(tmp) / "facemask.bin"
                p.write_bytes(payload)
                rec_file = load_kfacemask(p, device=CPU, src_hw=(src_h, src_w))
                self.assertTrue(rec_file.valid)
                self.assertGreater(float(rec_file.face_prob.max().item()), 0.7)
                self.assertGreater(float(rec_file.confidence.max().item()), 0.7)
                self.assertEqual(tuple(rec_file.soft_mask.shape), (exp_sh, exp_sw))
                self.assertGreater(float(rec_file.soft_mask.max().item()), 0.7)

        # Payload without soft mask flag (include_soft=False): FaceMask.h PayloadBytes() always allocates
        # kFixedBytes + Cells() + SoftCells() with zeroed soft bytes when kSoftMask flag is unset.
        exp_cw0 = math.ceil(70 / FACE_MASK_CELL_PX)
        exp_ch0 = math.ceil(53 / FACE_MASK_CELL_PX)
        exp_sw0 = math.ceil(70 / FACE_MASK_SOFT_PX)
        exp_sh0 = math.ceil(53 / FACE_MASK_SOFT_PX)
        boxes_70x53 = [
            (nx0 * 70, ny0 * 53, nx1 * 70, ny1 * 53, score)
            for nx0, ny0, nx1, ny1, score in norm_boxes
        ]
        payload_nosoft = pack_kfacemask_bytes(70, 53, boxes_70x53, detector_ran=True, include_soft=False)
        self.assertEqual(len(payload_nosoft), FACE_MASK_FIXED_BYTES + exp_cw0 * exp_ch0 + exp_sw0 * exp_sh0)
        rec_nosoft = load_kfacemask(payload_nosoft, device=CPU, src_hw=(53, 70))
        self.assertTrue(rec_nosoft.valid)
        self.assertGreater(float(rec_nosoft.face_prob.max().item()), 0.7)
        self.assertGreater(float(rec_nosoft.confidence.max().item()), 0.7)
        self.assertIsNone(rec_nosoft.soft_mask)

        # Truncation flag when boxes > FACE_MASK_MAX_FACES.
        many_boxes = [(0.05, 0.05, 0.25, 0.25, 0.5) for _ in range(FACE_MASK_MAX_FACES + 5)]
        payload_trunc = pack_kfacemask_bytes(64, 64, many_boxes, detector_ran=True, include_soft=False)
        rec_trunc = load_kfacemask(payload_trunc, device=CPU)
        self.assertTrue(rec_trunc.valid)
        self.assertTrue(rec_trunc.truncated)
        self.assertEqual(len(rec_trunc.boxes), FACE_MASK_MAX_FACES)

        # detector_ran=False must be explicitly preserved and cause run_face_whole to abstain cleanly.
        payload_norun = pack_kfacemask_bytes(64, 64, [], detector_ran=False, include_soft=False)
        rec_norun = load_kfacemask(payload_norun, device=CPU)
        self.assertTrue(rec_norun.valid)
        self.assertFalse(rec_norun.detector_ran)
        out_norun = run_face_whole(rec_norun, (16, 16), device=CPU)
        self.assertEqual(out_norun.absence_reason, "detector_did_not_run")
        self.assertEqual(float(out_norun.effective_weight.abs().max().item()), 0.0)

    def test_kfacemask_corrupt_missing_mismatch_explicit_reasons(self) -> None:
        valid_payload = pack_kfacemask_bytes(70, 53, [(0.2, 0.2, 0.6, 0.6, 0.9)], detector_ran=True, include_soft=True)
        bad_magic = bytearray(valid_payload)
        bad_magic[0] ^= 0xFF
        trailing = valid_payload + b"\x00"

        bad_cases: List[Tuple[str, object, Tuple[int, int] | None]] = [
            ("none", None, None),
            ("empty_bytes", b"", None),
            ("trunc_header", valid_payload[:8], None),
            ("trunc_fixed", valid_payload[: FACE_MASK_FIXED_BYTES - 1], None),
            ("bad_magic", bytes(bad_magic), None),
            ("wrong_src_hw", valid_payload, (50, 70)),
            ("trailing_byte", trailing, None),
            ("missing_path", r"Z:\nonexistent_dir_xyz\no_such_facemask.bin", None),
        ]
        for label, src, src_hw in bad_cases:
            with self.subTest(case=label):
                rec = load_kfacemask(src, device=CPU, src_hw=src_hw)
                self.assertFalse(rec.valid, f"Corrupt case '{label}' unexpectedly reported valid=True")
                self.assertTrue(
                    isinstance(rec.absence_reason, str) and len(rec.absence_reason.strip()) > 0,
                    f"Corrupt case '{label}' missing explicit absence_reason",
                )

        # Corrupt file on disk.
        with tempfile.TemporaryDirectory() as tmp:
            corrupt_path = Path(tmp) / "corrupt.bin"
            corrupt_path.write_bytes(b"not a valid kfacemask payload")
            rec = load_kfacemask(str(corrupt_path), device=CPU)
            self.assertFalse(rec.valid)
            self.assertTrue(rec.absence_reason.strip())

    def test_confidence_weighted_hint_smooth_and_never_hard_ban(self) -> None:
        ch, cw = 1, 5
        fp = torch.ones((ch, cw), dtype=torch.float32, device=CPU)
        cf = torch.tensor([[0.0, 0.25, 0.5, 0.75, 1.0]], dtype=torch.float32, device=CPU)
        rec = self._make_face_record(ch, cw, fp, cf)

        target_hw = (ch, cw)
        luma = _make_smooth_texture(16, 80, scale=120.0)
        # downsample texture to cell grid while keeping rich variation
        luma_c = torch.tensor([[40.0, 140.0, 50.0, 160.0, 60.0]], dtype=torch.float32, device=CPU)
        base_fg = torch.ones(target_hw, dtype=torch.float32, device=CPU)
        motion_diff = torch.full(target_hw, 30.0, dtype=torch.float32, device=CPU)
        motion_tol = 10.0
        cam_vote = torch.ones(target_hw, dtype=torch.float32, device=CPU)
        cam_err = torch.full(target_hw, 40.0, dtype=torch.float32, device=CPU)

        out = run_face_whole(
            rec,
            target_hw,
            motion_diff=motion_diff,
            motion_tol=motion_tol,
            base_fg=base_fg,
            luma=luma_c,
            cam_photometric_err=cam_err,
            cam_residual_thing_vote=cam_vote,
            sc=4.0,
        )
        self.assertTrue(out.face_record_valid)
        self.assertEqual(out.card_form, SWITCH_METADATA["face_whole"].card_form)
        ew = out.effective_weight[0]
        sd = out.scene_drop_threshold_scale[0]
        cs = out.cut_suppression[0]

        # Low-confidence cells (conf <= 0.25) must get zero effective weight and no boost.
        self.assertEqual(float(ew[0].item()), 0.0)
        self.assertEqual(float(ew[1].item()), 0.0)
        self.assertAlmostEqual(float(sd[0].item()), 1.0, places=5)
        self.assertAlmostEqual(float(sd[1].item()), 1.0, places=5)
        self.assertEqual(float(cs[1].item()), 0.0)

        # Higher confidence scales monotonically up to <= 2.0 (NEVER a hard ban!).
        self.assertGreater(float(ew[2].item()), 0.0)
        self.assertGreater(float(ew[3].item()), float(ew[2].item()))
        self.assertGreater(float(ew[4].item()), float(ew[3].item()))
        self.assertGreater(float(sd[4].item()), 1.0)
        self.assertLessEqual(float(sd[4].item()), 2.0 + 1e-5, "scene_drop_threshold_scale exceeded 2.0x hard-ban cap")
        self.assertGreaterEqual(float(sd[4].item()), float(sd[3].item()))
        self.assertGreaterEqual(float(sd[3].item()), float(sd[2].item()))
        self.assertTrue(bool(torch.isfinite(out.fg_motion_threshold_scale).all().item()))
        del luma

    def test_covering_override_preserves_cut_with_negative_control(self) -> None:
        h, w = 4, 6
        fp = torch.ones((h, w), dtype=torch.float32, device=CPU)
        cf = torch.full((h, w), 0.95, dtype=torch.float32, device=CPU)
        rec = self._make_face_record(h, w, fp, cf)

        luma = _make_smooth_texture(h, w, scale=120.0)
        base_fg = torch.ones((h, w), dtype=torch.float32, device=CPU)
        proposed_cut = torch.ones((h, w), dtype=torch.float32, device=CPU)
        covering = torch.zeros((h, w), dtype=torch.float32, device=CPU)
        covering[:, :3] = 0.80  # > 0.25 -> override!
        covering[:, 3] = 0.25   # exact boundary -> NOT > 0.25
        covering[:, 4:] = 0.00  # uncovered -> negative control

        out = run_face_whole(
            rec,
            (h, w),
            base_fg=base_fg,
            proposed_interior_cut=proposed_cut,
            covering_evidence=covering,
            luma=luma,
            cam_photometric_err=torch.full((h, w), 32.0, dtype=torch.float32, device=CPU),
            cam_residual_thing_vote=torch.ones((h, w), dtype=torch.float32, device=CPU),
            sc=4.0,
        )
        # Covered half (> 0.25): override ON, zero cut suppression, cut preserved at 1.0!
        self.assertTrue(bool(out.covering_override_mask[:, :3].all().item()))
        self.assertEqual(float(out.cut_suppression[:, :3].abs().max().item()), 0.0)
        self.assertIsNotNone(out.updated_interior_cut)
        self.assertTrue(torch.equal(out.updated_interior_cut[:, :3].bool(), (proposed_cut[:, :3] > 0.5)))

        # Exact boundary 0.25 stays non-overridden (contract specifies > 0.25).
        self.assertFalse(bool(out.covering_override_mask[:, 3].any().item()))

        # Negative control (covering == 0.0): cut IS suppressed below 1.0!
        self.assertFalse(bool(out.covering_override_mask[:, 4:].any().item()))
        self.assertGreater(float(out.cut_suppression[:, 4:].mean().item()), 0.3)
        self.assertLess(
            float(out.updated_interior_cut[:, 4:].float().mean().item()),
            float(proposed_cut[:, 4:].float().mean().item()) - 0.3,
        )

    def test_wrong_mask_plain_static_wall_zero_ghosting(self) -> None:
        h, w = 32, 32
        ch, cw = 2, 2
        rec = self._make_face_record(
            ch, cw, torch.ones((ch, cw), device=CPU), torch.full((ch, cw), 0.99, device=CPU)
        )
        plain_wall = torch.full((h, w), 128.0, dtype=torch.float32, device=CPU)
        base_fg = torch.zeros((h, w), dtype=torch.float32, device=CPU)

        out_wall = run_face_whole(
            rec,
            (h, w),
            motion_diff=torch.zeros((h, w), device=CPU),
            motion_tol=8.0,
            base_fg=base_fg,
            luma=plain_wall,
            cam_photometric_err=torch.zeros((h, w), device=CPU),
            cam_residual_thing_vote=torch.zeros((h, w), device=CPU),
            sc=8.0,
        )
        self.assertEqual(float(out_wall.effective_weight.abs().max().item()), 0.0)
        self.assertTrue(bool(out_wall.wall_guard_suppressed.any().item()))
        self.assertIsNotNone(out_wall.updated_fg)
        self.assertEqual(float(out_wall.updated_fg.float().abs().max().item()), 0.0)

        # Negative control: genuine moving textured face at exact same mask region DOES get positive weight.
        face_luma = _make_smooth_texture(h, w, scale=140.0)
        out_face = run_face_whole(
            rec,
            (h, w),
            motion_diff=torch.full((h, w), 16.0, device=CPU),
            motion_tol=8.0,
            base_fg=torch.ones((h, w), device=CPU),
            luma=face_luma,
            cam_photometric_err=torch.full((h, w), 32.0, device=CPU),
            cam_residual_thing_vote=torch.ones((h, w), device=CPU),
            sc=8.0,
        )
        self.assertGreater(float(out_face.effective_weight.mean().item()), 0.3)

    def test_wrong_mask_textured_static_wall_noisy_flow_zero_ghosting(self) -> None:
        h, w = 32, 32
        ch, cw = 2, 2
        rec = self._make_face_record(
            ch, cw, torch.ones((ch, cw), device=CPU), torch.full((ch, cw), 0.99, device=CPU)
        )
        # Richly textured static brick wall.
        brick_wall = _make_smooth_texture(h, w, scale=160.0)
        base_fg = torch.zeros((h, w), dtype=torch.float32, device=CPU)
        # Noisy sub-threshold matcher flow (non-zero motion_diff!).
        noisy_motion = torch.full((h, w), 5.0, dtype=torch.float32, device=CPU)

        # Case A: cam_residual_thing_vote == 0.0 (static camera consistency).
        out_a = run_face_whole(
            rec,
            (h, w),
            motion_diff=noisy_motion,
            motion_tol=8.0,
            base_fg=base_fg,
            luma=brick_wall,
            cam_photometric_err=torch.full((h, w), 1.5, device=CPU),
            cam_residual_thing_vote=torch.zeros((h, w), device=CPU),
            sc=8.0,
        )
        self.assertEqual(float(out_a.effective_weight.abs().max().item()), 0.0)
        self.assertTrue(bool(out_a.wall_guard_suppressed.any().item()))
        self.assertIsNotNone(out_a.updated_fg)
        self.assertEqual(float(out_a.updated_fg.float().abs().max().item()), 0.0)

        # Case B: cam_residual_thing_vote is None, only low cam_photometric_err without base_fg.
        out_b = run_face_whole(
            rec,
            (h, w),
            motion_diff=noisy_motion,
            motion_tol=8.0,
            base_fg=base_fg,
            luma=brick_wall,
            cam_photometric_err=torch.full((h, w), 1.0, device=CPU),
            cam_residual_thing_vote=None,
            sc=8.0,
        )
        self.assertEqual(float(out_b.effective_weight.abs().max().item()), 0.0)
        self.assertIsNotNone(out_b.updated_fg)
        self.assertEqual(float(out_b.updated_fg.float().abs().max().item()), 0.0)

        # Negative control: exact same textured region WITH independent motion evidence gets positive weight.
        out_pos = run_face_whole(
            rec,
            (h, w),
            motion_diff=noisy_motion,
            motion_tol=8.0,
            base_fg=torch.ones((h, w), device=CPU),
            luma=brick_wall,
            cam_photometric_err=torch.full((h, w), 32.0, device=CPU),
            cam_residual_thing_vote=torch.ones((h, w), device=CPU),
            sc=8.0,
        )
        self.assertGreater(float(out_pos.effective_weight.mean().item()), 0.3)

    def test_invalid_record_is_safe_noop_and_nonfinite_isolated(self) -> None:
        h, w = 16, 16
        base_fg = torch.tensor([[float((r + c) % 2) for c in range(w)] for r in range(h)], dtype=torch.float32)
        prop_cut = torch.full((h, w), 0.7, dtype=torch.float32)

        out = run_face_whole(None, (h, w), base_fg=base_fg, proposed_interior_cut=prop_cut)
        self.assertFalse(out.face_record_valid)
        self.assertTrue(out.absence_reason.strip())
        self.assertEqual(float(out.effective_weight.abs().max().item()), 0.0)
        self.assertTrue(torch.allclose(out.scene_drop_threshold_scale, torch.ones((h, w))))
        self.assertEqual(float(out.cut_suppression.abs().max().item()), 0.0)
        self.assertIsNotNone(out.updated_fg)
        self.assertTrue(torch.equal(out.updated_fg.bool(), base_fg > 0.5))
        self.assertIsNotNone(out.updated_interior_cut)
        self.assertTrue(torch.equal(out.updated_interior_cut.bool(), prop_cut > 0.5))

        # Non-finite values in inputs must not produce NaN outputs.
        rec = self._make_face_record(1, 1, torch.tensor([[float("nan")]]), torch.tensor([[0.9]]))
        luma = torch.full((h, w), 100.0)
        luma[0, 0] = float("nan")
        cov = torch.zeros((h, w))
        cov[1, 1] = float("nan")
        out_nf = run_face_whole(rec, (h, w), base_fg=base_fg, luma=luma, covering_evidence=cov)
        self.assertTrue(bool(torch.isfinite(out_nf.effective_weight).all().item()))
        self.assertTrue(bool(torch.isfinite(out_nf.scene_drop_threshold_scale).all().item()))
        self.assertTrue(bool(torch.isfinite(out_nf.cut_suppression).all().item()))


class TestThingIdsAdversarial(unittest.TestCase):
    """Item 10 (`thing_ids`): exact Hungarian (>32 cap), tracking, split/join, occlusion hold, cuts."""

    def test_solve_hungarian_exact_optimality_vs_bruteforce(self) -> None:
        # Classic greedy trap: greedy picks (0->0, 1->1) cost 101; optimal picks (0->1, 1->0) cost 4.
        trap = [[1.0, 2.0], [2.0, 100.0]]
        assign = solve_hungarian(trap)
        self.assertEqual(assign, [1, 0])

        gen = torch.Generator(device=CPU)
        gen.manual_seed(20261229)
        shapes = [(4, 4), (5, 5), (6, 6), (3, 5), (5, 3), (4, 6)]
        for idx in range(18):
            m, n = shapes[idx % len(shapes)]
            mat = (torch.rand((m, n), generator=gen) * 20.0 - 5.0).tolist()
            if idx % 3 == 0:
                # Sprinkle forbidden edges.
                mat[0][0] = 1e12
                if m > 1 and n > 1:
                    mat[1][1] = 1e12
            got = solve_hungarian(mat, forbidden_cost=1e9)
            self.assertEqual(len(got), m)
            matched, got_cost = _assignment_cost(mat, got, forbidden_cost=1e9)
            opt_matched, opt_cost = _bruteforce_hungarian_min_cost(mat, forbidden_cost=1e9)
            self.assertEqual(
                matched,
                opt_matched,
                msg=f"Hungarian cardinality mismatch on case {idx} ({m}x{n}): got {matched} vs opt {opt_matched}",
            )
            self.assertEqual(
                matched,
                min(m, n),
                msg=f"Expected full min(m, n)={min(m, n)} matching on case {idx} ({m}x{n}), got {matched}",
            )
            self.assertAlmostEqual(got_cost, opt_cost, places=6, msg=f"Suboptimal Hungarian on case {idx} ({m}x{n})")

    def test_solve_hungarian_exceeds_32_cap_48_objects_and_rectangular(self) -> None:
        n = 48
        gen = torch.Generator(device=CPU)
        gen.manual_seed(99)
        perm = torch.randperm(n, generator=gen).tolist()
        mat = [[10.0 + 0.01 * ((r * 7 + c * 13) % 19) for c in range(n)] for r in range(n)]
        for r, c in enumerate(perm):
            mat[r][c] = 0.01 * (r % 5)
        got = solve_hungarian(mat)
        self.assertEqual(got, perm, "Hungarian failed >32-object exact permutation recovery (legacy 32 cap?)")

        # Rectangular 48x36 (more rows than cols) and 36x48 (more cols than rows).
        mat_tall = [row[:36] for row in mat]
        got_tall = solve_hungarian(mat_tall)
        self.assertEqual(len(got_tall), 48)
        self.assertEqual(sum(1 for c in got_tall if c != -1), 36)
        self.assertEqual(len(set(c for c in got_tall if c != -1)), 36)

        mat_wide = mat[:36]
        got_wide = solve_hungarian(mat_wide)
        self.assertEqual(len(got_wide), 36)
        self.assertEqual(sum(1 for c in got_wide if c != -1), 36)
        self.assertEqual(len(set(got_wide)), 36)

    def test_solve_hungarian_nan_inf_forbidden_empty_and_validation(self) -> None:
        self.assertEqual(solve_hungarian([]), [])
        self.assertEqual(solve_hungarian([[3.0]]), [0])

        # Row completely forbidden must return -1 without disrupting feasible rows.
        mat = [
            [1e12, 1e12, 1e12],
            [5.0, 1.0, 9.0],
            [2.0, 8.0, 7.0],
        ]
        got = solve_hungarian(mat, forbidden_cost=1e9)
        self.assertEqual(got, [-1, 1, 0])

        # NaN / +Inf entries sanitized cleanly.
        mat_nf = [
            [float("nan"), 1.0, float("inf")],
            [2.0, float("inf"), 9.0],
            [9.0, 9.0, 0.5],
        ]
        got_nf = solve_hungarian(mat_nf, forbidden_cost=1e9)
        self.assertEqual(got_nf, [1, 0, 2])

        # Non-finite forbidden_cost and ragged rows must raise ValueError.
        with self.assertRaises(ValueError):
            solve_hungarian([[1.0, 2.0]], forbidden_cost=float("inf"))
        with self.assertRaises(ValueError):
            solve_hungarian([[1.0, 2.0], [3.0]])

    def test_crossing_trajectories_14f_and_40_blob_sequence(self) -> None:
        h, w = 48, 80
        n_frames = 14
        fg_seq: List[torch.Tensor] = []
        mot_seq: List[torch.Tensor] = []

        # Two blobs cross horizontally in opposite directions (separated slightly in y so no merge) + 1 static blob.
        for t in range(n_frames):
            fg = torch.zeros((h, w), dtype=torch.bool, device=CPU)
            mot = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)

            x1 = 10 + t * 4
            fg[10:18, x1 : x1 + 6] = True
            mot[0, 10:18, x1 : x1 + 6] = 4.0

            x2 = 64 - t * 4
            fg[21:29, x2 : x2 + 6] = True
            mot[0, 21:29, x2 : x2 + 6] = -4.0

            # Static control blob
            fg[34:42, 34:42] = True
            fg_seq.append(fg)
            mot_seq.append(mot)

        outs, metrics = run_thing_ids_sequence(fg_seq, mot_seq)
        self.assertEqual(len(outs), n_frames)
        self.assertTrue(all(o.marked_only for o in outs))
        self.assertEqual(len(outs[0].active_ids), 3)
        self.assertEqual(outs[-1].active_ids, outs[0].active_ids)
        self.assertAlmostEqual(float(metrics["id_retention_10f"]), 1.0, places=6)
        self.assertTrue(all(len(o.split_ids) == 0 and len(o.join_ids) == 0 for o in outs))

        # 40 simultaneous moving blobs (> 32 legacy cap!) tracked over 10 frames.
        mh, mw = 120, 120
        m_fg: List[torch.Tensor] = []
        m_mot: List[torch.Tensor] = []
        for t in range(10):
            fg = torch.zeros((mh, mw), dtype=torch.bool, device=CPU)
            mot = torch.zeros((2, mh, mw), dtype=torch.float32, device=CPU)
            for idx in range(40):
                row = idx // 8
                col = idx % 8
                y0 = 6 + row * 20
                x0 = 4 + col * 13 + t
                fg[y0 : y0 + 5, x0 : x0 + 5] = True
                mot[0, y0 : y0 + 5, x0 : x0 + 5] = 1.0
            m_fg.append(fg)
            m_mot.append(mot)

        m_outs, m_metrics = run_thing_ids_sequence(m_fg, m_mot)
        self.assertEqual(len(m_outs[0].active_ids), 40)
        self.assertEqual(set(m_outs[-1].active_ids), set(m_outs[0].active_ids))
        self.assertAlmostEqual(float(m_metrics["id_retention_10f"]), 1.0, places=6)

    def test_splits_and_joins_marked_unsure_with_negative_control(self) -> None:
        h, w = 32, 48
        # Split: 1 wide blob -> 2 daughter blobs overlapping parent.
        f_one = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        f_one[10:20, 8:40] = True
        f_two = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        f_two[10:20, 8:22] = True
        f_two[10:20, 26:40] = True

        trk_split = ThingIdTracker()
        trk_split.step(0, f_one)
        out_split = trk_split.step(1, f_two)
        self.assertGreaterEqual(len(out_split.split_ids), 1, "Split was not detected in split_ids")
        self.assertTrue(bool(out_split.unsure_mask.any().item()), "Split was not marked in unsure_mask")

        # Join: 2 blobs -> 1 merged blob overlapping both parents.
        trk_join = ThingIdTracker()
        trk_join.step(0, f_two)
        out_join = trk_join.step(1, f_one)
        self.assertGreaterEqual(len(out_join.join_ids), 1, "Join was not detected in join_ids")
        self.assertTrue(bool(out_join.unsure_mask.any().item()), "Join was not marked in unsure_mask")

        # Negative control: rigid translation of single blob -> zero splits, zero joins, not unsure.
        trk_clean = ThingIdTracker()
        f_shift = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        f_shift[10:20, 10:42] = True
        trk_clean.step(0, f_one)
        out_clean = trk_clean.step(1, f_shift)
        self.assertEqual(out_clean.split_ids, [])
        self.assertEqual(out_clean.join_ids, [])
        self.assertFalse(bool(out_clean.unsure_mask.any().item()))

    def test_occlusion_hold_zero_render_weight_relink_and_expiry(self) -> None:
        h, w = 32, 64
        max_hold = 3
        empty = torch.zeros((h, w), dtype=torch.bool, device=CPU)

        def make_blob(x0: int) -> Tuple[torch.Tensor, torch.Tensor]:
            fg = torch.zeros((h, w), dtype=torch.bool, device=CPU)
            mot = torch.zeros((2, h, w), dtype=torch.float32, device=CPU)
            fg[10:18, x0 : x0 + 8] = True
            mot[0, 10:18, x0 : x0 + 8] = 2.0
            return fg, mot

        # Subtest A: occluded for exactly max_hold (3) frames -> relinks with SAME ID!
        trk = ThingIdTracker(max_occlusion_hold_frames=max_hold)
        fg0, mot0 = make_blob(10)
        fg1, mot1 = make_blob(12)
        out0 = trk.step(0, fg0, mot0)
        out1 = trk.step(1, fg1, mot1)
        self.assertEqual(len(out0.active_ids), 1)
        orig_id = out0.active_ids[0]
        self.assertEqual(out1.active_ids, [orig_id])

        for t in (2, 3, 4):
            out_occ = trk.step(t, empty)
            self.assertIn(orig_id, out_occ.expected_not_seen_ids)
            self.assertNotIn(orig_id, out_occ.active_ids)
            st = out_occ.expected_not_seen_states[orig_id]
            self.assertEqual(st.status, "expected, not seen")
            self.assertEqual(st.render_weight, 0.0, "Occluded held thing must have strictly 0.0 render_weight")
            self.assertFalse(bool((out_occ.id_map == orig_id).any().item()), "Occluded thing leaked into id_map")

        # Reappears at carried position x0 = 12 + 4 * 2 = 20.
        fg5, mot5 = make_blob(20)
        out5 = trk.step(5, fg5, mot5)
        self.assertEqual(out5.active_ids, [orig_id], "Failed to re-link ID after occlusion within hold window")
        self.assertNotIn(orig_id, out5.expected_not_seen_ids)

        # Subtest B: occluded for max_hold + 1 (4) frames -> retires cleanly, new blob gets fresh ID!
        trk2 = ThingIdTracker(max_occlusion_hold_frames=max_hold)
        o0 = trk2.step(0, fg0, mot0)
        old_id = o0.active_ids[0]
        for t in (1, 2, 3):
            o_hold = trk2.step(t, empty)
            self.assertIn(old_id, o_hold.expected_not_seen_ids)
        o_exp = trk2.step(4, empty)
        self.assertNotIn(old_id, o_exp.expected_not_seen_ids, "Expired track lingered past max_occlusion_hold_frames")
        self.assertNotIn(old_id, o_exp.active_ids)

        fg_new, mot_new = make_blob(18)
        o_new = trk2.step(5, fg_new, mot_new)
        self.assertEqual(len(o_new.active_ids), 1)
        self.assertNotEqual(o_new.active_ids[0], old_id, "Retired ID was illegally reused")

    def test_hard_cut_reset_zero_leakage_and_non_contiguous_frame_idx(self) -> None:
        h, w = 32, 48
        fg_a = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        fg_a[8:16, 8:16] = True
        fg_b = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        fg_b[20:28, 28:36] = True

        trk = ThingIdTracker(max_occlusion_hold_frames=K_DEFAULT_OCCLUSION_HOLD_FRAMES)
        ids_before = set()
        # Keep blob a & b steady across t=0..10; introduce blob c at t=6..9 and hide it at t=10
        # so cut-wipe of occlusion-held tracks is tested without polluting the t=1..10 retention window.
        fg_c = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        fg_c[4:10, 34:40] = True
        for t in range(11):
            mask = fg_a | fg_b
            if 6 <= t <= 9:
                mask = mask | fg_c
            out = trk.step(t, mask)
            ids_before.update(out.active_ids)
            prev_epoch = out.scene_epoch
        self.assertEqual(len(out.expected_not_seen_ids), 1)

        # Hard cut on frame 11 with identical spatial mask!
        out_cut = trk.step(11, fg_a | fg_b, is_cut=True)
        self.assertTrue(out_cut.is_cut_reset)
        self.assertEqual(out_cut.carried_from_prev_count, 0)
        self.assertEqual(out_cut.scene_epoch, prev_epoch + 1)
        self.assertEqual(out_cut.expected_not_seen_ids, [], "Occluded pre-cut tracks leaked past cut reset")
        self.assertTrue(ids_before.isdisjoint(set(out_cut.active_ids)), "Pre-cut ID leaked across cut reset")
        self.assertTrue(out_cut.marked_only)

        # Keep second epoch steady for 10 frames (frames 11..20).
        for t in range(12, 21):
            trk.step(t, fg_a | fg_b)

        metrics = trk.compute_metrics(horizon_frames=10)
        # Windows crossing the cut (e.g. 5->14) must be excluded; remaining pure windows (0->9, 1->10, 11->20) retain IDs cleanly.
        self.assertEqual(metrics["windows_evaluated"], 3)
        self.assertIsInstance(metrics["id_retention_10f"], float)
        self.assertAlmostEqual(float(metrics["id_retention_10f"]), 1.0, places=6)

        # Non-contiguous frame_idx: only (0, 9) spans horizon_frames=10 (step=9).
        trk_nc = ThingIdTracker()
        trk_nc.step(0, fg_a)
        trk_nc.step(1, fg_a)
        trk_nc.step(5, fg_a)
        trk_nc.step(9, fg_a)
        m_nc = trk_nc.compute_metrics(horizon_frames=10)
        self.assertEqual(m_nc["windows_evaluated"], 1)
        self.assertEqual(m_nc["eligible_thing_instances"], 1)
        self.assertEqual(m_nc["retained_thing_instances"], 1)
        self.assertAlmostEqual(float(m_nc["id_retention_10f"]), 1.0, places=6)

        # If every frame is a cut, no valid non-cut 10-frame window exists (exact contract: 0 windows, 0.0 float).
        trk_cuts = ThingIdTracker()
        for t in range(12):
            trk_cuts.step(t, fg_a, is_cut=(t > 0))
        m_cuts = trk_cuts.compute_metrics(horizon_frames=10)
        self.assertEqual(m_cuts["windows_evaluated"], 0)
        self.assertEqual(m_cuts["eligible_thing_instances"], 0)
        self.assertEqual(m_cuts["retained_thing_instances"], 0)
        self.assertIsInstance(m_cuts["id_retention_10f"], float)
        self.assertEqual(m_cuts["id_retention_10f"], 0.0)

    def test_min_area_filter_and_explicit_thing_labels(self) -> None:
        h, w = 24, 32
        fg = torch.zeros((h, w), dtype=torch.bool, device=CPU)
        fg[2, 2:4] = True  # area 2 < min_area 4 -> ignored
        fg[10:14, 10:14] = True  # area 16 >= min_area 4 -> tracked

        trk = ThingIdTracker(min_area=4)
        out = trk.step(0, fg)
        self.assertEqual(len(out.active_ids), 1)

        # Two touching regions separated only by explicit thing_labels.
        labels = torch.zeros((h, w), dtype=torch.long, device=CPU)
        labels[8:16, 8:16] = 1
        labels[8:16, 16:24] = 2
        trk_lbl = ThingIdTracker(min_area=4)
        out_lbl = trk_lbl.step(0, labels > 0, thing_labels=labels)
        self.assertEqual(len(out_lbl.active_ids), 2)


class TestShutterBlurCandidateAdversarial(unittest.TestCase):
    """Candidate for Item 7 (`rim_ramp`): boxcar PSF second moment + shutter duty + 2D deconvolution."""

    def test_boxcar_recovery_across_angles_and_taus_with_horizontal_neg_control(self) -> None:
        h, w = 96, 96
        speed = 16.0
        cases = [
            (0.0, 0.25),
            (0.0, 0.50),
            (0.0, 0.80),
            (30.0, 0.50),
            (45.0, 0.25),
            (45.0, 0.80),
            (90.0, 0.50),
            (135.0, 0.50),
        ]
        for angle_deg, tau in cases:
            with self.subTest(angle_deg=angle_deg, tau=tau):
                theta = math.radians(angle_deg)
                true_L = tau * speed
                img = _boxcar_blurred_edge(
                    h, w, motion_angle_rad=theta, edge_normal_angle_rad=theta, blur_length_px=true_L
                )
                vx, vy = speed * math.cos(theta), speed * math.sin(theta)
                est = estimate_shutter_and_blur_length(img, (vx, vy), sc=0.5, dt_frames=1.0)
                self.assertTrue(est.valid, f"Unexpected abstain: {est.abstain_reason}")
                self.assertGreater(est.sample_count, 0)
                self.assertAlmostEqual(
                    est.shutter_tau, tau, delta=0.14, msg=f"tau mismatch at {angle_deg}°: {est.shutter_tau} vs {tau}"
                )
                self.assertAlmostEqual(
                    est.blur_length_px,
                    true_L,
                    delta=2.2,
                    msg=f"blur_length mismatch at {angle_deg}°: {est.blur_length_px} vs {true_L}",
                )
                self.assertAlmostEqual(
                    float(est.blur_length_map[h // 2, w // 2].item()),
                    est.shutter_tau * speed,
                    places=3,
                )
                # Mandatory same-input negative control at 90°: naive horizontal-only transect fails completely!
                if angle_deg == 90.0:
                    naive_h_width = _naive_boxcar_width_from_1d_profile(img[h // 2, :])
                    self.assertLess(naive_h_width, 0.5, "Negative control expected near-zero horizontal width at 90°")
                    self.assertGreater(abs(naive_h_width - true_L), 5.0)

    def test_oblique_edge_orientation_invariance_vs_edge_normal_foreshortening(self) -> None:
        h, w = 112, 112
        speed = 20.0
        tau = 0.5
        true_L = tau * speed  # 10.0 px along motion
        motion_angle = 0.0  # horizontal motion (+x)
        edge_normal = math.radians(60.0)  # |cos(60°)| = 0.5 -> foreshortened normal width = 5.0 px!

        img = _boxcar_blurred_edge(
            h, w, motion_angle_rad=motion_angle, edge_normal_angle_rad=edge_normal, blur_length_px=true_L
        )
        # Same-input negative control: naive edge-normal transect suffers cos(60°)=0.5 foreshortening!
        xx, yy = _make_grid_xy(1, 41)
        s = xx[0] - 20.0
        nx, ny = math.cos(edge_normal), math.sin(edge_normal)
        cx, cy = (w - 1) * 0.5, (h - 1) * 0.5
        sample_x = (cx + s * nx) / (w - 1) * 2.0 - 1.0
        sample_y = (cy + s * ny) / (h - 1) * 2.0 - 1.0
        grid = torch.stack([sample_x, sample_y], dim=-1).view(1, 1, -1, 2)
        normal_prof = F.grid_sample(img.view(1, 1, h, w), grid, mode="bilinear", align_corners=True).view(-1)
        naive_normal_width = _naive_boxcar_width_from_1d_profile(normal_prof)
        self.assertAlmostEqual(naive_normal_width, 5.0, delta=1.5)
        self.assertGreater(abs(naive_normal_width - true_L), 3.0)

        # estimate_shutter_and_blur_length must recover the TRUE motion-direction blur (~10 px), NOT 5 px!
        est = estimate_shutter_and_blur_length(img, (speed, 0.0), sc=0.5, dt_frames=1.0)
        self.assertTrue(est.valid, est.abstain_reason)
        self.assertAlmostEqual(est.blur_length_px, true_L, delta=2.0)
        self.assertAlmostEqual(est.shutter_tau, tau, delta=0.12)
        del yy

    def test_static_sub_min_speed_flat_and_parallel_edge_abstain(self) -> None:
        h, w = 64, 64
        edge = _boxcar_blurred_edge(h, w, motion_angle_rad=0.0, edge_normal_angle_rad=0.0, blur_length_px=6.0)
        flat = torch.full((h, w), 100.0, dtype=torch.float32, device=CPU)

        abstain_cases = [
            ("static", edge, (0.0, 0.0), 1.0),
            ("sub_min_speed", edge, (0.5, 0.0), 1.0),
            ("flat_scene", flat, (12.0, 0.0), 1.0),
            (
                "edge_parallel_to_motion",
                _boxcar_blurred_edge(
                    h, w, motion_angle_rad=0.0, edge_normal_angle_rad=math.pi / 2.0, blur_length_px=8.0
                ),
                (12.0, 0.0),
                1.0,
            ),
        ]
        for label, img, motion, min_spd in abstain_cases:
            with self.subTest(case=label):
                est = estimate_shutter_and_blur_length(img, motion, sc=0.5, min_speed_px=min_spd)
                self.assertFalse(est.valid, f"Case '{label}' failed to abstain")
                self.assertTrue(
                    isinstance(est.abstain_reason, str) and len(est.abstain_reason.strip()) > 0,
                    f"Case '{label}' missing explicit abstain_reason",
                )
                self.assertEqual(est.sample_count, 0)

    def test_deconvolve_blob_blur_moments_exact_and_sheppard_neg_control(self) -> None:
        # Per FastObjectResidualRef.cpp:1771,2063-2064, input (mxx, myy) are discrete pixel-center moments
        # Var_discrete = Var_continuous - p^2/12, so Steiner/Sheppard correction ADDS +p^2/12 to recover Var_continuous.
        cases = [
            (2.0, 6.0, 0.0, 1.0),
            (3.5, 10.0, math.pi / 6.0, 1.0),
            (5.0, 12.0, math.pi / 4.0, 0.5),
            (2.5, 8.0, math.pi / 2.0, 1.0),
            (1.5, 5.0, 2.0 * math.pi / 3.0, 1.0),
            (4.0, 0.0, 0.3, 1.0),   # pure isotropic disc
            (0.0, 9.0, 0.7, 0.0),   # pure 1D blur, zero pitch
        ]
        for r_true, l_true, theta_true, pitch in cases:
            with self.subTest(r=r_true, L=l_true, theta=theta_true, pitch=pitch):
                var_disc = (r_true * r_true) / 4.0
                var_blur = (l_true * l_true) / 12.0
                var_pix = (pitch * pitch) / 12.0
                lam_max = var_disc + var_blur - var_pix
                lam_min = var_disc - var_pix
                c, s = math.cos(theta_true), math.sin(theta_true)
                mxx = lam_max * c * c + lam_min * s * s
                myy = lam_max * s * s + lam_min * c * c
                mxy = (lam_max - lam_min) * s * c

                r_est, l_est, ang_est = deconvolve_blob_blur_moments(mxx, myy, mxy, sample_pitch_px=pitch)
                self.assertAlmostEqual(r_est, r_true, places=5)
                self.assertAlmostEqual(l_est, l_true, places=5)
                if l_true > 0.0:
                    # Angle is axis-symmetric modulo pi.
                    self.assertLess(abs(math.sin(ang_est - theta_true)), 1e-5)

        # Negative control: omitting Steiner/Sheppard (+p^2/12) on discrete pixel-center moments UNDERESTIMATES radius!
        r_small, l_small, pitch = 0.8, 4.0, 1.0
        lam_min = r_small * r_small / 4.0 - pitch * pitch / 12.0
        lam_max = lam_min + l_small * l_small / 12.0
        r_with, l_with, _ = deconvolve_blob_blur_moments(lam_max, lam_min, 0.0, sample_pitch_px=1.0)
        r_without, _, _ = deconvolve_blob_blur_moments(lam_max, lam_min, 0.0, sample_pitch_px=0.0)
        self.assertAlmostEqual(r_with, r_small, places=5)
        self.assertAlmostEqual(l_with, l_small, places=5)
        self.assertLess(r_without, r_small - 0.2, "Negative control failed: Sheppard omission did not shrink r")

        # Degenerate strongly negative corrected variance clamps cleanly to 0.0 with finite outputs.
        r_deg, l_deg, ang_deg = deconvolve_blob_blur_moments(-0.5, -0.5, 0.0, sample_pitch_px=1.0)
        self.assertEqual(r_deg, 0.0)
        self.assertEqual(l_deg, 0.0)
        self.assertTrue(math.isfinite(ang_deg))

    def test_dt_frames_scaling_3ch_nonfinite_and_metadata(self) -> None:
        h, w = 96, 96
        img = _boxcar_blurred_edge(h, w, motion_angle_rad=0.0, edge_normal_angle_rad=0.0, blur_length_px=8.0)

        est_dt1 = estimate_shutter_and_blur_length(img, (8.0, 0.0), sc=0.5, dt_frames=1.0)
        est_dt2 = estimate_shutter_and_blur_length(img, (8.0, 0.0), sc=0.5, dt_frames=2.0)
        self.assertTrue(est_dt1.valid and est_dt2.valid)
        self.assertAlmostEqual(est_dt2.shutter_tau, 0.5 * est_dt1.shutter_tau, delta=0.1)

        # (3, H, W) matches (H, W).
        est_rgb = estimate_shutter_and_blur_length(
            img.unsqueeze(0).repeat(3, 1, 1), (8.0, 0.0), sc=0.5, dt_frames=1.0
        )
        self.assertTrue(est_rgb.valid)
        self.assertAlmostEqual(est_rgb.blur_length_px, est_dt1.blur_length_px, delta=0.1)

        # Non-finite pixel away from edge does not yield NaN estimates.
        img_nan = img.clone()
        img_nan[2, 2] = float("nan")
        est_nan = estimate_shutter_and_blur_length(img_nan, (8.0, 0.0), sc=0.5, dt_frames=1.0)
        self.assertTrue(est_nan.valid)
        self.assertTrue(math.isfinite(est_nan.shutter_tau) and math.isfinite(est_nan.blur_length_px))

        # Metadata consistency.
        self.assertEqual(est_dt1.card_form, SHUTTER_BLUR_CANDIDATE_META.card_form)
        self.assertEqual(est_dt1.card_ms_est, SHUTTER_BLUR_CANDIDATE_META.card_ms_est)
        self.assertEqual(est_dt1.card_ms_basis, SHUTTER_BLUR_CANDIDATE_META.card_ms_basis)


if __name__ == "__main__":
    unittest.main()
