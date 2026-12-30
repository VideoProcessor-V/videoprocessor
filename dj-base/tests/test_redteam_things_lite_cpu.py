"""Adversarial Cross-Model Red-Team CPU Test Suite for `stations/things_lite.py`.

Blind test suite written strictly against:
  - `things_lite_contract.md` (extracted public API contract)
  - `2026-12-29_gemini-things-lite.md` (Rev 2 + Entry #25)
  - `CLAUDE-CHANGES.md` (#24, #25)
  - `contracts.py` and `ops.py`

Pure CPU only (`CUDA_VISIBLE_DEVICES=-1`), deterministic seeds, compact synthetic
grids, and mandatory same-input negative controls (Rule 3) for every protection,
separation, abstention, and quality invariant.
"""
from __future__ import annotations

import os

# Must precede `import torch` to force pure-CPU execution.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

import inspect
import math
import sys
import unittest
from typing import Any, Dict, Optional, Tuple

import torch
import torch.nn.functional as Fn

DJ_BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE not in sys.path:
    sys.path.insert(0, DJ_BASE)

import contracts
import ops
from stations import things_lite as tl


# ==============================================================================
# Naive / Unprotected Negative-Control Helpers (Rule 3)
# ==============================================================================
def _naive_3x3_majority(labels: torch.Tensor) -> torch.Tensor:
    """Naive binary/multi-label 3x3 majority filter (proves thin-line destruction)."""
    H, W = labels.shape
    padded = Fn.pad(labels[None, None].float(), (1, 1, 1, 1), mode="replicate")[0, 0].long()
    out = labels.clone()
    uniq = torch.unique(labels)
    best_cnt = torch.full((H, W), -1, dtype=torch.long, device=labels.device)
    best_lab = labels.clone()
    for val in uniq.tolist():
        cnt = torch.zeros((H, W), dtype=torch.long, device=labels.device)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                cnt = cnt + (padded[1 + dy : 1 + dy + H, 1 + dx : 1 + dx + W] == val).long()
        take = cnt > best_cnt
        best_cnt = torch.where(take, cnt, best_cnt)
        best_lab = torch.where(take, torch.full_like(best_lab, int(val)), best_lab)
    out = best_lab
    return out


def _naive_smooth_ignore_id(v_cell: torch.Tensor, k: int = 5) -> torch.Tensor:
    """Naive isotropic box smooth that ignores thing_id and scene=0 masking."""
    pad = k // 2
    return Fn.avg_pool2d(Fn.pad(v_cell[None], (pad, pad, pad, pad), mode="replicate"), k, 1)[0]


def _naive_rigid_mean(v_cell: torch.Tensor, thing_id: torch.Tensor) -> torch.Tensor:
    """Naive single constant vector per thing_id (proves non-rigid gradient failure)."""
    out = v_cell.clone()
    for tid in torch.unique(thing_id).tolist():
        if tid <= 0:
            continue
        m = thing_id == tid
        if m.any():
            mean_v = v_cell[:, m].mean(dim=1, keepdim=True)
            out[:, m] = mean_v
    return out


def _naive_min_error_argmin(err_stack: torch.Tensor, cand_labels: torch.Tensor) -> torch.Tensor:
    """Naive argmin with NO unseen-everywhere noise guard."""
    idx = err_stack.argmin(dim=0)
    return cand_labels.gather(0, idx[None])[0]


def _make_bar_mask(H: int, W: int, width: int, angle_deg: int) -> torch.Tensor:
    """Create a synthetic binary mask containing a bar of `width` px at 0/45/90/135 deg."""
    yy, xx = torch.meshgrid(
        torch.arange(H, dtype=torch.int64),
        torch.arange(W, dtype=torch.int64),
        indexing="ij",
    )
    cy, cx = H // 2, W // 2
    half_len = min(H, W) // 3
    if angle_deg == 0:
        r0 = cy - width // 2
        return (yy >= r0) & (yy < r0 + width) & (xx >= cx - half_len) & (xx <= cx + half_len)
    if angle_deg == 90:
        c0 = cx - width // 2
        return (xx >= c0) & (xx < c0 + width) & (yy >= cy - half_len) & (yy <= cy + half_len)
    if angle_deg == 45:
        d = (yy - cy) + (xx - cx)
        span = (yy - cy) - (xx - cx)
        d0 = -(width // 2)
        return (d >= d0) & (d < d0 + width) & (span.abs() <= 2 * half_len)
    if angle_deg == 135:
        d = (yy - cy) - (xx - cx)
        span = (yy - cy) + (xx - cx)
        d0 = -(width // 2)
        return (d >= d0) & (d < d0 + width) & (span.abs() <= 2 * half_len)
    raise ValueError(f"Unsupported angle_deg: {angle_deg}")


def _make_textured_bg(H4: int, W4: int, seed: int = 123, base: float = 200.0, amp: float = 80.0) -> torch.Tensor:
    """Generate a deterministic, non-repeating textured 10-bit background luma image."""
    g = torch.Generator(device="cpu").manual_seed(seed)
    noise = torch.rand((H4, W4), generator=g, dtype=torch.float32) * amp
    yy, xx = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )
    wave = 35.0 * torch.sin(xx * 0.37) * torch.cos(yy * 0.41) + 25.0 * torch.sin((xx + yy) * 0.23)
    return (base + noise + wave).clamp(64.0, 940.0)


def _warp_full(Y: torch.Tensor, dx_full: float, dy_full: float) -> torch.Tensor:
    """Shift a 2D tensor by integer full-pixel offsets (sample dst[y, x] = src[y - dy, x - dx])."""
    H, W = Y.shape
    ix = (torch.arange(W) - int(round(dx_full))).clamp(0, W - 1)
    iy = (torch.arange(H) - int(round(dy_full))).clamp(0, H - 1)
    return Y[iy[:, None], ix[None, :]].clone()


def _make_moving_bar_triplet(
    H4: int,
    W4: int,
    width: int,
    angle_deg: int,
    dx_half: float,
    dy_half: float,
    seed: int = 42,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Build (K4, Y4, J4, bar_mask4, bar_texture) with a bright textured moving bar over textured scene.

    Frame k has bar at `bar_mask4`.
    Frame k+1 (J4) has bar shifted by (+2*dx_half, +2*dy_half) full-px.
    Frame k-1 (K4) has bar shifted by (-2*dx_half, -2*dy_half) full-px.
    Background is stationary (wa=wb=0).
    """
    bg = _make_textured_bg(H4, W4, seed=seed, base=180.0, amp=60.0)
    bar_tex = _make_textured_bg(H4, W4, seed=seed + 100, base=780.0, amp=80.0)
    mask_k = _make_bar_mask(H4, W4, width=width, angle_deg=angle_deg)
    dx4, dy4 = int(round(2.0 * dx_half)), int(round(2.0 * dy_half))
    mask_j = _warp_full(mask_k.float(), dx4, dy4) > 0.5
    mask_km = _warp_full(mask_k.float(), -dx4, -dy4) > 0.5
    tex_j = _warp_full(bar_tex, dx4, dy4)
    tex_km = _warp_full(bar_tex, -dx4, -dy4)

    Y4 = torch.where(mask_k, bar_tex, bg)
    J4 = torch.where(mask_j, tex_j, bg)
    K4 = torch.where(mask_km, tex_km, bg)
    return K4, Y4, J4, mask_k, bar_tex


class _MockFrameSource:
    """Minimal FrameSource matching `contracts.FrameSource` for station 3+4 integration tests."""

    def __init__(
        self,
        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]],
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        trust_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        cam_pairs: Optional[Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]] = None,
    ) -> None:
        self._frames = frames
        self._raw = raw_pairs
        self._trust = trust_pairs or {}
        self._cam = cam_pairs or {}
        self.lo = min(frames.keys())
        self.hi = max(frames.keys())
        self.source_id = "synthetic_redteam"

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._frames[i]

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        return self._raw.get(k)

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        return self._trust.get(k)

    def camera_pair(
        self, k: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        return self._cam.get(k)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        return None

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        return None

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return None


# ==============================================================================
# 1. Entry #25 #1 — Thin-Line Survival & Zero Majority Passes
# ==============================================================================
class TestThinLineSurvivalEntry25(unittest.TestCase):
    def test_isolated_cleanup_preserves_1_to_4px_bars_all_axes_with_negative_control(self) -> None:
        H, W = 32, 32
        for width in (1, 2, 3, 4):
            for angle in (0, 45, 90, 135):
                with self.subTest(width=width, angle=angle):
                    mask = _make_bar_mask(H, W, width=width, angle_deg=angle)
                    self.assertGreaterEqual(int(mask.sum().item()), 10)
                    labels = mask.long()
                    cleaned, removed = tl.isolated_pixel_cleanup(labels)
                    self.assertEqual(removed, 0, f"Removed {removed} pixels from {width}px@{angle}deg bar")
                    self.assertTrue(
                        torch.equal(cleaned, labels),
                        f"{width}px@{angle}deg bar altered by isolated_pixel_cleanup",
                    )
                    self.assertFalse((cleaned == tl.ISOLATED_SENTINEL).any().item())

                    # Negative control: naive 3x3 majority damages 1-px and 2-px bars.
                    if width in (1, 2):
                        maj = _naive_3x3_majority(labels)
                        survived_frac = float(((maj == 1) & mask).sum().item()) / float(mask.sum().item())
                        if width == 1:
                            self.assertLess(
                                survived_frac,
                                0.5,
                                f"Negative control failed: 3x3 majority did not wipe 1px@{angle}deg bar (survived={survived_frac:.3f})",
                            )
                        else:
                            damaged_px = int((mask & (maj != 1)).sum().item())
                            self.assertGreaterEqual(
                                damaged_px,
                                2,
                                f"Negative control failed: 3x3 majority did not damage 2px@{angle}deg bar (damaged={damaged_px})",
                            )

    def test_isolated_cleanup_preserves_l_corner_and_whip_staircase(self) -> None:
        H, W = 32, 32
        labels = torch.zeros((H, W), dtype=torch.int64)
        # 1-px L-corner with arm length >= 2 (arm length 10), disjoint from staircase rows 4..13.
        labels[16, 8:18] = 1
        labels[16:26, 8] = 1
        # 1-px shallow-slope whip staircase (~26.6 deg, 2-right 1-down).
        r, c = 4, 2
        while r < 14 and c < 28:
            labels[r, c] = 2
            if c + 1 < 28:
                labels[r, c + 1] = 2
            r += 1
            c += 2
        cleaned, removed = tl.isolated_pixel_cleanup(labels)
        self.assertEqual(removed, 0)
        self.assertTrue(torch.equal(cleaned, labels))

        # Negative control: 3x3 majority erases 100% of the original 1-px L-corner and whip pixels.
        maj = _naive_3x3_majority(labels)
        self.assertEqual(int(((maj == 1) & (labels == 1)).sum().item()), 0)
        self.assertEqual(int((maj == 2).sum().item()), 0)

    def test_isolated_cleanup_removes_speckles_pairs_and_1step_l_blobs(self) -> None:
        H, W = 24, 24
        labels = torch.zeros((H, W), dtype=torch.int64)
        # Isolated 1-px speckle (label 1)
        labels[3, 3] = 1
        # Isolated 2-px horizontal pair (label 2)
        labels[3, 10] = 2
        labels[3, 11] = 2
        # Isolated 2-px diagonal pair (label 3)
        labels[10, 4] = 3
        labels[11, 5] = 3
        # Isolated 3-px 1-step L-blob (label 4)
        labels[15, 12] = 4
        labels[15, 13] = 4
        labels[16, 12] = 4
        # Keep a valid 1-px 5-pixel horizontal line (label 5) in the same image!
        labels[20, 5:10] = 5

        cleaned, removed = tl.isolated_pixel_cleanup(labels)
        self.assertFalse((cleaned == tl.ISOLATED_SENTINEL).any().item())
        self.assertEqual(int((cleaned == 1).sum().item()), 0, "1-px speckle must be removed")
        self.assertEqual(int((cleaned == 2).sum().item()), 0, "2-px horizontal pair must be removed")
        self.assertEqual(int((cleaned == 3).sum().item()), 0, "2-px diagonal pair must be removed")
        self.assertEqual(int((cleaned == 4).sum().item()), 0, "3-px 1-step L-blob must be removed")
        self.assertEqual(int((cleaned == 5).sum().item()), 5, "Valid 1-px line must survive completely")
        self.assertGreaterEqual(removed, 8)

    def test_isolated_cleanup_respects_active_mask(self) -> None:
        H, W = 16, 16
        labels = torch.zeros((H, W), dtype=torch.int64)
        labels[2, 2] = 1  # outside active_mask -> MUST NOT be touched
        labels[10, 10] = 2  # inside active_mask -> MUST be removed
        active = torch.zeros((H, W), dtype=torch.bool)
        active[8:13, 8:13] = True
        cleaned, removed = tl.isolated_pixel_cleanup(labels, active_mask=active)
        self.assertEqual(int(cleaned[2, 2].item()), 1)
        self.assertEqual(int(cleaned[10, 10].item()), 0)
        self.assertEqual(removed, 1)

    def test_step4_outline_refinement_preserves_1_to_4px_moving_bars(self) -> None:
        # Half-res 32x32 -> full-res 64x64 -> cells 8x8 -> tiles 4x4 (16 tiles total)
        H, W = 32, 32
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        sc = 6.0
        zero_bar = torch.zeros((H4, W4), dtype=torch.bool)

        cases = [
            (1, 0, 0.0, 4.0),
            (2, 0, 0.0, 4.0),
            (2, 45, 4.0, 4.0),   # strictly perpendicular to 45 deg bar
            (2, 90, 4.0, 0.0),
            (2, 135, 4.0, -4.0), # strictly perpendicular to 135 deg bar
            (3, 0, 0.0, 4.0),
            (3, 45, 4.0, 4.0),
            (3, 90, 4.0, 0.0),
            (4, 0, 0.0, 4.0),
            (4, 90, 4.0, 0.0),
        ]
        for width, angle, dx_h, dy_h in cases:
            with self.subTest(width=width, angle=angle):
                K4, Y4, J4, mask_k, _ = _make_moving_bar_triplet(
                    H4, W4, width=width, angle_deg=angle, dx_half=dx_h, dy_half=dy_h, seed=77 + width * 10 + angle
                )
                # Cell-level thing_id marks every 8x8 full-res cell overlapping the bar.
                bar_cell = Fn.max_pool2d(mask_k[None, None].float(), kernel_size=8, stride=8)[0, 0] > 0
                thing_id = bar_cell.long()
                is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
                ma_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
                mb_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
                ma_cell[0, bar_cell] = dx_h
                ma_cell[1, bar_cell] = dy_h
                mb_cell[0, bar_cell] = -dx_h
                mb_cell[1, bar_cell] = -dy_h
                wa_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
                wb_cell = torch.zeros((2, HC, WC), dtype=torch.float32)

                res = tl.step4_outline_refinement(
                    Y4=Y4,
                    UV_half=None,
                    J4=J4,
                    J_uv=None,
                    K4=K4,
                    K_uv=None,
                    thing_id=thing_id,
                    is_unsure=is_unsure,
                    ma_cell=ma_cell,
                    mb_cell=mb_cell,
                    wa_cell=wa_cell,
                    wb_cell=wb_cell,
                    sc=sc,
                    bar4=zero_bar,
                    bar4_next=zero_bar,
                    bar4_prev=zero_bar,
                    tile_pool_cap_frac=1.0,
                )
                self.assertEqual(res.tile_overflow_count, 0)
                pred_fg = res.label4 > 0
                recall = float((pred_fg & mask_k).sum().item()) / float(mask_k.sum().item())
                self.assertGreaterEqual(
                    recall,
                    0.99,
                    f"step4 lost thin bar {width}px@{angle}deg: recall={recall:.4f}",
                )
                self.assertFalse((res.unknown4 & mask_k).any().item())

                # Negative control: naive 3x3 majority applied to the exact same thin bar damages 1-px & 2-px bars.
                if width in (1, 2):
                    maj_fg = _naive_3x3_majority(mask_k.long()) > 0
                    if width == 1:
                        maj_recall = float((maj_fg & mask_k).sum().item()) / float(mask_k.sum().item())
                        self.assertLess(
                            maj_recall,
                            0.5,
                            f"Negative control failed for 1px@{angle}deg: majority recall={maj_recall:.4f}",
                        )
                    else:
                        damaged_px = int((mask_k & ~maj_fg).sum().item())
                        self.assertGreaterEqual(
                            damaged_px,
                            2,
                            f"Negative control failed for 2px@{angle}deg: majority damaged={damaged_px} px",
                        )


# ==============================================================================
# 2. Entry #25 #2 — Seen in NO Neighbour Frame (`unknown`, NEVER Bad Argmin)
# ==============================================================================
class TestUnseenEverywhereGuardEntry25(unittest.TestCase):
    def _build_occluded_patch_scene(self, rim_is_fg: bool) -> Dict[str, Any]:
        # Half-res 24x24 -> full-res 48x48 -> cells 6x6 -> tiles 3x3
        H, W = 24, 24
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        sc = 6.0  # UNSEEN threshold at scale=1.0 is 3.0 * 6.0 = 18.0
        zero_bar = torch.zeros((H4, W4), dtype=torch.bool)

        # Rim background or foreground intensity, matched cleanly in BOTH J4 and K4.
        bg_val = 200.0
        fg_val = 200.0 if not rim_is_fg else 500.0
        # Distinct bright occluded white-post patch inside frame k ONLY.
        post_val = 900.0

        Y4 = torch.full((H4, W4), bg_val, dtype=torch.float32)
        J4 = torch.full((H4, W4), bg_val, dtype=torch.float32)
        K4 = torch.full((H4, W4), bg_val, dtype=torch.float32)

        # Make a candidate region with a distinct matched intensity so J4/K4 have
        # error(fg) = 400 (smaller!) and error(scene) = 700 (larger!) on the post,
        # while BOTH are >> 3.0 * sc = 18.0!
        post_mask = torch.zeros((H4, W4), dtype=torch.bool)
        post_mask[20:26, 20:26] = True
        Y4[post_mask] = post_val

        # Foreground candidate moves right by (+4, 0) half-px (+8 full-px).
        # Place intensity 500 at the shifted destination in BOTH J4 and K4 so fg error = |900-500| = 400
        # (strictly smaller than scene error = |900-200| = 700 -> naive argmin picks fg!).
        J4[20:26, 28:34] = 500.0
        K4[20:26, 12:18] = 500.0

        # Rim around post (for rim continuation check when rim_is_fg=True).
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        # Put thing_id=1 on cell (2, 3) so tiles around (20:26, 20:26) are active and have both 0 and 1 candidates.
        thing_id[2:4, 2:4] = 1
        if rim_is_fg:
            # Make rim pixels surrounding the post match foreground cleanly using distinct textured FG.
            bg_tex = _make_textured_bg(H4, W4, seed=101, base=180.0, amp=60.0)
            fg_tex = _make_textured_bg(H4, W4, seed=202, base=500.0, amp=60.0)
            rim = torch.zeros((H4, W4), dtype=torch.bool)
            rim[16:30, 16:30] = True
            rim[post_mask] = False
            # Rim-matching patch value (~fg base 500.0) so picture colour genuinely continues into fg rim,
            # while temporal match fails for BOTH scene (err=250) and fg (err=400), with scene strictly
            # smaller (250 < 400) so naive min-error wrongly picks scene (0) instead of fg (1)!
            post_fg_val = 500.0
            Y4 = torch.where(post_mask, torch.full_like(bg_tex, post_fg_val), torch.where(rim, fg_tex, bg_tex))
            J4 = torch.where(_warp_full(rim.float(), 8, 0) > 0.5, _warp_full(fg_tex, 8, 0), bg_tex)
            K4 = torch.where(_warp_full(rim.float(), -8, 0) > 0.5, _warp_full(fg_tex, -8, 0), bg_tex)
            # Force scene error on post to be strictly smaller than fg error (250 < 400), both >> 18.0!
            J4[post_mask] = 750.0
            K4[post_mask] = 750.0
            J4[_warp_full(post_mask.float(), 8, 0) > 0.5] = 100.0
            K4[_warp_full(post_mask.float(), -8, 0) > 0.5] = 100.0
        else:
            # Rim is pure scene (200.0 everywhere outside post); force thing_id=1 on the post cell
            # and a neighbor cell so fg is a candidate AND has smaller error (400 < 700).
            thing_id[:, :] = 0
            thing_id[2:4, 2:4] = 1  # covers [16:32, 16:32]
            Y4[post_mask] = post_val
            # Put matched scene pixels around the post at 200.0 so rim continuation resolves to scene (0).
            J4[16:32, 16:32] = 200.0
            K4[16:32, 16:32] = 200.0
            # At shifted FG coords in J4/K4, set 500.0 so fg error = 400 < scene error = 700 (both > 18!).
            J4[20:26, 28:34] = 500.0
            K4[20:26, 12:18] = 500.0
            # Note: rim pixels of thing_id=1 cell (e.g. [16:20, 16:32]) have Y4=200, J4_scene=200 (err=0),
            # J4_fg=200 (err=0) outside shifted post -> give scene a slight texture so fg doesn't match rim!
            tex = _make_textured_bg(H4, W4, seed=99, base=200.0, amp=80.0)
            Y4 = torch.where(post_mask, torch.full_like(Y4, post_val), tex)
            J4 = torch.where(_warp_full(post_mask.float(), 8, 0) > 0.5, torch.full_like(J4, 500.0), tex)
            K4 = torch.where(_warp_full(post_mask.float(), -8, 0) > 0.5, torch.full_like(K4, 500.0), tex)

        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        ma_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        mb_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        ma_cell[0, thing_id == 1] = 4.0
        mb_cell[0, thing_id == 1] = -4.0
        wa_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        wb_cell = torch.zeros((2, HC, WC), dtype=torch.float32)

        return dict(
            Y4=Y4,
            J4=J4,
            K4=K4,
            thing_id=thing_id,
            is_unsure=is_unsure,
            ma_cell=ma_cell,
            mb_cell=mb_cell,
            wa_cell=wa_cell,
            wb_cell=wb_cell,
            sc=sc,
            bar4=zero_bar,
            post_mask=post_mask,
            err_scene=torch.full((H4, W4), 250.0 if rim_is_fg else 700.0),
            err_fg=torch.full((H4, W4), 400.0 if rim_is_fg else 400.0),
        )

    def test_unseen_white_post_marks_unknown_and_never_picks_least_bad_fg(self) -> None:
        s = self._build_occluded_patch_scene(rim_is_fg=False)
        res = tl.step4_outline_refinement(
            Y4=s["Y4"],
            UV_half=None,
            J4=s["J4"],
            J_uv=None,
            K4=s["K4"],
            K_uv=None,
            thing_id=s["thing_id"],
            is_unsure=s["is_unsure"],
            ma_cell=s["ma_cell"],
            mb_cell=s["mb_cell"],
            wa_cell=s["wa_cell"],
            wb_cell=s["wb_cell"],
            sc=s["sc"],
            bar4=s["bar4"],
            bar4_next=s["bar4"],
            bar4_prev=s["bar4"],
            tile_pool_cap_frac=1.0,
        )
        # Interior of occluded patch (avoiding 1-px outer boundary where 5x5 touches rim)
        interior = torch.zeros_like(s["post_mask"])
        interior[22:24, 22:24] = True
        self.assertTrue(
            res.unknown4[interior].all().item(),
            "Occluded white-post patch seen in NO neighbour must set unknown4=True",
        )
        self.assertGreater(res.unknown_pct, 0.0)
        self.assertTrue(
            (res.label4[interior] == 0).all().item(),
            "Unseen patch with scene rim must resolve to scene (0), not least-bad fg error",
        )

        # Negative control: naive min-error argmin picks bogus foreground label 1!
        err_stack = torch.stack([s["err_scene"], s["err_fg"]], dim=0)
        cand_labs = torch.stack(
            [torch.zeros_like(s["post_mask"].long()), torch.ones_like(s["post_mask"].long())],
            dim=0,
        )
        naive = _naive_min_error_argmin(err_stack, cand_labs)
        self.assertTrue(
            (naive[interior] == 1).all().item(),
            "Negative control failed: naive min-error argmin did not pick bogus fg candidate",
        )

    def test_unseen_patch_inside_fg_resolves_by_rim_continuation(self) -> None:
        s = self._build_occluded_patch_scene(rim_is_fg=True)
        res = tl.step4_outline_refinement(
            Y4=s["Y4"],
            UV_half=None,
            J4=s["J4"],
            J_uv=None,
            K4=s["K4"],
            K_uv=None,
            thing_id=s["thing_id"],
            is_unsure=s["is_unsure"],
            ma_cell=s["ma_cell"],
            mb_cell=s["mb_cell"],
            wa_cell=s["wa_cell"],
            wb_cell=s["wb_cell"],
            sc=s["sc"],
            bar4=s["bar4"],
            bar4_next=s["bar4"],
            bar4_prev=s["bar4"],
            tile_pool_cap_frac=1.0,
        )
        interior = torch.zeros_like(s["post_mask"])
        interior[22:24, 22:24] = True
        self.assertTrue(res.unknown4[interior].all().item())
        self.assertTrue(
            (res.label4[interior] == 1).all().item(),
            "Unseen patch surrounded by matched foreground rim must continue as foreground (1)",
        )
        # Negative control: naive min-error argmin picks wrong scene candidate (0).
        err_stack = torch.stack([s["err_scene"], s["err_fg"]], dim=0)
        cand_labs = torch.stack(
            [torch.zeros_like(s["post_mask"].long()), torch.ones_like(s["post_mask"].long())],
            dim=0,
        )
        naive = _naive_min_error_argmin(err_stack, cand_labs)
        self.assertTrue((naive[interior] == 0).all().item())

    def test_unseen_threshold_scale_monotonic(self) -> None:
        # Error = 30.0 with sc = 10.0 -> 3.0 * sc * 0.7 = 21 < 30 < 39 = 3.0 * sc * 1.3.
        H, W = 16, 16
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        sc = 10.0
        zero_bar = torch.zeros((H4, W4), dtype=torch.bool)
        Y4 = torch.full((H4, W4), 500.0, dtype=torch.float32)
        J4 = torch.full((H4, W4), 470.0, dtype=torch.float32)  # exact diff = 30.0
        K4 = torch.full((H4, W4), 470.0, dtype=torch.float32)
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[1:3, 1:3] = 1
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        z = torch.zeros((2, HC, WC), dtype=torch.float32)

        res_tight = tl.step4_outline_refinement(
            Y4, None, J4, None, K4, None, thing_id, is_unsure, z, z, z, z, sc,
            threshold_scale=0.7, bar4=zero_bar, bar4_next=zero_bar, bar4_prev=zero_bar, tile_pool_cap_frac=1.0,
        )
        res_loose = tl.step4_outline_refinement(
            Y4, None, J4, None, K4, None, thing_id, is_unsure, z, z, z, z, sc,
            threshold_scale=1.3, bar4=zero_bar, bar4_next=zero_bar, bar4_prev=zero_bar, tile_pool_cap_frac=1.0,
        )
        self.assertGreater(int(res_tight.unknown4.sum().item()), 0)
        self.assertEqual(int(res_loose.unknown4.sum().item()), 0)

    def test_step4_missing_neighbours_no_crash_and_no_nan(self) -> None:
        H, W = 16, 16
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        Y4 = _make_textured_bg(H4, W4, seed=11)
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[1:3, 1:3] = 1
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        z = torch.zeros((2, HC, WC), dtype=torch.float32)
        res = tl.step4_outline_refinement(
            Y4, None, None, None, None, None, thing_id, is_unsure, z, z, z, z, 6.0, tile_pool_cap_frac=1.0
        )
        self.assertEqual(res.label4.shape, (H4, W4))
        self.assertEqual(res.unknown4.shape, (H4, W4))
        self.assertFalse((res.label4 == tl.ISOLATED_SENTINEL).any().item())


# ==============================================================================
# 3. Step 1 — Thing vs Scene Exact Boundary, Hysteresis, Trust & Regional Median
# ==============================================================================
class TestStep1ThingVsScene(unittest.TestCase):
    def test_exact_thresholds_hysteresis_trust_and_nonfinite(self) -> None:
        # 1x9 row of cells; v_cam = (50, 0) -> depth_step = 0.04 * 50 = 2.0
        # Exact dyadic boundary test with e_c = 2.0 -> thresh = 4.0, scene cutoff = 0.75 * 4.0 = 3.0 (exact in float32!)
        v_cam = torch.zeros((2, 1, 9), dtype=torch.float32)
        v_cam[0] = 50.0
        v_c = v_cam.clone()
        diffs = [2.95, 3.00, 3.05, 4.00, 4.05, 20.0, 0.0, float("nan"), float("inf")]
        for i, d in enumerate(diffs):
            v_c[0, 0, i] = 50.0 + d
        trust = torch.ones((1, 9), dtype=torch.float32)
        trust[0, 5] = 0.49  # huge diff, low trust -> unsure
        trust[0, 6] = 0.49  # zero diff, low trust -> unsure

        res = tl.step1_thing_vs_scene(v_c, v_cam, e_c=2.0, trust=trust, threshold_scale=1.0)
        self.assertFalse(res.used_regional_median)

        # Partition invariant: mutually exclusive and exhaustive
        union = res.is_thing | res.is_scene | res.is_unsure
        self.assertTrue(union.all().item())
        self.assertFalse((res.is_thing & res.is_scene).any().item())
        self.assertFalse((res.is_thing & res.is_unsure).any().item())
        self.assertFalse((res.is_scene & res.is_unsure).any().item())

        # Exact expected classifications
        self.assertTrue(res.is_scene[0, 0].item())
        self.assertTrue(res.is_scene[0, 1].item())   # <= 3.00 exact dyadic boundary
        self.assertTrue(res.is_unsure[0, 2].item())  # hysteresis band
        self.assertTrue(res.is_unsure[0, 3].item())  # exact 4.00 is NOT > 4.00
        self.assertTrue(res.is_thing[0, 4].item())   # > 4.00
        self.assertTrue(res.is_unsure[0, 5].item())  # trust < 0.5
        self.assertTrue(res.is_unsure[0, 6].item())  # trust < 0.5
        self.assertTrue(res.is_unsure[0, 7].item())  # NaN
        self.assertTrue(res.is_unsure[0, 8].item())  # Inf

        # Also verify default e_c=None uses 2.2 -> thresh=4.2, scene cutoff=3.15
        v_def = v_cam[:, :, :4].clone()
        for i, d in enumerate([3.10, 3.20, 4.15, 4.25]):
            v_def[0, 0, i] = 50.0 + d
        res_def = tl.step1_thing_vs_scene(v_def, v_cam[:, :, :4], e_c=None, trust=torch.ones((1, 4)))
        self.assertTrue(res_def.is_scene[0, 0].item())
        self.assertTrue(res_def.is_unsure[0, 1].item())
        self.assertTrue(res_def.is_unsure[0, 2].item())
        self.assertTrue(res_def.is_thing[0, 3].item())

        # Negative control: ignoring depth allowance (fixed threshold 2.0) misclassifies 3.00 and 3.05 as Thing!
        naive_diff = (v_c - v_cam).norm(dim=0)
        naive_thing = naive_diff > 2.0
        self.assertTrue(naive_thing[0, 1].item())
        self.assertTrue(naive_thing[0, 2].item())
        self.assertTrue(naive_thing[0, 5].item())  # ignoring trust also leaks noise

    def test_no_camera_engages_9x9_regional_median_robust_to_outliers(self) -> None:
        HC, WC = 13, 13
        v_c = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_c[0] = 2.0  # true uniform background drift
        # Inject a 3x3 moving object (9/81 cells) with huge velocity (50, 0).
        v_c[0, 5:8, 5:8] = 50.0
        trust = torch.ones((HC, WC), dtype=torch.float32)

        res = tl.step1_thing_vs_scene(v_c, v_cam=None, e_c=None, trust=trust, threshold_scale=1.0)
        self.assertTrue(res.used_regional_median)
        # Regional median at center MUST stay at ~2.0, NOT pulled up by the 3x3 moving thing!
        self.assertAlmostEqual(float(res.v_cam[0, 6, 6].item()), 2.0, places=3)
        self.assertTrue(res.is_thing[5:8, 5:8].all().item())
        self.assertTrue(res.is_scene[0:4, 0:4].all().item())

        # Negative control: naive 9x9 MEAN is pulled strongly to ~7.33 and breaks scene/thing cutoff!
        naive_mean = Fn.avg_pool2d(Fn.pad(v_c[None], (4, 4, 4, 4), mode="replicate"), 9, 1)[0]
        self.assertGreater(float(naive_mean[0, 6, 6].item()), 6.0)

    def test_threshold_scale_monotonic_sweep(self) -> None:
        # Linear ramp of motion differences from 0.0 to 10.0
        diffs = torch.linspace(0.0, 10.0, 51)
        v_c = torch.zeros((2, 1, 51), dtype=torch.float32)
        v_c[0, 0] = diffs
        v_cam = torch.zeros_like(v_c)
        trust = torch.ones((1, 51), dtype=torch.float32)

        r07 = tl.step1_thing_vs_scene(v_c, v_cam, None, trust, threshold_scale=0.7)
        r10 = tl.step1_thing_vs_scene(v_c, v_cam, None, trust, threshold_scale=1.0)
        r13 = tl.step1_thing_vs_scene(v_c, v_cam, None, trust, threshold_scale=1.3)

        t07, t10, t13 = int(r07.is_thing.sum()), int(r10.is_thing.sum()), int(r13.is_thing.sum())
        s07, s10, s13 = int(r07.is_scene.sum()), int(r10.is_scene.sum()), int(r13.is_scene.sum())
        self.assertGreater(t07, t10)
        self.assertGreater(t10, t13)
        self.assertLess(s07, s10)
        self.assertLess(s10, s13)

    def test_bar_cell_excluded_from_thing(self) -> None:
        v_c = torch.full((2, 4, 4), 20.0, dtype=torch.float32)
        v_cam = torch.zeros_like(v_c)
        trust = torch.ones((4, 4), dtype=torch.float32)
        bar = torch.zeros((4, 4), dtype=torch.bool)
        bar[0, :] = True
        res = tl.step1_thing_vs_scene(v_c, v_cam, None, trust, bar_cell=bar)
        self.assertFalse(res.is_thing[0, :].any().item())
        self.assertTrue(res.is_thing[1:, :].all().item())


# ==============================================================================
# 4. Step 2 — Connected Things (`R=12`) & Entry #25 #3 Chaining-Drift Reporting
# ==============================================================================
class TestStep2ConnectedThingsAndDrift(unittest.TestCase):
    def test_exact_link_threshold_uses_min_speed_and_4_connectivity(self) -> None:
        # Pair 1: v_i=(50,0), v_j=(54.15,0) -> min=50 -> lim=4.20 -> LINK
        # Pair 2: v_i=(50,0), v_j=(54.30,0) -> min=50 -> lim=4.20 -> SPLIT (buggy max gives lim=4.372!)
        v_c = torch.zeros((2, 5, 5), dtype=torch.float32)
        mask = torch.zeros((5, 5), dtype=torch.bool)

        # Pair 1 (row 0, cols 0-1)
        v_c[0, 0, 0], v_c[0, 0, 1] = 50.0, 54.15
        mask[0, 0] = mask[0, 1] = True

        # Pair 2 (row 2, cols 0-1)
        v_c[0, 2, 0], v_c[0, 2, 1] = 50.0, 54.30
        mask[2, 0] = mask[2, 1] = True

        # Diagonal-only pair (row 4 col 2 and row 3 col 3) with identical velocity -> MUST SPLIT (4-connected only!)
        v_c[0, 4, 2] = v_c[0, 3, 3] = 10.0
        mask[4, 2] = mask[3, 3] = True

        res = tl.step2_connected_things(v_c, mask, threshold_scale=1.0)
        self.assertEqual(res.rounds, tl.CONNECT_ROUNDS)
        self.assertEqual(int(res.thing_id[~mask].abs().sum().item()), 0)
        self.assertTrue((res.thing_id[mask] > 0).all().item())
        self.assertEqual(int(res.thing_id[0, 0]), int(res.thing_id[0, 1]), "Pair within min-speed limit must link")
        self.assertNotEqual(int(res.thing_id[2, 0]), int(res.thing_id[2, 1]), "Pair above min-speed limit must split")
        self.assertNotEqual(int(res.thing_id[4, 2]), int(res.thing_id[3, 3]), "Diagonal-only cells must NOT link")
        self.assertEqual(res.num_pieces, 5)

        # Negative control: using max() instead of min() wrongly links Pair 2.
        vi, vj = v_c[:, 2, 0], v_c[:, 2, 1]
        buggy_max_link = float((vi - vj).norm().item()) <= 2.2 + 0.04 * max(float(vi.norm().item()), float(vj.norm().item()))
        self.assertTrue(buggy_max_link)

    def test_chaining_drift_reporting_and_scale_sweep(self) -> None:
        # Build a slow wall (v=3.0) bridged to a fast arm (v=15.6) via gentle ramp step = 1.8.
        # At scale=0.7: lim near 3.0 is (2.2 + 0.12)*0.7 = 1.624 < 1.8 -> SPLITS!
        # At scale=1.0: lim near 3.0 is (2.2 + 0.12)*1.0 = 2.32  > 1.8 -> CHAINS!
        # At scale=1.3: lim near 3.0 is (2.2 + 0.12)*1.3 = 3.016 > 1.8 -> CHAINS!
        ramp = [3.0 + 1.8 * i for i in range(8)]  # 3.0 .. 15.6
        HC, WC = 4, 8
        v_c = torch.zeros((2, HC, WC), dtype=torch.float32)
        mask = torch.zeros((HC, WC), dtype=torch.bool)
        for col, vx in enumerate(ramp):
            v_c[0, 1:3, col] = vx
            mask[1:3, col] = True

        r07 = tl.step2_connected_things(v_c, mask, threshold_scale=0.7)
        r10 = tl.step2_connected_things(v_c, mask, threshold_scale=1.0)
        r13 = tl.step2_connected_things(v_c, mask, threshold_scale=1.3)

        self.assertGreaterEqual(r07.num_pieces, r10.num_pieces)
        self.assertGreaterEqual(r10.num_pieces, r13.num_pieces)
        self.assertEqual(r10.num_pieces, 1, "At scale=1.0, ramp step 1.8 must chain into 1 piece")
        self.assertGreater(r07.num_pieces, 1, "At scale=0.7, ramp step 1.8 must split near slow end")

        top = r10.largest_pieces[0]
        self.assertEqual(top.cell_count, 16)
        self.assertEqual(top.pixel_area_half, 16 * 16)
        self.assertEqual(top.pixel_area_full, 16 * 64)
        self.assertAlmostEqual(top.area_pct, 50.0, places=3)
        self.assertAlmostEqual(top.vx_span, ramp[-1] - ramp[0], places=3)
        self.assertAlmostEqual(top.spread_max_min, ramp[-1] - ramp[0], places=3)
        self.assertLessEqual(top.spread_p95_p05, top.spread_max_min + 1e-5)

        # Negative control: uniform piece has zero spread (proves metric detects chaining drift).
        v_uni = torch.full_like(v_c, 0.0)
        v_uni[0, 1:3, :] = 3.0
        stats_uni = tl.compute_chaining_drift_stats(r10.thing_id, v_uni, top_k=5)
        self.assertAlmostEqual(stats_uni[0].spread_max_min, 0.0, places=4)
        self.assertGreater(top.spread_max_min, 10.0)

    def test_chaining_drift_top_k_ordering(self) -> None:
        HC, WC = 6, 6
        tid = torch.zeros((HC, WC), dtype=torch.int64)
        tid[0, 0:5] = 1   # 5 cells
        tid[2, 0:2] = 2   # 2 cells
        tid[4:6, 0:4] = 3 # 8 cells (largest)
        v_c = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_c[0, tid == 3] = 4.0
        stats = tl.compute_chaining_drift_stats(tid, v_c, top_k=2)
        self.assertEqual(len(stats), 2)
        self.assertEqual(stats[0].thing_id, 3)
        self.assertEqual(stats[0].cell_count, 8)
        self.assertEqual(stats[1].thing_id, 1)
        self.assertEqual(stats[1].cell_count, 5)


# ==============================================================================
# 5. Step 3 — Non-Rigid Thing Motion (`ma, mb`)
# ==============================================================================
class TestStep3NonRigidThingMotion(unittest.TestCase):
    def test_preserves_bending_cloth_gradient_with_rigid_negative_control(self) -> None:
        H, W = 48, 64
        grid = ops.get_grid(H, W, torch.device("cpu"))
        HC, WC = grid.HC, grid.WC  # 12 x 16
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[1:11, 2:14] = 1
        trust = torch.ones((HC, WC), dtype=torch.float32)

        xs = torch.arange(WC, dtype=torch.float32)[None, :].expand(HC, WC)
        gt_vx = 4.0 + 1.2 * (xs - 2.0)  # spans 4.0 -> 17.2 across the thing!
        v_a = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_a[0] = gt_vx
        v_b = -v_a

        res = tl.step3_thing_motion(v_a, v_b, thing_id, trust, grid)
        self.assertEqual(res.ma.shape, (2, H, W))
        self.assertEqual(res.mb.shape, (2, H, W))
        self.assertTrue(torch.isfinite(res.ma).all().item())
        self.assertTrue(torch.isfinite(res.mb).all().item())

        fg_cell = thing_id == 1
        rmse_ours = float((res.ma_cell[0, fg_cell] - gt_vx[fg_cell]).pow(2).mean().sqrt().item())
        left_mean = float(res.ma_cell[0, 3:9, 3:5].mean().item())
        right_mean = float(res.ma_cell[0, 3:9, 11:13].mean().item())
        self.assertLess(rmse_ours, 1.0, f"Non-rigid gradient smoothed away: rmse={rmse_ours:.3f}")
        self.assertGreater(right_mean - left_mean, 7.0)

        # Negative control: rigid mean destroys the smooth spatial velocity gradient!
        rigid = _naive_rigid_mean(v_a, thing_id)
        rmse_rigid = float((rigid[0, fg_cell] - gt_vx[fg_cell]).pow(2).mean().sqrt().item())
        self.assertGreater(rmse_rigid, 3.5, f"Negative control failed: rigid rmse={rmse_rigid:.3f}")

    def test_zero_cross_id_and_zero_scene_bleed(self) -> None:
        H, W = 40, 64
        grid = ops.get_grid(H, W, torch.device("cpu"))
        HC, WC = grid.HC, grid.WC  # 10 x 16
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[2:8, 2:8] = 1
        thing_id[2:8, 8:14] = 2
        trust = torch.ones((HC, WC), dtype=torch.float32)

        v_a = torch.zeros((2, HC, WC), dtype=torch.float32)
        # Huge opposing scene motion (must have WEIGHT = 0!)
        v_a[0, thing_id == 0] = -80.0
        v_a[1, thing_id == 0] = 80.0
        v_a[0, thing_id == 1] = 10.0
        v_a[0, thing_id == 2] = -10.0

        res = tl.step3_thing_motion(v_a, -v_a, thing_id, trust, grid)
        # Even at border cells touching scene and the other ID, ZERO bleed!
        err_id1 = float((res.ma_cell[0, thing_id == 1] - 10.0).abs().max().item())
        err_id2 = float((res.ma_cell[0, thing_id == 2] + 10.0).abs().max().item())
        err_y1 = float(res.ma_cell[1, thing_id == 1].abs().max().item())
        self.assertLess(err_id1, 1e-3, f"Cross-ID or scene bleed into ID 1: max_err={err_id1}")
        self.assertLess(err_id2, 1e-3, f"Cross-ID or scene bleed into ID 2: max_err={err_id2}")
        self.assertLess(err_y1, 1e-3, f"Scene Y-motion bled into ID 1: max_err={err_y1}")

        # Negative control: naive 5x5 smooth ignoring thing_id bleeds violently!
        naive = _naive_smooth_ignore_id(v_a, k=5)
        naive_err_id1 = float((naive[0, thing_id == 1] - 10.0).abs().max().item())
        self.assertGreater(naive_err_id1, 15.0)

    def test_outlier_rejection_and_nan_hole_refill(self) -> None:
        H, W = 40, 40
        grid = ops.get_grid(H, W, torch.device("cpu"))
        HC, WC = grid.HC, grid.WC  # 10 x 10
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        thing_id[1:9, 1:9] = 1
        trust = torch.ones((HC, WC), dtype=torch.float32)

        v_a = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_a[0, thing_id == 1] = 8.0
        # Inject one huge outlier cell and one NaN cell inside the thing.
        v_a[0, 4, 4] = 80.0
        v_a[1, 4, 4] = -80.0
        v_a[0, 6, 6] = float("nan")
        trust[6, 6] = 0.0

        res = tl.step3_thing_motion(v_a, None, thing_id, trust, grid, threshold_scale=1.0)
        self.assertTrue(res.rejected_mask[4, 4].item(), "Huge outlier cell must be rejected")
        self.assertGreater(res.thrown_pct, 0.0)
        self.assertTrue(torch.isfinite(res.ma).all().item())
        self.assertTrue(torch.isfinite(res.mb).all().item())
        self.assertAlmostEqual(float(res.ma_cell[0, 4, 4].item()), 8.0, delta=0.5)
        self.assertAlmostEqual(float(res.ma_cell[0, 6, 6].item()), 8.0, delta=0.5)

        # Negative control: without outlier rejection, naive smoothing corrupts neighborhood!
        v_no_nan = torch.nan_to_num(v_a, nan=0.0)
        naive = _naive_smooth_ignore_id(v_no_nan, k=3)
        self.assertGreater(abs(float(naive[0, 4, 4].item()) - 8.0), 5.0)


# ==============================================================================
# 6. Step 4 — Sparse Active Tiles & 25% Pool Cap Overflow Visibility (Rule 4)
# ==============================================================================
class TestStep4SparseTilesAndOverflow(unittest.TestCase):
    def test_uniform_scene_has_zero_active_tiles(self) -> None:
        H, W = 32, 32
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        Y4 = _make_textured_bg(H4, W4, seed=5)
        z = torch.zeros((2, HC, WC), dtype=torch.float32)
        thing_id = torch.zeros((HC, WC), dtype=torch.int64)
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        res = tl.step4_outline_refinement(Y4, None, Y4, None, Y4, None, thing_id, is_unsure, z, z, z, z, 6.0)
        self.assertEqual(res.active_tile_count, 0)
        self.assertEqual(res.total_active_tile_count, 0)
        self.assertEqual(res.tile_overflow_count, 0)
        self.assertFalse(res.active_tile_mask.any().item())
        self.assertFalse(res.overflow_tile_mask.any().item())

    def test_pool_cap_overflow_is_explicitly_reported(self) -> None:
        # 16x16 cells -> 8x8 tiles = 64 total tiles; 25% cap = 16 tiles.
        # Checkerboard of 1-cell things makes ALL 64 tiles active -> overflow = 48 > 0!
        H, W = 64, 64
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        Y4 = _make_textured_bg(H4, W4, seed=19)
        yy, xx = torch.meshgrid(torch.arange(HC), torch.arange(WC), indexing="ij")
        thing_id = ((yy + xx) % 2).long()
        is_unsure = torch.zeros((HC, WC), dtype=torch.bool)
        z = torch.zeros((2, HC, WC), dtype=torch.float32)

        res_capped = tl.step4_outline_refinement(
            Y4, None, Y4, None, Y4, None, thing_id, is_unsure, z, z, z, z, 6.0,
            tile_pool_cap_frac=0.25,
        )
        self.assertGreater(res_capped.total_active_tile_count, res_capped.tile_pool_cap)
        self.assertLessEqual(res_capped.active_tile_count, res_capped.tile_pool_cap)
        self.assertEqual(
            res_capped.tile_overflow_count,
            res_capped.total_active_tile_count - res_capped.active_tile_count,
        )
        self.assertGreater(res_capped.tile_overflow_count, 0)
        self.assertEqual(int(res_capped.overflow_tile_mask.sum().item()), res_capped.tile_overflow_count)
        self.assertFalse((res_capped.active_tile_mask & res_capped.overflow_tile_mask).any().item())
        self.assertTrue(
            torch.equal(res_capped.active_tile_mask | res_capped.overflow_tile_mask, res_capped.all_active_tile_mask)
        )

        # Also test explicit max_active_tiles cap.
        res_explicit = tl.step4_outline_refinement(
            Y4, None, Y4, None, Y4, None, thing_id, is_unsure, z, z, z, z, 6.0,
            max_active_tiles=4,
        )
        self.assertEqual(res_explicit.tile_pool_cap, 4)
        self.assertLessEqual(res_explicit.active_tile_count, 4)
        self.assertGreater(res_explicit.tile_overflow_count, 0)

        # Negative control: uncapped run (frac=1.0) reports zero overflow on exact same input!
        res_uncapped = tl.step4_outline_refinement(
            Y4, None, Y4, None, Y4, None, thing_id, is_unsure, z, z, z, z, 6.0,
            tile_pool_cap_frac=1.0,
        )
        self.assertEqual(res_uncapped.tile_overflow_count, 0)
        self.assertEqual(res_uncapped.active_tile_count, res_uncapped.total_active_tile_count)


# ==============================================================================
# 7. Step 5 — Colour-Blind Front / Behind Order & Undecided Defaults
# ==============================================================================
class TestStep5ColourBlindOrder(unittest.TestCase):
    def test_signature_is_strictly_colour_blind(self) -> None:
        sig = inspect.signature(tl.step5_front_behind_order)
        forbidden = {"y4", "uv", "uv_half", "i_half", "j4", "k4", "j_half", "k_half", "image", "rgb", "luma", "chroma"}
        for name in sig.parameters:
            self.assertNotIn(name.lower(), forbidden, f"step5 must NEVER take image input '{name}'")

    def _build_occlusion_pair(self, thing_in_front: bool) -> Dict[str, Any]:
        # Half-res 32x48 -> full-res 64x96 -> cells 8x12 -> tiles 4x6
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        TH, TW = HC // tl.TILE_CELLS, WC // tl.TILE_CELLS

        # Frame k: thing (label=1) spans full-res y in [16, 48), x in [24, 56) (32 px wide).
        # Right boundary at x=56 separates thing (left) from scene (right, label=0).
        label4 = torch.zeros((H4, W4), dtype=torch.int64)
        label4[16:48, 24:56] = 1

        # Thing moves right by +4 half-px (+8 full-px) to k+1 and -4 half-px (-8 full-px) to k-1.
        ma_half = torch.zeros((2, H, W), dtype=torch.float32)
        mb_half = torch.zeros((2, H, W), dtype=torch.float32)
        wa_half = torch.zeros((2, H, W), dtype=torch.float32)
        wb_half = torch.zeros((2, H, W), dtype=torch.float32)
        # Assign thing motion on thing half-res coords [8:24, 12:28]
        ma_half[0, 8:24, 12:28] = 4.0
        mb_half[0, 8:24, 12:28] = -4.0

        label4_next = torch.zeros((H4, W4), dtype=torch.int64)
        label4_prev = torch.zeros((H4, W4), dtype=torch.int64)
        if thing_in_front:
            # Thing carries its right outline to x=64 in k+1 and x=48 in k-1!
            label4_next[16:48, 32:64] = 1
            label4_prev[16:48, 16:48] = 1
        else:
            # Stationary scene wall at x >= 56 occludes thing: right outline stays pinned at x=56!
            label4_next[16:48, 32:56] = 1
            label4_prev[16:48, 16:56] = 1

        # Activate the tile(s) covering the right boundary x=56 (tile col 56//16 = 3, rows 1..2).
        active_tiles = torch.zeros((TH, TW), dtype=torch.bool)
        active_tiles[1:3, 3] = True
        return dict(
            label4=label4,
            label4_next=label4_next,
            label4_prev=label4_prev,
            ma_half=ma_half,
            mb_half=mb_half,
            wa_half=wa_half,
            wb_half=wb_half,
            active_tile_mask=active_tiles,
        )

    def test_front_vs_behind_and_flip_negative_control(self) -> None:
        s_front = self._build_occlusion_pair(thing_in_front=True)
        s_back = self._build_occlusion_pair(thing_in_front=False)

        r_front = tl.step5_front_behind_order(**s_front)
        r_back = tl.step5_front_behind_order(**s_back)

        self.assertGreater(r_front.decided_front_tiles, 0, "Expected thing-in-front tile to be decided")
        self.assertGreater(r_back.decided_back_tiles, 0, "Expected thing-behind-wall tile to be decided")

        # Check right boundary region y in [20, 44), x in [54, 58)
        roi_front = r_front.order_map4[20:44, 54:58]
        roi_back = r_back.order_map4[20:44, 54:58]
        self.assertGreater(float(roi_front.max().item()), tl.UNDECIDED_DEFAULT_Q)
        self.assertLess(float(roi_back.min().item()), 0.0)

        # Negative control: naive "always thing-before-scene" fails the behind-wall case!
        naive_always_front = torch.full_like(roi_back, tl.UNDECIDED_DEFAULT_Q)
        self.assertGreater(float(naive_always_front.min().item()), 0.0)

    def test_undecided_cases_default_to_thing_before_scene_and_mark_flag(self) -> None:
        s = self._build_occlusion_pair(thing_in_front=True)
        H4, W4 = s["label4"].shape
        active = s["active_tile_mask"]

        # Case 1: Missing both neighbours
        r_miss = tl.step5_front_behind_order(
            s["label4"], None, None, s["ma_half"], s["mb_half"], s["wa_half"], s["wb_half"], active
        )
        # Case 2: Neither lands (uniform neighbour labels)
        uniform = torch.zeros_like(s["label4"])
        r_none = tl.step5_front_behind_order(
            s["label4"], uniform, uniform, s["ma_half"], s["mb_half"], s["wa_half"], s["wb_half"], active
        )
        # Case 3: Both land (zero motion on both sides, outline stationary)
        z = torch.zeros_like(s["ma_half"])
        r_both = tl.step5_front_behind_order(
            s["label4"], s["label4"], s["label4"], z, z, z, z, active
        )
        # Case 4: Conflict (k+1 says thing in front, k-1 says scene in front)
        s_back = self._build_occlusion_pair(thing_in_front=False)
        r_conf = tl.step5_front_behind_order(
            s["label4"], s["label4_next"], s_back["label4_prev"],
            s["ma_half"], s["mb_half"], s["wa_half"], s["wb_half"], active,
        )
        # Case 5: Black bar covers landing sites in neighbours
        full_bar = torch.ones((H4, W4), dtype=torch.bool)
        r_bar = tl.step5_front_behind_order(
            s["label4"], s["label4_next"], s["label4_prev"],
            s["ma_half"], s["mb_half"], s["wa_half"], s["wb_half"], active,
            bar4_next=full_bar, bar4_prev=full_bar,
        )
        # Case 6: Out-of-bounds carry
        huge_ma = torch.full_like(s["ma_half"], 500.0)
        huge_mb = torch.full_like(s["mb_half"], -500.0)
        r_oob = tl.step5_front_behind_order(
            s["label4"], s["label4_next"], s["label4_prev"],
            huge_ma, huge_mb, huge_ma, huge_mb, active,
        )

        for name, res in [
            ("missing", r_miss),
            ("neither", r_none),
            ("both", r_both),
            ("conflict", r_conf),
            ("black_bar", r_bar),
            ("oob", r_oob),
        ]:
            with self.subTest(case=name):
                self.assertGreater(res.undecided_tiles, 0, f"{name}: must count undecided tiles")
                self.assertTrue(res.undecided_order4.any().item(), f"{name}: must mark undecided_order4=True")
                self.assertGreater(res.undecided_order_pct, 0.0)
                undec_vals = res.order_map4[res.undecided_order4]
                self.assertTrue(
                    torch.allclose(undec_vals, torch.full_like(undec_vals, tl.UNDECIDED_DEFAULT_Q), atol=1e-4),
                    f"{name}: undecided must default to +UNDECIDED_DEFAULT_Q ({tl.UNDECIDED_DEFAULT_Q})",
                )


# ==============================================================================
# 8. Hostile Edge Cases, Dark Bars & End-to-End Contract Parity
# ==============================================================================
class TestHostileEdgeCasesAndContract(unittest.TestCase):
    def test_contract_metadata_constants(self) -> None:
        self.assertEqual(tl.CARD_FORM, "outline tiles")
        self.assertAlmostEqual(tl.CARD_MS_EST, 1.3, places=6)
        self.assertEqual(tl.THINGS_LITE_CONTRACT_META["card_form"], "outline tiles")
        self.assertAlmostEqual(tl.THINGS_LITE_CONTRACT_META["card_ms_est"], 1.3, places=6)

    def test_detect_dark_bars_half_and_area_cap(self) -> None:
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        Y4 = _make_textured_bg(H4, W4, seed=31, base=450.0, amp=120.0)
        # Add flat dark letterbox bars on top & bottom (~15% each)
        Y4[:10, :] = 16.0
        Y4[-10:, :] = 16.0
        bar_mask, bar_pct = tl.detect_dark_bars_half(Y4)
        self.assertEqual(bar_mask.shape, (H, W))
        self.assertGreater(bar_pct, 0.0)
        self.assertTrue(bar_mask[:4, :].all().item())
        self.assertTrue(bar_mask[-4:, :].all().item())
        self.assertFalse(bar_mask[12:20, :].any().item())

        # Negative control: bright textured frame has zero dark bars.
        Y_bright = _make_textured_bg(H4, W4, seed=32, base=500.0, amp=100.0)
        bar_b, pct_b = tl.detect_dark_bars_half(Y_bright)
        self.assertEqual(pct_b, 0.0)
        self.assertFalse(bar_b.any().item())

        # Over-large all-dark frame must respect BAR_MAX_AREA_FRAC (0.6).
        Y_all_dark = torch.full((H4, W4), 16.0, dtype=torch.float32)
        bar_d, _ = tl.detect_dark_bars_half(Y_all_dark)
        self.assertEqual(int(bar_d.sum()), 0)

    def test_estimate_noise_scale_floor_and_monotonic_with_noise(self) -> None:
        H, W = 32, 32
        grid = ops.get_grid(H, W, torch.device("cpu"))
        Y4 = _make_textured_bg(2 * H, 2 * W, seed=40)
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)
        I = ops.half_frame(Y4, UV)
        z = torch.zeros((2, grid.HC, grid.WC), dtype=torch.float32)
        sc_clean = tl.estimate_noise_scale(I, I, I, z, z, grid)
        self.assertGreaterEqual(sc_clean, float(ops.OWNER_P0["floor"]))

        g = torch.Generator(device="cpu").manual_seed(41)
        I_noisy = I + torch.randn(I.shape, generator=g) * 25.0
        sc_noisy = tl.estimate_noise_scale(I, I_noisy, I_noisy, z, z, grid)
        self.assertGreater(sc_noisy, sc_clean)

    def test_non_multiple_of_16_and_nan_inf_end_to_end_frame(self) -> None:
        # Half-res 36x52 -> full-res 72x104 (neither multiple of 16!), cells 9x13 (odd!).
        H, W = 36, 52
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        Y4 = _make_textured_bg(H4, W4, seed=55)
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)
        I = ops.half_frame(Y4, UV)
        J4 = _warp_full(Y4, 8, 0)
        K4 = _warp_full(Y4, -8, 0)
        J_half = ops.half_frame(J4, UV)
        K_half = ops.half_frame(K4, UV)

        v_a = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_a[0, 2:7, 3:10] = 4.0
        v_b = -v_a
        trust = torch.ones((HC, WC), dtype=torch.float32)

        # Inject NaN / Inf hazards
        Y4_bad = Y4.clone()
        Y4_bad[0, 0] = float("nan")
        Y4_bad[0, 1] = float("inf")
        v_a_bad = v_a.clone()
        v_a_bad[0, 0, 0] = float("nan")
        v_a_bad[1, 0, 1] = float("-inf")
        trust_bad = trust.clone()
        trust_bad[0, 2] = float("nan")

        out = tl.run_things_lite_frame(
            frame_idx=1,
            Y4=Y4_bad,
            UV_half=UV,
            I_half=I,
            v_a_cell=v_a_bad,
            v_b_cell=v_b,
            wa_cell=None,  # also exercises no-camera regional-median fallback
            wb_cell=None,
            trust_cell=trust_bad,
            J4=J4,
            J_uv=UV,
            J_half=J_half,
            K4=K4,
            K_uv=UV,
            K_half=K_half,
        )
        self.assertEqual(out.card_form, "outline tiles")
        self.assertAlmostEqual(out.card_ms_est, 1.3, places=6)
        self.assertTrue(out.step1.used_regional_median)
        self.assertTrue(out.step1.is_unsure[0, 0].item())
        self.assertTrue(out.step1.is_unsure[0, 1].item())
        self.assertTrue(out.step1.is_unsure[0, 2].item())
        self.assertEqual(out.fg4_pre_pull.shape, (H4, W4))
        self.assertEqual(out.unknown.shape, (H4, W4))
        self.assertEqual(out.undecided_order.shape, (H4, W4))
        self.assertEqual(out.thing_id.shape, (HC, WC))
        self.assertEqual(out.ma_mb[0].shape, (2, H, W))
        self.assertEqual(out.ma_mb[1].shape, (2, H, W))
        self.assertTrue(torch.isfinite(out.ma_mb[0]).all().item())
        self.assertTrue(torch.isfinite(out.ma_mb[1]).all().item())
        self.assertTrue(torch.isfinite(out.step5.order_map4).all().item())

    def test_run_things_lite_stations34_dropin_contract(self) -> None:
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)
        base_Y = _make_textured_bg(H4, W4, seed=66)
        fg_mask = torch.zeros((H4, W4), dtype=torch.bool)
        fg_mask[16:48, 24:56] = True
        fg_tex = _make_textured_bg(H4, W4, seed=67, base=750.0, amp=80.0)

        frames = {}
        for i in range(4):
            shift_x = (i - 1) * 8
            m = _warp_full(fg_mask.float(), shift_x, 0) > 0.5
            t = _warp_full(fg_tex, shift_x, 0)
            Y = torch.where(m, t, base_Y)
            frames[i] = (Y, UV, ops.half_frame(Y, UV))

        raw_pairs = {}
        trust_pairs = {}
        for k in range(3):
            F = torch.zeros((3, HC, WC), dtype=torch.float32)
            G = torch.zeros((3, HC, WC), dtype=torch.float32)
            sx = (k - 1) * 2
            F[0, 2:6, max(0, 3 + sx) : min(WC, 7 + sx)] = 4.0
            G[0, 2:6, max(0, 5 + sx) : min(WC, 9 + sx)] = -4.0
            raw_pairs[k] = (F, G)
            trust_pairs[k] = (torch.ones((HC, WC)), torch.ones((HC, WC)))

        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=1,
            s_requested=0.4,
            s_eff=0.4,
            mirrored=False,
            base_frame_idx=1,
            passthrough_frame_idx=None,
            clock_state="locked",
            tolerance_ms=1.0,
            film_hz=24.0,
            stencil_indices=(0, 1, 2, 3),
        )
        motion_in = contracts.MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs=raw_pairs,
            trust_pairs=trust_pairs,
            walls={i: (None, None) for i in (0, 1, 2, 3)},
            camera_status={i: "none" for i in (0, 1, 2, 3)},
        )

        out = tl.run_things_lite_stations34(src, time_out, motion_in, switches=None, device=torch.device("cpu"))
        self.assertEqual(out.card_form, "outline tiles")
        self.assertAlmostEqual(out.card_ms_est, 1.3, places=6)
        self.assertIn(1, out.things_out.cuts_final)
        self.assertIn(2, out.things_out.cuts_final)
        self.assertIn(1, out.thing_motion_out.motions)
        self.assertIn(2, out.thing_motion_out.motions)
        for k in (1, 2):
            cut = out.things_out.cuts_final[k]
            mot = out.thing_motion_out.motions[k]
            self.assertEqual(cut.fg4_pre_pull.shape, (H4, W4))
            self.assertEqual(cut.fg.shape, (H, W))
            self.assertEqual(mot.ma.shape, (2, H, W))
            self.assertEqual(mot.mb.shape, (2, H, W))
            self.assertTrue(out.frames[k].step1.used_regional_median)


if __name__ == "__main__":
    unittest.main()
