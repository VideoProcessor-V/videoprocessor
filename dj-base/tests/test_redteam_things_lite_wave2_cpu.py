"""Wave 2 Cross-Model Red-Team Adversarial CPU Test Suite for `stations/things_lite.py`.

Blind specification-and-physics test suite written strictly against:
  - `things_lite_api.txt` (public API contract)
  - `2026-12-29_gemini-things-lite.md` (Rev 2 + Entry #25)
  - `CLAUDE-CHANGES.md` (#24, #25)
  - `contracts.py`, `stations/station6_drawing.py`, and `stations/station7_limits_checks.py`

Covers mandatory Wave 2 & 4-Funnel adversarial hazards with real downstream Station 6 / Station 7
seams and mandatory same-input negative controls (Rule 3):
  1. [P0-TL1] Step 5 tangential-edge denominator dilution & clean decided tangential tiles.
  2. [P0-TL2] Warped shown-frame coordinate alignment into real Station 6 -> Station 7.
  3. [P1-TL3] Sub-cell touching counter-moving Thing-1 vs Thing-2 motion handoff into real Station 6.
  4. [P2-TL5] Missing `wb_cell` with present `v_b_cell` global camera pan estimation.
  5. [H-01]   Zero-motion (and exact integer-chroma-shift) sharp 4:2:0 chroma-edge co-siting residual
              & zero false `unknown4=True`.
  6. [H-04]   `isolated_pixel_cleanup` sparse memory bound (no dense `(8,8,H4,W4)` / `(8,H4,W4)`
              explosion), bit-exact parity vs independent reference, thin-line survival, and
              `unknown4=True` preservation.

Pure CPU only (`CUDA_VISIBLE_DEVICES=-1`), deterministic seeds, zero `.pyc` artifacts.
"""
from __future__ import annotations

import os

# Must precede `import torch` to enforce pure-CPU execution.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

import sys
import tracemalloc
import unittest
from typing import Any, Dict, List, Optional, Tuple

import torch
import torch.nn.functional as Fn
from torch.overrides import TorchFunctionMode

DJ_BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE not in sys.path:
    sys.path.insert(0, DJ_BASE)

import contracts
import ops
from stations import things_lite as tl
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import run_station7_limits_checks


# ==============================================================================
# Deterministic Synthetic Builders & Same-Input Negative-Control Helpers
# ==============================================================================
def _make_textured_surface(
    H4: int,
    W4: int,
    *,
    seed: int,
    base: float,
    amp: float = 70.0,
) -> torch.Tensor:
    """Deterministic, non-repeating 10-bit textured luma surface on CPU."""
    g = torch.Generator(device="cpu").manual_seed(seed)
    noise = (torch.rand((H4, W4), generator=g, dtype=torch.float32) - 0.5) * amp
    yy, xx = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )
    wave = (
        28.0 * torch.sin(xx * 0.37 + 0.3 * seed) * torch.cos(yy * 0.41)
        + 20.0 * torch.sin((xx * 0.29 - yy * 0.23) + 0.7 * seed)
    )
    return (base + noise + wave).clamp(64.0, 940.0)


def _shift_from_master(
    master: torch.Tensor, pad: int, dx_full: int, dy_full: int, H4: int, W4: int
) -> torch.Tensor:
    """Extract a [H4, W4] view shifted by (+dx_full, +dy_full) without border clamp streaks."""
    y0 = pad - int(dy_full)
    x0 = pad - int(dx_full)
    assert 0 <= y0 and y0 + H4 <= master.shape[0], f"y0={y0} out of master bounds {master.shape}"
    assert 0 <= x0 and x0 + W4 <= master.shape[1], f"x0={x0} out of master bounds {master.shape}"
    return master[y0 : y0 + H4, x0 : x0 + W4].clone()


class _MockFrameSource:
    """Minimal FrameSource implementing `contracts.FrameSource` for Station 3..7 integration."""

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
        self.source_id = "synthetic_redteam_wave2"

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


def _make_stationary_bg_output(
    bg_Y4: torch.Tensor,
    bg_UV: torch.Tensor,
    fg_mask_k: Optional[torch.Tensor] = None,
) -> contracts.BackgroundOutput:
    """Build an exact `contracts.BackgroundOutput` for a clean stationary background."""
    H4, W4 = bg_Y4.shape
    H, W = H4 // 2, W4 // 2
    z_m = torch.zeros((2, H, W), dtype=torch.float32)
    fb = torch.zeros((H4, W4), dtype=torch.int64)
    if fg_mask_k is not None:
        fb = torch.where(fg_mask_k, torch.ones_like(fb), fb)
    ib = torch.arange(H4 * W4, dtype=torch.int64).reshape(H4, W4)
    seen = torch.ones((H4, W4), dtype=torch.bool)
    return contracts.BackgroundOutput(
        ba_k=z_m.clone(),
        bb_k=z_m.clone(),
        ba_k1=z_m.clone(),
        bb_k1=z_m.clone(),
        fb=fb,
        ib=ib,
        seen=seen,
        O_bg=bg_Y4.clone(),
        C_bg=bg_UV.clone(),
        Wo_Y0=bg_Y4.clone(),
        Wo_C0=bg_UV.clone(),
        Wo_seen=seen.clone(),
        odd_frame_pct=0.0,
        odd_frame_mask=torch.zeros((H, W), dtype=torch.bool),
        repaired_bg_applied=False,
        diagnostics={"bg_seen_pct": 100.0},
    )


def _naive_tangential_diluted_order_votes(
    fg_k: torch.Tensor,
    fg_next: torch.Tensor,
    fg_prev: torch.Tensor,
    dx_thing_next: int,
    dx_thing_prev: int,
) -> Tuple[int, int, int, float]:
    """Naive motion-boundary carry counting tangential `hit_thing & hit_scene` tie edges in denominator."""
    H4, W4 = fg_k.shape
    is_t = fg_k.bool()
    is_s = ~is_t

    def _outline_mask(fg_m: torch.Tensor) -> torch.Tensor:
        t_m = fg_m.bool()
        s_m = ~t_m
        bnd = torch.zeros_like(t_m)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            sy = slice(max(0, dy), H4 + min(0, dy))
            sx = slice(max(0, dx), W4 + min(0, dx))
            ty = slice(max(0, -dy), H4 + min(0, -dy))
            tx = slice(max(0, -dx), W4 + min(0, -dx))
            bnd[sy, sx] |= (t_m[sy, sx] & s_m[ty, tx]) | (s_m[sy, sx] & t_m[ty, tx])
        return Fn.max_pool2d(bnd[None, None].float(), 3, 1, 1)[0, 0] > 0.5

    bnd_k = torch.zeros_like(is_t)
    for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
        sy = slice(max(0, dy), H4 + min(0, dy))
        sx = slice(max(0, dx), W4 + min(0, dx))
        ty = slice(max(0, -dy), H4 + min(0, -dy))
        tx = slice(max(0, -dx), W4 + min(0, -dx))
        bnd_k[sy, sx] |= is_t[sy, sx] & is_s[ty, tx]

    out_next = _outline_mask(fg_next)
    out_prev = _outline_mask(fg_prev)
    ys, xs = torch.nonzero(bnd_k, as_tuple=True)

    pv, nv, uv = 0, 0, 0
    for dx_t, out_nb in ((dx_thing_next, out_next), (dx_thing_prev, out_prev)):
        xt = xs + dx_t
        in_t = (xt >= 0) & (xt < W4)
        hit_s = out_nb[ys, xs]
        hit_t = torch.zeros_like(hit_s)
        hit_t[in_t] = out_nb[ys[in_t], xt[in_t]]
        valid = in_t
        pv += int((valid & hit_t & (~hit_s)).sum().item())
        nv += int((valid & hit_s & (~hit_t)).sum().item())
        uv += int((valid & hit_t & hit_s).sum().item())

    denom = max(pv + nv + uv, 1)
    return pv, nv, uv, float(pv - nv) / float(denom)


# ==============================================================================
# 1. [P0-TL1] Step 5 Tangential-Edge Denominator Dilution
# ==============================================================================
class TestP0TL1Step5TangentialEdgeDilution(unittest.TestCase):
    def test_elongated_bar_behind_stationary_posts_not_diluted_by_tangential_edges(self) -> None:
        """Hostile 24x128 horizontal bar moving (+8, 0) full-px BEHIND stationary 12-px vertical posts."""
        device = torch.device("cpu")
        # Full-res 80x192 -> half-res 40x96 -> cells 10x24 -> tiles 5x12 (all exact multiples of 16).
        H, W = 40, 96
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 32
        bg_tex = _make_textured_surface(H4, W4, seed=1101, base=180.0, amp=60.0)
        post_tex = _make_textured_surface(H4, W4, seed=1102, base=460.0, amp=70.0)
        bar_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=1103, base=800.0, amp=70.0)

        # Stationary vertical posts of exact width 12 full-px: x4 in [20, 32) and x4 in [160, 172).
        post_mask = torch.zeros((H4, W4), dtype=torch.bool)
        post_mask[:, 20:32] = True
        post_mask[:, 160:172] = True
        static_scene = torch.where(post_mask, post_tex, bg_tex)

        # Underlying moving horizontal bar (height 24 px, y4 in [24, 48)) moves (+8, 0) full-px/frame
        # (+4.0 half-px/frame) strictly BEHIND both stationary 12-px posts across 5 frames {0..4}:
        #   - Visible gap between posts is [32, 160) == EXACT 24x128 on Frame 2 (k) and neighbors {1, 3},
        #     with outer frames {0, 4} so newly emerging bar texture has valid temporal support (zero false unknown).
        def _render_bar_behind_posts(shift_full: int) -> Tuple[torch.Tensor, torch.Tensor]:
            unocc = torch.zeros((H4, W4), dtype=torch.bool)
            unocc[24:48, 20:172] = True
            vis_bar = unocc & (~post_mask)
            tex = _shift_from_master(bar_master, pad, shift_full, 0, H4, W4)
            return torch.where(vis_bar, tex, static_scene), vis_bar

        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        vis_masks: Dict[int, torch.Tensor] = {}
        for idx_f, sh in ((0, -16), (1, -8), (2, 0), (3, +8), (4, +16)):
            Y_i, vis_i = _render_bar_behind_posts(sh)
            frames[idx_f] = (Y_i, UV, ops.half_frame(Y_i, UV))
            vis_masks[idx_f] = vis_i

        self.assertEqual(int(vis_masks[2].sum().item()), 24 * 128)
        self.assertTrue(vis_masks[2][24:48, 32:160].all().item())

        def _cell_motion(vis_m: torch.Tensor, vx_half: float) -> torch.Tensor:
            cov = Fn.avg_pool2d(vis_m[None, None].float(), 8, 8)[0, 0]
            V = torch.zeros((3, HC, WC), dtype=torch.float32)
            V[0] = torch.where(cov >= 0.5, vx_half, 0.0)
            return V

        ones_tr = torch.ones((HC, WC), dtype=torch.float32)
        raw_pairs = {
            p: (_cell_motion(vis_masks[p], +4.0), _cell_motion(vis_masks[p + 1], -4.0))
            for p in range(4)
        }
        trust_pairs = {p: (ones_tr.clone(), ones_tr.clone()) for p in range(4)}
        z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)

        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=2,
            s_requested=0.5,
            s_eff=0.5,
            mirrored=False,
            base_frame_idx=2,
            passthrough_frame_idx=None,
            clock_state="locked",
            tolerance_ms=1.0,
            film_hz=24.0,
            stencil_indices=(0, 1, 2, 3, 4),
        )
        motion_in = contracts.MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs=raw_pairs,
            trust_pairs=trust_pairs,
            walls={i: (z_cam.clone(), z_cam.clone()) for i in range(5)},
            camera_status={i: "stored_cam" for i in range(5)},
        )

        # Run full multi-frame `run_things_lite_stations34` so Step 4 generates real neighbour label maps!
        st_out = tl.run_things_lite_stations34(
            src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
        )
        out = st_out.frames[2]

        bar_tids = [int(t) for t in torch.unique(out.thing_id[3:6, 4:20]).tolist() if int(t) > 0]
        self.assertEqual(len(bar_tids), 1, f"Expected 1 connected bar thing_id, got {bar_tids}")
        tid = bar_tids[0]

        self.assertIn(
            (tid, 0),
            out.step5.pair_orders,
            f"Missing pair_orders[({tid}, 0)] in {out.step5.pair_orders}",
        )
        pair_score = float(out.step5.pair_orders[(tid, 0)])
        q_cells = out.step5.q_cell[out.thing_id == tid]
        q_max = float(q_cells.max().item())
        q_mean = float(q_cells.mean().item())

        self.assertLess(
            pair_score,
            -0.8,
            f"Tangential top/bottom edges diluted pair_orders[({tid}, 0)]={pair_score:.4f} (must be < -0.8, strictly BEHIND posts!)",
        )
        self.assertLess(
            q_max,
            -0.8,
            f"q_cell on bar cells diluted/flipped to max={q_max:.4f}, mean={q_mean:.4f} (must be < -0.8, never +0.15!)",
        )

        # Mandatory same-input negative control (Rule 3):
        # Verify on the EXACT same Step-4-produced label maps that a naive denominator
        # (pv - nv) / (pv + nv + uv) including tangential `hit_a & hit_b` tie edges dilutes |score| << 0.8!
        pv, nv, uv, naive_score = _naive_tangential_diluted_order_votes(
            out.step4.label4 > 0,
            st_out.frames[3].step4.label4 > 0,
            st_out.frames[1].step4.label4 > 0,
            dx_thing_next=+8,
            dx_thing_prev=-8,
        )
        self.assertEqual(pv, 0)
        self.assertGreater(nv, 0)
        self.assertGreater(uv, 3 * nv, f"Expected tangential tie pixels uv={uv} >> normal post votes nv={nv}")
        self.assertLess(
            abs(naive_score),
            0.30,
            f"Negative control failed: naive diluted score {naive_score:.4f} was not diluted far below 0.8",
        )

    def test_clean_decided_front_rectangle_tangential_tiles_not_marked_undecided(self) -> None:
        """Clean moving textured rectangle IN FRONT of background: tangential top/bottom tiles must NOT mark undecided_order4."""
        device = torch.device("cpu")
        # Test both elongated (24x128) and compact (48x96) rectangles moving (+8, 0) full-px IN FRONT of background:
        #   - 24x128 exposes pair-level tangential dilution AND tile-level undecided stamping.
        #   - 48x96 has enough vertical height that even a diluted pair score exceeds 0.3, isolating tile-level
        #     spurious `undecided_order4 = True` on pure-tangential top/bottom tiles!
        for rect_h, rect_w in ((24, 128), (48, 96)):
            with self.subTest(rect_h=rect_h, rect_w=rect_w):
                H, W = 48, 96
                H4, W4 = 2 * H, 2 * W  # 96 x 192
                HC, WC = H // 4, W // 4
                UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

                pad = 32
                bg_tex = _make_textured_surface(H4, W4, seed=1201 + rect_h, base=190.0, amp=65.0)
                rect_master = _make_textured_surface(
                    H4 + 2 * pad, W4 + 2 * pad, seed=1202 + rect_w, base=780.0, amp=75.0
                )

                y0 = 24
                y1 = y0 + rect_h
                x0_k = 32
                x1_k = x0_k + rect_w

                frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
                masks: Dict[int, torch.Tensor] = {}
                for idx_f, sh in ((0, -8), (1, 0), (2, +8)):
                    m = torch.zeros((H4, W4), dtype=torch.bool)
                    m[y0:y1, x0_k + sh : x1_k + sh] = True
                    tex = _shift_from_master(rect_master, pad, sh, 0, H4, W4)
                    Y_i = torch.where(m, tex, bg_tex)
                    frames[idx_f] = (Y_i, UV, ops.half_frame(Y_i, UV))
                    masks[idx_f] = m

                def _cell_motion(vis_m: torch.Tensor, vx_half: float) -> torch.Tensor:
                    cov = Fn.avg_pool2d(vis_m[None, None].float(), 8, 8)[0, 0]
                    V = torch.zeros((3, HC, WC), dtype=torch.float32)
                    V[0] = torch.where(cov >= 0.5, vx_half, 0.0)
                    return V

                ones_tr = torch.ones((HC, WC), dtype=torch.float32)
                raw_pairs = {
                    0: (_cell_motion(masks[0], +4.0), _cell_motion(masks[1], -4.0)),
                    1: (_cell_motion(masks[1], +4.0), _cell_motion(masks[2], -4.0)),
                }
                trust_pairs = {0: (ones_tr.clone(), ones_tr.clone()), 1: (ones_tr.clone(), ones_tr.clone())}
                z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)

                src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
                time_out = contracts.TimeOutput(
                    pair_k=1,
                    s_requested=0.5,
                    s_eff=0.5,
                    mirrored=False,
                    base_frame_idx=1,
                    passthrough_frame_idx=None,
                    clock_state="locked",
                    tolerance_ms=1.0,
                    film_hz=24.0,
                    stencil_indices=(0, 1, 2),
                )
                motion_in = contracts.MotionInOutput(
                    motion_source="raw",
                    opt4_active=False,
                    opt4_scale=1.0,
                    opt4_hold=False,
                    raw_pairs=raw_pairs,
                    trust_pairs=trust_pairs,
                    walls={i: (z_cam.clone(), z_cam.clone()) for i in (0, 1, 2)},
                    camera_status={i: "stored_cam" for i in (0, 1, 2)},
                )

                st_out = tl.run_things_lite_stations34(
                    src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
                )
                out = st_out.frames[1]

                yc0, yc1 = y0 // 8, y1 // 8
                xc0, xc1 = x0_k // 8, x1_k // 8
                rect_tids = [int(t) for t in torch.unique(out.thing_id[yc0:yc1, xc0:xc1]).tolist() if int(t) > 0]
                self.assertEqual(len(rect_tids), 1)
                tid = rect_tids[0]

                self.assertGreater(float(out.step5.pair_orders[(tid, 0)]), 0.8)
                self.assertGreater(float(out.step5.q_cell[out.thing_id == tid].min().item()), 0.8)

    def test_clean_front_rectangle_tangential_tiles_never_stamped_undecided_order4(self) -> None:
        """Even when pair order is decided (> 0.3), pure-tangential top/bottom boundary tiles must NOT stamp `undecided_order4`."""
        device = torch.device("cpu")
        H, W = 48, 96
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 32
        bg_tex = _make_textured_surface(H4, W4, seed=1301, base=190.0, amp=65.0)
        rect_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=1302, base=780.0, amp=75.0)

        y0, y1 = 24, 72   # 48 px tall
        x0_k, x1_k = 32, 128  # 96 px wide

        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        masks: Dict[int, torch.Tensor] = {}
        for idx_f, sh in ((0, -8), (1, 0), (2, +8)):
            m = torch.zeros((H4, W4), dtype=torch.bool)
            m[y0:y1, x0_k + sh : x1_k + sh] = True
            tex = _shift_from_master(rect_master, pad, sh, 0, H4, W4)
            Y_i = torch.where(m, tex, bg_tex)
            frames[idx_f] = (Y_i, UV, ops.half_frame(Y_i, UV))
            masks[idx_f] = m

        def _cell_motion(vis_m: torch.Tensor, vx_half: float) -> torch.Tensor:
            cov = Fn.avg_pool2d(vis_m[None, None].float(), 8, 8)[0, 0]
            V = torch.zeros((3, HC, WC), dtype=torch.float32)
            V[0] = torch.where(cov >= 0.5, vx_half, 0.0)
            return V

        ones_tr = torch.ones((HC, WC), dtype=torch.float32)
        raw_pairs = {
            0: (_cell_motion(masks[0], +4.0), _cell_motion(masks[1], -4.0)),
            1: (_cell_motion(masks[1], +4.0), _cell_motion(masks[2], -4.0)),
        }
        trust_pairs = {0: (ones_tr.clone(), ones_tr.clone()), 1: (ones_tr.clone(), ones_tr.clone())}
        z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)

        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=1,
            s_requested=0.5,
            s_eff=0.5,
            mirrored=False,
            base_frame_idx=1,
            passthrough_frame_idx=None,
            clock_state="locked",
            tolerance_ms=1.0,
            film_hz=24.0,
            stencil_indices=(0, 1, 2),
        )
        motion_in = contracts.MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs=raw_pairs,
            trust_pairs=trust_pairs,
            walls={i: (z_cam.clone(), z_cam.clone()) for i in (0, 1, 2)},
            camera_status={i: "stored_cam" for i in (0, 1, 2)},
        )

        st_out = tl.run_things_lite_stations34(
            src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
        )
        out = st_out.frames[1]

        tx0, tx1 = x0_k + 16, x1_k - 16
        spurious_tangential_px = int(out.step5.undecided_order4[:, tx0:tx1].sum().item())
        self.assertEqual(
            spurious_tangential_px,
            0,
            f"Clean front rectangle had {spurious_tangential_px} tangential top/bottom pixels spuriously marked undecided_order4=True!",
        )

        pv_t, nv_t, uv_t, _ = _naive_tangential_diluted_order_votes(
            masks[1][:, tx0:tx1],
            masks[2][:, tx0:tx1],
            masks[0][:, tx0:tx1],
            dx_thing_next=+8,
            dx_thing_prev=-8,
        )
        self.assertEqual(pv_t + nv_t, 0)
        self.assertGreater(uv_t, 100)


# ==============================================================================
# 2. [P0-TL2] Warped Shown-Frame Coordinate Alignment into Real Station 7
# ==============================================================================
class TestP0TL2WarpedShownFrameAlignmentIntoStation7(unittest.TestCase):
    def test_fast_40px_undecided_order_warps_to_x0_plus_20_and_suppresses_unused_k1_doubt(self) -> None:
        """Fast +40 full-px/frame (+20 half-px/frame) object with frame-k undecided order & unused frame-(k+1) doubt at s=0.5."""
        device = torch.device("cpu")
        # Full-res 96x256 -> half-res 48x128 -> cells 12x32 -> tiles 6x16.
        H, W = 48, 128
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 96
        bg_tex = _make_textured_surface(H4, W4, seed=2101, base=220.0, amp=45.0)
        patch_u = _make_textured_surface(16, 24, seed=2106, base=840.0, amp=45.0)
        # Stationary poster on Y1 at [48:64, 192:216] so Frame 2's unused object at [64:80, 192:216]
        # gets 0.000 K4 match error via G1 = (0, -8.0) (-16 full-px UP, in-bounds -> out_q=False, hid_q=False)!
        bg_tex[48:64, 192:216] = patch_u.clone()

        obj_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=2102, base=520.0, amp=55.0)
        decoy_patch = _make_textured_surface(24, 16, seed=2105, base=880.0, amp=50.0)
        tk = _shift_from_master(obj_master, pad, 0, 0, H4, W4)
        bg_tex[24:48, 24:40] = tk[24:48, 64:80].clone()
        bg_tex[24:48, 128:144] = decoy_patch.clone()

        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        Y0 = bg_tex.clone()
        Y0[24:48, 64:80] = decoy_patch.clone()

        mk = torch.zeros((H4, W4), dtype=torch.bool)
        mk[24:48, 64:80] = True
        Y1 = torch.where(mk, tk, bg_tex)

        mk1_main = torch.zeros((H4, W4), dtype=torch.bool)
        mk1_main[24:48, 104:120] = True
        Y2 = torch.where(mk1_main, _shift_from_master(obj_master, pad, +40, 0, H4, W4), bg_tex)
        # Unused undecided patch on Frame 2 (k+1) at [64:80, 192:216] (cells y_c in [8, 10), x_c in [24, 27)):
        # moves UP in Y1 (`G1 = (0, -8.0)` -> [48:64, 192:216] where `label4 == 0` -> `neither` lands in Y1!)
        # and DOWN in Y3 (`F2 = (0, +8.0)` -> [80:96, 192:216] which is covered by a dark bar on Y3 -> bar abstention!),
        # giving 0 valid order votes -> 100% `undecided_order = True` on Frame 2 while 100% UNUSED by Station 6!
        Y2[64:80, 192:216] = patch_u.clone()

        mk2_main = torch.zeros((H4, W4), dtype=torch.bool)
        mk2_main[24:48, 144:160] = True
        Y3 = torch.where(mk2_main, _shift_from_master(obj_master, pad, +80, 0, H4, W4), bg_tex)
        Y3[80:96, :] = 16.0

        for idx_f, Y_f in ((0, Y0), (1, Y1), (2, Y2), (3, Y3)):
            frames[idx_f] = (Y_f, UV, ops.half_frame(Y_f, UV))

        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        ones_tr = torch.ones((HC, WC), dtype=torch.float32)

        F0 = torch.zeros((3, HC, WC), dtype=torch.float32)
        G0 = torch.zeros((3, HC, WC), dtype=torch.float32)
        F0[0, 3:6, 8:10] = +32.0
        G0[0, 3:6, 16:18] = -32.0
        G0[0, 3:6, 8:10] = -20.0
        raw_pairs[0] = (F0, G0)
        trust_pairs[0] = (ones_tr.clone(), ones_tr.clone())

        F1 = torch.zeros((3, HC, WC), dtype=torch.float32)
        G1 = torch.zeros((3, HC, WC), dtype=torch.float32)
        F1[0, 3:6, 8:10] = +20.0
        G1[0, 3:6, 13:15] = -20.0
        G1[1, 8:10, 24:27] = -8.0
        raw_pairs[1] = (F1, G1)
        trust_pairs[1] = (ones_tr.clone(), ones_tr.clone())

        F2 = torch.zeros((3, HC, WC), dtype=torch.float32)
        G2 = torch.zeros((3, HC, WC), dtype=torch.float32)
        F2[0, 3:6, 13:15] = +20.0
        G2[0, 3:6, 18:20] = -20.0
        F2[1, 8:10, 24:27] = +8.0
        G2[1, 10:12, 24:27] = -8.0
        raw_pairs[2] = (F2, G2)
        trust_pairs[2] = (ones_tr.clone(), ones_tr.clone())

        z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)
        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=1,
            s_requested=0.5,
            s_eff=0.5,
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
            walls={i: (z_cam.clone(), z_cam.clone()) for i in (0, 1, 2, 3)},
            camera_status={i: "stored_cam" for i in (0, 1, 2, 3)},
        )

        tl_out = tl.run_things_lite_stations34(
            src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
        )

        self.assertTrue(
            tl_out.frames[1].undecided_order[20:52, 60:84].any().item(),
            "Precondition failed: frame k=1 object did not trigger Step 5 undecided_order",
        )
        self.assertTrue(
            tl_out.frames[2].undecided_order[60:84, 188:220].any().item(),
            "Precondition failed: frame k+1=2 unused patch did not trigger Step 5 undecided_order",
        )

        bg_out = _make_stationary_bg_output(bg_tex, UV, fg_mask_k=mk)
        switches: Dict[str, Any] = {}
        draw_out = run_station6_drawing(
            src,
            time_out,
            motion_in,
            tl_out.things_out,
            tl_out.thing_motion_out,
            bg_out,
            switches,
            device,
        )
        final_out = run_station7_limits_checks(
            src,
            time_out,
            tl_out.things_out,
            tl_out.thing_motion_out,
            bg_out,
            draw_out,
            switches,
            device,
            motion_in=motion_in,
        )

        self.assertIsNotNone(draw_out.pasted_fg4)
        assert draw_out.pasted_fg4 is not None
        self.assertTrue(draw_out.pasted_fg4[26:46, 86:98].all().item())
        self.assertEqual(int((draw_out.fr[56:92, :] == 1).sum().item()), 0)

        unsure4 = final_out.unsure_mask4
        self.assertIsNotNone(unsure4)
        assert unsure4 is not None

        # (a) Shown-frame unsure_mask4 MUST align with the drawn object at x_0 + 20 in [84, 100),
        #     NOT unwarped at x_0 in [64, 80) or x_0 + 40 in [104, 120)!
        top_doubt = unsure4[20:52, :]
        drawn_hits = int(unsure4[20:52, 82:102].sum().item())
        unwarped_k_hits = int(unsure4[20:52, 60:80].sum().item())
        unwarped_k1_hits = int(unsure4[20:52, 104:124].sum().item())
        self.assertGreater(
            drawn_hits,
            0,
            "Station 7 unsure_mask4 has ZERO doubt at the drawn object location x_0 + 20 in [82, 102)!",
        )
        self.assertEqual(
            unwarped_k_hits,
            0,
            f"Station 7 unsure_mask4 leaked {unwarped_k_hits} unwarped frame-k doubt pixels at x_0 in [60, 80)!",
        )
        self.assertEqual(
            unwarped_k1_hits,
            0,
            f"Station 7 unsure_mask4 leaked {unwarped_k1_hits} unwarped frame-(k+1) doubt pixels at x_0+40 in [104, 124)!",
        )

        _, xs_d = torch.nonzero(top_doubt, as_tuple=True)
        cx_doubt = float(xs_d.float().mean().item())
        self.assertLessEqual(
            abs(cx_doubt - 92.0),
            6.0,
            f"Shown-frame doubt centroid cx={cx_doubt:.2f} misaligned from drawn center 92.0 (x_0 + 20)",
        )

        # (b) ZERO phantom doubt appears at or near the unused k+1 patch location!
        phantom_k1_hits = int(unsure4[56:92, :].sum().item())
        self.assertEqual(
            phantom_k1_hits,
            0,
            f"Station 7 unsure_mask4 leaked {phantom_k1_hits} phantom doubt pixels from unused frame-(k+1) patch!",
        )

        # (c) Mandatory same-input negative control (Rule 3):
        # Raw unwarped `k | k+1` OR-union fails alignment by >= 20 px and leaks phantom doubt!
        raw_unwarped_union = tl_out.frames[1].undecided_order | tl_out.frames[2].undecided_order
        raw_cx_k = float(torch.nonzero(tl_out.frames[1].undecided_order[20:52, :], as_tuple=True)[1].float().mean().item())
        self.assertGreaterEqual(
            abs(92.0 - raw_cx_k),
            18.0,
            f"Negative control failed: unwarped frame-k centroid {raw_cx_k:.2f} did not miss drawn 92.0 by ~20 px",
        )
        self.assertGreater(
            int(raw_unwarped_union[60:84, 188:220].sum().item()),
            0,
            "Negative control failed: raw unwarped union did not leak phantom k+1 doubt",
        )

    def test_fast_40px_step4_unknown_patch_warps_to_x0_plus_20_and_suppresses_unused_k1_unknown(self) -> None:
        """Fast +40 full-px/frame object with localized Step 4 `unknown` patch on k and unused `unknown` patch on k+1."""
        device = torch.device("cpu")
        H, W = 48, 128
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 96
        bg_tex = _make_textured_surface(H4, W4, seed=2201, base=180.0, amp=55.0)
        obj_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=2202, base=520.0, amp=55.0)

        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        shifts = {0: -40, 1: 0, 2: +40, 3: +80}
        obj_masks: Dict[int, torch.Tensor] = {}
        Y_map: Dict[int, torch.Tensor] = {}
        for i, sh in shifts.items():
            m = torch.zeros((H4, W4), dtype=torch.bool)
            m[32:64, 64 + sh : 96 + sh] = True
            obj_masks[i] = m
            tex = _shift_from_master(obj_master, pad, sh, 0, H4, W4)
            Y_map[i] = torch.where(m, tex, bg_tex)

        # Frame 1 localized unseen patch at [52:60, 66:74] -> drawn at [52:60, 86:94] at s = 0.5!
        Y_map[1][52:60, 66:74] = 520.0
        Y_map[0][52:60, 26:34] = 930.0
        Y_map[2][52:60, 106:114] = 930.0
        Y_map[0][52:60, 66:74] = 80.0
        Y_map[2][52:60, 66:74] = 80.0

        # Frame 2 DIFFERENT unused unseen patch at [68:84, 184:200] (never drawn by Station 6!).
        Y_map[2][68:84, 184:200] = 920.0

        for i in (0, 1, 2, 3):
            frames[i] = (Y_map[i], UV, ops.half_frame(Y_map[i], UV))

        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        ones_tr = torch.ones((HC, WC), dtype=torch.float32)
        cell_cols = {0: (3, 7), 1: (8, 12), 2: (13, 17), 3: (18, 22)}
        for p in (0, 1, 2):
            F = torch.zeros((3, HC, WC), dtype=torch.float32)
            G = torch.zeros((3, HC, WC), dtype=torch.float32)
            c0_f, c1_f = cell_cols[p]
            c0_g, c1_g = cell_cols[p + 1]
            F[0, 4:8, c0_f:c1_f] = 20.0
            G[0, 4:8, c0_g:c1_g] = -20.0
            if p == 1:
                G[0, 8:11, 23:25] = -8.0
            if p == 2:
                F[0, 8:11, 23:25] = 8.0
            raw_pairs[p] = (F, G)
            trust_pairs[p] = (ones_tr.clone(), ones_tr.clone())

        z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)
        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=1,
            s_requested=0.5,
            s_eff=0.5,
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
            walls={i: (z_cam.clone(), z_cam.clone()) for i in (0, 1, 2, 3)},
            camera_status={i: "stored_cam" for i in (0, 1, 2, 3)},
        )

        tl_out = tl.run_things_lite_stations34(
            src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
        )
        self.assertTrue(
            tl_out.frames[1].unknown[52:60, 66:74].any().item(),
            "Precondition failed: frame k=1 unseen patch did not trigger Step 4 unknown",
        )
        self.assertTrue(
            tl_out.frames[2].unknown[68:84, 184:200].any().item(),
            "Precondition failed: frame k+1=2 unused unseen patch did not trigger Step 4 unknown",
        )

        bg_out = _make_stationary_bg_output(bg_tex, UV, fg_mask_k=obj_masks[1])
        switches: Dict[str, Any] = {}
        draw_out = run_station6_drawing(
            src, time_out, motion_in, tl_out.things_out, tl_out.thing_motion_out, bg_out, switches, device
        )
        final_out = run_station7_limits_checks(
            src, time_out, tl_out.things_out, tl_out.thing_motion_out, bg_out, draw_out, switches, device, motion_in=motion_in
        )

        unsure4 = final_out.unsure_mask4
        self.assertIsNotNone(unsure4)
        assert unsure4 is not None

        drawn_patch_hits = int(unsure4[50:62, 84:96].sum().item())
        unwarped_patch_hits = int(unsure4[50:62, 64:76].sum().item())
        phantom_k1_hits = int(unsure4[66:88, :].sum().item())

        self.assertGreater(
            drawn_patch_hits,
            0,
            "Station 7 unsure_mask4 missed warped Step 4 `unknown` patch at x_0 + 20 in [84, 96)!",
        )
        self.assertEqual(
            unwarped_patch_hits,
            0,
            f"Station 7 unsure_mask4 left {unwarped_patch_hits} unwarped Step 4 `unknown` pixels at x_0 in [64, 76)!",
        )
        self.assertEqual(
            phantom_k1_hits,
            0,
            f"Station 7 unsure_mask4 leaked {phantom_k1_hits} phantom `unknown` pixels from unused k+1 patch!",
        )

        # Same-input negative control: raw unwarped `k | k+1` unknown OR-union fails alignment by 20 px and leaks k+1!
        raw_unk_union = tl_out.frames[1].unknown | tl_out.frames[2].unknown
        raw_unk_cx_k = float(torch.nonzero(tl_out.frames[1].unknown[50:62, 60:80], as_tuple=True)[1].float().mean().item() + 60.0)
        self.assertGreaterEqual(abs(90.0 - raw_unk_cx_k), 18.0)
        self.assertEqual(int(raw_unk_union[50:62, 84:96].sum().item()), 0)
        self.assertGreater(int(raw_unk_union[68:84, 184:200].sum().item()), 0)


# ==============================================================================
# 3. [P1-TL3] Sub-Cell Touching Counter-Moving Thing-1 vs Thing-2 Motion Handoff
# ==============================================================================
class TestP1TL3SubCellCounterMovingHandoffIntoStation6(unittest.TestCase):
    def test_touching_counter_moving_things_mid_cell_cut_handoff_into_real_station6(self) -> None:
        """Two touching counter-moving objects cutting 2 full-px inside an 8-px (4x4 half-px) cell boundary -> real Station 6."""
        device = torch.device("cpu")
        # Full-res 96x192 -> half-res 48x96 -> cells 12x24 -> tiles 6x12.
        H, W = 48, 96
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 32
        bg_tex = _make_textured_surface(H4, W4, seed=3101, base=170.0, amp=45.0)
        t2_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=3102, base=820.0, amp=55.0)
        t1_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=3103, base=470.0, amp=55.0)

        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        for i in (0, 1, 2, 3):
            dt = i - 1
            dx_t2 = -8 * dt  # (-4, 0) half-px per frame
            dx_t1 = +8 * dt  # (+4, 0) half-px per frame
            m2 = torch.zeros((H4, W4), dtype=torch.bool)
            m1 = torch.zeros((H4, W4), dtype=torch.bool)
            m2[24:72, 32 + dx_t2 : 82 + dx_t2] = True
            m1[24:72, 82 + dx_t1 : 136 + dx_t1] = True
            tex2_i = _shift_from_master(t2_master, pad, dx_t2, 0, H4, W4)
            tex1_i = _shift_from_master(t1_master, pad, dx_t1, 0, H4, W4)
            Y_i = torch.where(m1, tex1_i, bg_tex)
            Y_i = torch.where(m2, tex2_i, Y_i)
            frames[i] = (Y_i, UV, ops.half_frame(Y_i, UV))

        def _cell_motion_for_frame(i: int, sign: float) -> torch.Tensor:
            dt = i - 1
            dx_t2 = -8 * dt
            dx_t1 = +8 * dt
            m2 = torch.zeros((H4, W4), dtype=torch.float32)
            m1 = torch.zeros((H4, W4), dtype=torch.float32)
            m2[24:72, 32 + dx_t2 : 82 + dx_t2] = 1.0
            m1[24:72, 82 + dx_t1 : 136 + dx_t1] = 1.0
            m1 = m1 * (1.0 - m2)
            cov2 = Fn.avg_pool2d(m2[None, None], 8, 8)[0, 0]
            cov1 = Fn.avg_pool2d(m1[None, None], 8, 8)[0, 0]
            V = torch.zeros((3, HC, WC), dtype=torch.float32)
            V[0] = torch.where(cov1 >= 0.5, sign * 4.0, V[0])
            V[0] = torch.where(cov2 >= 0.5, sign * (-4.0), V[0])
            return V

        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        ones_tr = torch.ones((HC, WC), dtype=torch.float32)
        for p in (0, 1, 2):
            raw_pairs[p] = (_cell_motion_for_frame(p, +1.0), _cell_motion_for_frame(p + 1, -1.0))
            trust_pairs[p] = (ones_tr.clone(), ones_tr.clone())

        self.assertTrue((raw_pairs[1][0][0, 3:9, 9] == -4.0).all().item())
        self.assertTrue((raw_pairs[1][0][0, 3:9, 10] == +4.0).all().item())

        z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)
        src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
        time_out = contracts.TimeOutput(
            pair_k=1,
            s_requested=0.5,
            s_eff=0.5,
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
            walls={i: (z_cam.clone(), z_cam.clone()) for i in (0, 1, 2, 3)},
            camera_status={i: "stored_cam" for i in (0, 1, 2, 3)},
        )

        tl_out = tl.run_things_lite_stations34(
            src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
        )

        f1 = tl_out.frames[1]
        tid_left = int(torch.mode(f1.thing_id[4:8, 6].reshape(-1)).values.item())
        tid_right = int(torch.mode(f1.thing_id[4:8, 12].reshape(-1)).values.item())
        self.assertGreater(tid_left, 0)
        self.assertGreater(tid_right, 0)
        self.assertNotEqual(tid_left, tid_right)

        # 1) Step 4 sub-cell refinement assigns the 2-full-px strip x4 in [80, 82) (`xh = 40`) to Thing-2 (`tid_left`).
        strip_labels = f1.step4.label4[28:68, 80:82]
        strip_acc = float((strip_labels == tid_left).float().mean().item())
        self.assertGreaterEqual(
            strip_acc,
            0.95,
            f"Step 4 failed to refine sub-cell strip x4 in [80, 82) to Thing-2 (tid={tid_left}): acc={strip_acc:.3f}",
        )

        # 2) FrameThingMotion.ma / mb on `xh = 40` MUST carry Thing-2's (-4.0 / +4.0 half-px) vector!
        tm_k = tl_out.thing_motion_out.motions[1]
        ma_strip_vx = tm_k.ma[0, 14:34, 40]
        mb_strip_vx = tm_k.mb[0, 14:34, 40]
        self.assertLess(
            float((ma_strip_vx - (-4.0)).abs().max().item()),
            0.6,
            f"FrameThingMotion.ma on refined sub-cell strip xh=40 kept wrong/opposite motion: {ma_strip_vx.tolist()}",
        )
        self.assertLess(
            float((mb_strip_vx - (+4.0)).abs().max().item()),
            0.6,
            f"FrameThingMotion.mb on refined sub-cell strip xh=40 kept wrong/opposite motion: {mb_strip_vx.tolist()}",
        )

        # 3) Pipe straight into REAL `run_station6_drawing` at s = 0.5!
        fg_union_k = torch.zeros((H4, W4), dtype=torch.bool)
        fg_union_k[24:72, 32:136] = True
        bg_out = _make_stationary_bg_output(bg_tex, UV, fg_mask_k=fg_union_k)
        draw_exact = run_station6_drawing(
            src,
            time_out,
            motion_in,
            tl_out.things_out,
            tl_out.thing_motion_out,
            bg_out,
            {"soft_share": False, "outline_pull": False, "outline_smoothing": False},
            device,
        )
        gt_t2_s05 = _shift_from_master(t2_master, pad, -4, 0, H4, W4)
        t2_k_strip = frames[1][0][28:68, 80:82]  # bright Thing-2 strip (~820) torn into [84, 86) by naive opposite motion
        err_strip_drawn = float((draw_exact.O[28:68, 76:78] - gt_t2_s05[28:68, 76:78]).abs().mean().item())
        err_gap_vs_t2 = float((draw_exact.O[28:68, 84:86] - t2_k_strip).abs().mean().item())
        gap_mean_exact = float(draw_exact.O[28:68, 84:86].mean().item())
        self.assertLess(
            err_strip_drawn,
            15.0,
            f"Station 6 missing Thing-2 sub-cell strip at x4 in [76, 78): mean abs luma error={err_strip_drawn:.2f}",
        )
        # Under unmodified single-mask `station6_drawing.py`, touching `fg4_P` has no background gap between
        # diverging things at Frame k, so [84, 86) draws Thing-1 (~470) — NEVER torn bright Thing-2 (~820)!
        self.assertGreater(
            err_gap_vs_t2,
            250.0,
            f"Station 6 opposite-motion tearing pasted bright Thing-2 strip into [84, 86): dist_to_t2={err_gap_vs_t2:.2f}",
        )
        self.assertLess(
            gap_mean_exact,
            600.0,
            f"Station 6 [84, 86) luma={gap_mean_exact:.1f} contaminated by torn bright Thing-2 (~820)!",
        )

        draw_default = run_station6_drawing(
            src, time_out, motion_in, tl_out.things_out, tl_out.thing_motion_out, bg_out, {}, device
        )
        self.assertLess(
            float((draw_default.O[28:68, 76:78] - gt_t2_s05[28:68, 76:78]).abs().mean().item()),
            35.0,
            "Default-switches Station 6 tore Thing-2's sub-cell strip at [76, 78)!",
        )
        self.assertGreater(
            float((draw_default.O[28:68, 83:85] - t2_k_strip).abs().mean().item()),
            250.0,
            "Default-switches Station 6 leaked torn bright Thing-2 strip into [83, 85)!",
        )

        # 4) Mandatory same-input negative control (Rule 3):
        # Pre-fix unrefined cell motion puts Thing-1's (+4.0, -4.0) onto `xh in [40, 44)` (covering Thing-2's [80, 82) strip):
        # Station 6 misses exact source columns [80, 81] at [76, 78) (err > 15.0) AND rips bright Thing-2 (~820)
        # straight into [84, 86) with 0.0 error vs t2_k_strip!
        naive_ma_k = tm_k.ma.clone()
        naive_mb_k = tm_k.mb.clone()
        naive_ma_k[0, 12:36, 40:44] = +4.0
        naive_mb_k[0, 12:36, 40:44] = -4.0
        naive_tm_out = contracts.ThingMotionOutput(
            motions={
                1: contracts.FrameThingMotion(
                    frame_idx=1,
                    ma=naive_ma_k,
                    mb=naive_mb_k,
                    stiff_models=tm_k.stiff_models,
                    thrown_pct=tm_k.thrown_pct,
                ),
                2: tl_out.thing_motion_out.motions[2],
            }
        )
        draw_naive = run_station6_drawing(
            src,
            time_out,
            motion_in,
            tl_out.things_out,
            naive_tm_out,
            bg_out,
            {"soft_share": False, "outline_pull": False, "outline_smoothing": False},
            device,
        )
        self.assertGreater(
            float((draw_naive.O[28:68, 76:78] - gt_t2_s05[28:68, 76:78]).abs().mean().item()),
            15.0,
        )
        self.assertEqual(
            int(((draw_naive.idx[28:68, 76:78] % W4) >= 80).sum().item()),
            0,
            "Negative control expected naive unrefined motion to miss Thing-2 source columns [80, 81] at [76, 78)!",
        )
        # Naive opposite-motion handoff literally rips bright Thing-2 (~820) straight into [84, 86)!
        self.assertLess(
            float((draw_naive.O[28:68, 84:86] - t2_k_strip).abs().mean().item()),
            15.0,
        )
        self.assertGreater(
            float(draw_naive.O[28:68, 84:86].mean().item()),
            750.0,
        )


# ==============================================================================
# 4. [P2-TL5] Missing `wb_cell` with Present `v_b_cell` Global Camera Pan
# ==============================================================================
class TestP2TL5MissingWbCellWithPresentVbCell(unittest.TestCase):
    def test_camera_stop_frame_with_wb_none_estimates_backward_pan_from_vb_cell(self) -> None:
        """Whip-pan coming to rest at frame k (`wa_cell=0`, `wb_cell=None`, `v_b_cell` pan `(-6, 0)` + fg `(+6, 0)`).

        Backward background motion MUST be estimated from `v_b_cell` as `(-6, 0)` (NEVER treated as zero
        or `-wa_cell == 0`, which corrupts `cut_state.wb` and breaks Step 4 background matching on pixels
        occluded in `J4` and visible only in `K4`!).
        """
        # Full-res 128x192 -> half-res 64x96 -> cells 16x24 (384 cells).
        H, W = 64, 96
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 32
        bg_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=4201, base=230.0, amp=70.0)
        fg_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=4202, base=770.0, amp=75.0)

        # Frame k=1:
        #   - Forward k -> k+1: camera stationary (wa = (0, 0)), fg moves (-6.0, 0.0) half-px (-12 full-px)
        #     from x4 in [80, 112) to [68, 100) in J4 (OCCLUDING background strip x4 in [68, 80) in J4!).
        #   - Backward k -> k-1: camera panned (-6.0, 0.0) half-px (-12 full-px) in `v_b_cell` (`wb_cell=None`!),
        #     while fg moved (+6.0, 0.0) half-px (+12 full-px) to [92, 124) in K4 (leaving background strip
        #     x4 in [68, 80) -> shifted to [56, 68) in K4 100% UNOCCLUDED in K4!).
        fg_k = torch.zeros((H4, W4), dtype=torch.bool)
        fg_k[48:80, 80:112] = True
        fg_kp1 = torch.zeros((H4, W4), dtype=torch.bool)
        fg_kp1[48:80, 68:100] = True
        fg_km1 = torch.zeros((H4, W4), dtype=torch.bool)
        fg_km1[48:80, 92:124] = True

        bg_k = _shift_from_master(bg_master, pad, 0, 0, H4, W4)
        bg_kp1 = bg_k.clone()  # camera stationary k -> k+1
        bg_km1 = _shift_from_master(bg_master, pad, -12, 0, H4, W4)  # camera panned (-6, 0) half-px k -> k-1

        Y4 = torch.where(fg_k, _shift_from_master(fg_master, pad, 0, 0, H4, W4), bg_k)
        J4 = torch.where(fg_kp1, _shift_from_master(fg_master, pad, -12, 0, H4, W4), bg_kp1)
        K4 = torch.where(fg_km1, _shift_from_master(fg_master, pad, +12, 0, H4, W4), bg_km1)

        v_a_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_a_cell[0, 6:10, 10:14] = -6.0

        v_b_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_b_cell[0] = -6.0
        v_b_cell[0, 6:10, 10:14] = +6.0

        wa_zero = torch.zeros((2, HC, WC), dtype=torch.float32)
        trust = torch.ones((HC, WC), dtype=torch.float32)

        for case_name, wa_arg in (("wa_zero_wb_none", wa_zero), ("wa_none_wb_none", None)):
            with self.subTest(case=case_name):
                out = tl.run_things_lite_frame(
                    frame_idx=1,
                    Y4=Y4,
                    UV_half=UV,
                    I_half=ops.half_frame(Y4, UV),
                    v_a_cell=v_a_cell,
                    v_b_cell=v_b_cell,
                    wa_cell=wa_arg,
                    wb_cell=None,
                    trust_cell=trust,
                    J4=J4,
                    J_uv=UV,
                    J_half=ops.half_frame(J4, UV),
                    K4=K4,
                    K_uv=UV,
                    K_half=ops.half_frame(K4, UV),
                    tile_pool_cap_frac=1.0,
                )

                # 1) Backward camera motion `cut_state.wb` MUST be estimated from `v_b_cell` as ~ (-6.0, 0.0)!
                wb_med_x = float(out.cut_state.wb[0].median().item())
                self.assertAlmostEqual(
                    wb_med_x,
                    -6.0,
                    delta=0.25,
                    msg=f"{case_name}: cut_state.wb[0] median={wb_med_x:.3f} (treated wb_cell=None as 0/-wa instead of estimating -6.0 from v_b_cell!)",
                )

                # 2) Background strip `y4 in [52, 76), x4 in [70, 77)` (occluded in J4, unoccluded in K4 at [58, 65))
                #    MUST match K4 cleanly via estimated `wb = (-6.0, 0.0)` with ZERO false fg and ZERO false unknown!
                occ_in_j_bg = out.fg4_pre_pull[52:76, 70:77]
                unk_in_j_bg = out.unknown[52:76, 70:77]
                self.assertEqual(
                    int(occ_in_j_bg.sum().item()),
                    0,
                    f"{case_name}: {int(occ_in_j_bg.sum().item())} panning background pixels falsely marked fg when wb_cell=None!",
                )
                self.assertEqual(
                    int(unk_in_j_bg.sum().item()),
                    0,
                    f"{case_name}: {int(unk_in_j_bg.sum().item())} panning background pixels falsely marked unknown when wb_cell=None!",
                )

        # Mandatory same-input negative control (Rule 3):
        # Treating missing `wb_cell` as zero camera motion `(0, 0)` on the exact same `v_b_cell`
        # falsely classifies 100% of the (-6, 0) panning background as foreground (`is_thing`)!
        naive_zero_cam = tl.step1_thing_vs_scene(v_b_cell, torch.zeros_like(v_b_cell), None, trust)
        bg_cell_mask = torch.ones((HC, WC), dtype=torch.bool)
        bg_cell_mask[6:10, 10:14] = False
        self.assertEqual(
            int(naive_zero_cam.is_thing[bg_cell_mask].sum().item()),
            int(bg_cell_mask.sum().item()),
        )

    def test_backward_only_valid_vb_cell_with_nan_va_cell_and_wb_none(self) -> None:
        """When forward `v_a_cell` is unavailable (all-NaN at cut/end) and `wb_cell=None`, `v_b_cell` pan `(-6, 0)` must not mark bg as fg."""
        H, W = 64, 96
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4
        UV = torch.full((2, H, W), 512.0, dtype=torch.float32)

        pad = 32
        bg_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=4301, base=240.0, amp=70.0)
        fg_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=4302, base=760.0, amp=75.0)

        fg_k = torch.zeros((H4, W4), dtype=torch.bool)
        fg_k[48:80, 80:112] = True
        fg_km1 = torch.zeros((H4, W4), dtype=torch.bool)
        fg_km1[48:80, 92:124] = True

        Y4 = torch.where(
            fg_k,
            _shift_from_master(fg_master, pad, 0, 0, H4, W4),
            _shift_from_master(bg_master, pad, 0, 0, H4, W4),
        )
        K4 = torch.where(
            fg_km1,
            _shift_from_master(fg_master, pad, +12, 0, H4, W4),
            _shift_from_master(bg_master, pad, -12, 0, H4, W4),
        )

        v_a_nan = torch.full((2, HC, WC), float("nan"), dtype=torch.float32)
        v_b_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        v_b_cell[0] = -6.0
        v_b_cell[0, 6:10, 10:14] = +6.0
        trust = torch.ones((HC, WC), dtype=torch.float32)

        out = tl.run_things_lite_frame(
            frame_idx=1,
            Y4=Y4,
            UV_half=UV,
            I_half=ops.half_frame(Y4, UV),
            v_a_cell=v_a_nan,
            v_b_cell=v_b_cell,
            wa_cell=None,
            wb_cell=None,
            trust_cell=trust,
            J4=None,
            J_uv=None,
            J_half=None,
            K4=K4,
            K_uv=UV,
            K_half=ops.half_frame(K4, UV),
            tile_pool_cap_frac=1.0,
        )

        wb_med_x = float(out.cut_state.wb[0].median().item())
        self.assertAlmostEqual(
            wb_med_x,
            -6.0,
            delta=0.25,
            msg=f"Backward-only frame with wb_cell=None estimated cut_state.wb[0]={wb_med_x:.3f} instead of -6.0!",
        )
        bg_cell_mask = torch.ones((HC, WC), dtype=torch.bool)
        bg_cell_mask[6:10, 10:14] = False
        self.assertEqual(
            int(out.step1.is_thing[bg_cell_mask].sum().item()),
            0,
            "Panning background falsely marked as foreground when v_a_cell is NaN and wb_cell=None!",
        )
        self.assertGreater(float(out.fg4_pre_pull[fg_k].float().mean().item()), 0.90)


# ==============================================================================
# 5. [H-01] Zero-Motion Sharp 4:2:0 Chroma-Edge Co-Siting Residual & False Unknown
# ==============================================================================
def _bilinear_align_corners_false_sample(
    plane_chw: torch.Tensor,
    fx: torch.Tensor,
    fy: torch.Tensor,
    w4: int,
    h4: int,
) -> torch.Tensor:
    """Independent standard PyTorch bilinear `align_corners=False` sample at full-res `(fx, fy)`."""
    gx = (fx + 0.5) * (2.0 / float(w4)) - 1.0
    gy = (fy + 0.5) * (2.0 / float(h4)) - 1.0
    grid = torch.stack([gx, gy], dim=-1).reshape(1, 1, -1, 2)
    sampled = Fn.grid_sample(
        plane_chw[None],
        grid,
        mode="bilinear",
        padding_mode="border",
        align_corners=False,
    )
    return sampled[0, :, 0, :].reshape(plane_chw.shape[0], *fx.shape)


class TestH01ZeroMotionSharpChromaEdgeCoSiting(unittest.TestCase):
    def test_zero_motion_sharp_200code_chroma_edge_zero_false_unknown_and_sub_1code_residual(self) -> None:
        """Zero-motion (`v_a=v_b=wa=wb=0`, `I4==J4==K4`) sharp 200-code 4:2:0 chroma edge -> <1 code residual & 0 false unknown4."""
        device = torch.device("cpu")
        # Full-res 64x96 -> half-res 32x48 -> cells 8x12 -> tiles 4x6 (all exact multiples of 16).
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4

        # Sharp 200-code 4:2:0 chroma step edge between half-res column cx=19 (U=412) and cx+1=20 (U=612):
        #   - Odd full-res column  x4 = 2*cx + 1 = 39 lies immediately LEFT  of the chroma step.
        #   - Even full-res column x4 = 2*(cx+1) = 40 lies immediately RIGHT of the chroma step.
        # Both columns sit cleanly inside tile tx=2 (x4 in [32, 48)).
        cx = 19
        x4_odd = 2 * cx + 1   # 39
        x4_even = 2 * (cx + 1)  # 40

        UV_u_step = torch.full((2, H, W), 512.0, dtype=torch.float32)
        UV_u_step[0, :, : cx + 1] = 412.0
        UV_u_step[0, :, cx + 1 :] = 612.0

        # Mandatory same-input negative control (Rule 3):
        # Mismatched nearest-2x2 reference (`UV[y//2, x//2]`) vs bilinear `align_corners=False`
        # warped chroma at ZERO motion produces EXACTLY 50.0 codes (>= 50.0) of false residual
        # along BOTH odd column x4 = 2*cx + 1 = 39 and even column x4 = 2*(cx + 1) = 40!
        ys_col = torch.arange(8, H4 - 8, dtype=torch.int64)
        for col_x, col_tag in ((x4_odd, "odd_2cx_plus_1"), (x4_even, "even_2cx_plus_2")):
            xs_col = torch.full_like(ys_col, col_x)
            u_ref_nearest = UV_u_step[0, torch.div(ys_col, 2, rounding_mode="floor"), torch.div(xs_col, 2, rounding_mode="floor")]
            u_warped_bil = _bilinear_align_corners_false_sample(
                UV_u_step, xs_col.float(), ys_col.float(), W4, H4
            )[0]
            false_res_codes = (u_ref_nearest - u_warped_bil).abs()
            self.assertGreaterEqual(
                float(false_res_codes.min().item()),
                50.0,
                f"Negative control failed on {col_tag} (x4={col_x}): mismatched nearest-2x2 vs bilinear "
                f"align_corners=False residual was {float(false_res_codes.min().item()):.2f} (< 50.0 codes)!",
            )

        z_v = torch.zeros((2, HC, WC), dtype=torch.float32)
        z_tid = torch.zeros((HC, WC), dtype=torch.int64)
        unsure_cells = torch.zeros((HC, WC), dtype=torch.bool)
        unsure_cells[2:6, 4:6] = True
        trust_uncertain = torch.ones((HC, WC), dtype=torch.float32)
        trust_uncertain[2:6, 4:6] = 0.0

        # (A) Direct `step4_outline_refinement` sub-1.0-code residual gate on CONSTANT luma Y=500,
        #     flat V=512, and single-channel 200-code U step (412 -> 612) at ZERO motion!
        #     Setting `sc=1.0` and `threshold_scale = w_u / UNSEEN_NOISE_MULT` sets
        #     `unseen_thresh = 0.70` weighted codes == EXACTLY 1.0 raw U-code.
        #     True 4:2:0 co-siting yields ~0.0 residual (< 1.0 U-code) => 0 unknown4 pixels!
        Y4_flat = torch.full((H4, W4), 500.0, dtype=torch.float32)
        scale_1code = float(ops.FIELD_WT[1]) / float(tl.UNSEEN_NOISE_MULT)
        with self.subTest(case="sub_1code_U_step_const_Y500", api="step4_outline_refinement"):
            s4_sub1 = tl.step4_outline_refinement(
                Y4=Y4_flat,
                UV_half=UV_u_step,
                J4=Y4_flat,
                J_uv=UV_u_step,
                K4=Y4_flat,
                K_uv=UV_u_step,
                thing_id=z_tid,
                is_unsure=unsure_cells,
                ma_cell=z_v,
                mb_cell=z_v,
                wa_cell=z_v,
                wb_cell=z_v,
                sc=1.0,
                threshold_scale=scale_1code,
                tile_pool_cap_frac=1.0,
            )
            self.assertGreater(s4_sub1.active_tile_count, 0)
            self.assertEqual(s4_sub1.tile_overflow_count, 0)
            edge_unk_sub1 = int(s4_sub1.unknown4[16:48, x4_odd : x4_even + 1].sum().item())
            self.assertEqual(
                edge_unk_sub1,
                0,
                f"Zero-motion 200-code U step (constant Y=500) produced effective chroma residual >= 1.0 code: "
                f"{edge_unk_sub1} pixels on x4 in [{x4_odd}, {x4_even}] flagged unknown4=True!",
            )
            self.assertEqual(int(s4_sub1.unknown4.sum().item()), 0)
            self.assertEqual(int((s4_sub1.label4 != 0).sum().item()), 0)

        # (B) Default `threshold_scale=1.0` & natural `sc=6.0` (OWNER_P0['floor']) across ALL THREE
        #     public entrypoints (`step4_outline_refinement`, `run_things_lite_frame`,
        #     `run_things_lite_stations34`) on TWO zero-motion 200-code chroma-edge cases:
        #       Case 1: Constant luma Y=500 everywhere, sharp 200-code step on U (412->612) & V (612->412).
        #       Case 2: Sharp luma edge right on odd full-res column x4 = 2*cx + 1 = 39 (Y: 300 -> 500)
        #               paired with single-channel 200-code U step (412->612, flat V=512).
        UV_uv_step = UV_u_step.clone()
        UV_uv_step[1, :, : cx + 1] = 612.0
        UV_uv_step[1, :, cx + 1 :] = 412.0

        Y4_odd_edge = torch.full((H4, W4), 500.0, dtype=torch.float32)
        Y4_odd_edge[:, :x4_odd] = 300.0

        cases = (
            ("const_luma_Y500_UV_200code_step", Y4_flat, UV_uv_step),
            ("odd_col_luma_edge_U_200code_step", Y4_odd_edge, UV_u_step),
        )
        for case_name, Y_case, UV_case in cases:
            I_case = ops.half_frame(Y_case, UV_case)

            # 1. Direct `step4_outline_refinement` at natural sc = OWNER_P0["floor"] = 6.0, scale = 1.0
            with self.subTest(case=case_name, api="step4_outline_refinement"):
                s4 = tl.step4_outline_refinement(
                    Y4=Y_case,
                    UV_half=UV_case,
                    J4=Y_case,
                    J_uv=UV_case,
                    K4=Y_case,
                    K_uv=UV_case,
                    thing_id=z_tid,
                    is_unsure=unsure_cells,
                    ma_cell=z_v,
                    mb_cell=z_v,
                    wa_cell=z_v,
                    wb_cell=z_v,
                    sc=float(ops.OWNER_P0["floor"]),
                    threshold_scale=1.0,
                    tile_pool_cap_frac=1.0,
                )
                self.assertGreater(s4.active_tile_count, 0)
                self.assertEqual(s4.tile_overflow_count, 0)
                self.assertEqual(
                    int(s4.unknown4.sum().item()),
                    0,
                    f"{case_name} (step4_outline_refinement): {int(s4.unknown4.sum().item())} false "
                    f"unknown4=True pixels on zero-motion sharp 200-code chroma edge!",
                )

            # 2. End-to-end `run_things_lite_frame` (sc estimated automatically from I==J==K)
            with self.subTest(case=case_name, api="run_things_lite_frame"):
                fr_out = tl.run_things_lite_frame(
                    frame_idx=1,
                    Y4=Y_case,
                    UV_half=UV_case,
                    I_half=I_case,
                    v_a_cell=z_v,
                    v_b_cell=z_v,
                    wa_cell=z_v,
                    wb_cell=z_v,
                    trust_cell=trust_uncertain,
                    J4=Y_case,
                    J_uv=UV_case,
                    J_half=I_case,
                    K4=Y_case,
                    K_uv=UV_case,
                    K_half=I_case,
                    tile_pool_cap_frac=1.0,
                )
                self.assertGreater(fr_out.step4.active_tile_count, 0)
                self.assertEqual(fr_out.step4.tile_overflow_count, 0)
                self.assertEqual(
                    int(fr_out.unknown.sum().item()),
                    0,
                    f"{case_name} (run_things_lite_frame): {int(fr_out.unknown.sum().item())} false "
                    f"unknown4=True pixels on zero-motion sharp 200-code chroma edge!",
                )

            # 3. End-to-end `run_things_lite_stations34` across identical 3-frame stencil {0, 1, 2}
            with self.subTest(case=case_name, api="run_things_lite_stations34"):
                frames = {i: (Y_case, UV_case, I_case) for i in (0, 1, 2)}
                z_raw = torch.zeros((3, HC, WC), dtype=torch.float32)
                raw_pairs = {0: (z_raw.clone(), z_raw.clone()), 1: (z_raw.clone(), z_raw.clone())}
                trust_pairs = {
                    0: (trust_uncertain.clone(), trust_uncertain.clone()),
                    1: (trust_uncertain.clone(), trust_uncertain.clone()),
                }
                src = _MockFrameSource(frames, raw_pairs, trust_pairs=trust_pairs)
                time_out = contracts.TimeOutput(
                    pair_k=1,
                    s_requested=0.5,
                    s_eff=0.5,
                    mirrored=False,
                    base_frame_idx=1,
                    passthrough_frame_idx=None,
                    clock_state="locked",
                    tolerance_ms=1.0,
                    film_hz=24.0,
                    stencil_indices=(0, 1, 2),
                )
                motion_in = contracts.MotionInOutput(
                    motion_source="raw",
                    opt4_active=False,
                    opt4_scale=1.0,
                    opt4_hold=False,
                    raw_pairs=raw_pairs,
                    trust_pairs=trust_pairs,
                    walls={i: (z_v.clone(), z_v.clone()) for i in (0, 1, 2)},
                    camera_status={i: "stored_cam" for i in (0, 1, 2)},
                )
                st_out = tl.run_things_lite_stations34(
                    src, time_out, motion_in, switches={}, device=device, tile_pool_cap_frac=1.0
                )
                self.assertGreater(st_out.frames[1].step4.active_tile_count, 0)
                self.assertEqual(
                    int(st_out.frames[1].unknown.sum().item()),
                    0,
                    f"{case_name} (run_things_lite_stations34): {int(st_out.frames[1].unknown.sum().item())} "
                    f"false unknown4=True pixels on zero-motion sharp 200-code chroma edge!",
                )

    def test_boundary_outline_tile_and_exact_integer_chroma_shift_zero_false_unknown(self) -> None:
        """Natural boundary outline tile (all cells trusted) AND exact integer chroma shift (`+4` half-px = `+8` full-px) produce 0 false unknown4."""
        H, W = 32, 48
        H4, W4 = 2 * H, 2 * W
        HC, WC = H // 4, W // 4

        # (a) Natural boundary outline tile (trust=1.0 everywhere, zero synthetic is_unsure):
        #     Static textured background (eliminates flat-luma aperture ties with moving fg) has a sharp
        #     200-code single-channel U step (412 -> 612, flat V=512) at x_h = 20 (x4 = 39 | 40) inside
        #     tile tx=2 (x4 in [32, 48)); a moving foreground block at x4 in [48, 80) activates tile tx=2
        #     naturally as a boundary outline tile.
        with self.subTest(case="natural_boundary_outline_tile"):
            bg_Y = _make_textured_surface(H4, W4, seed=5100, base=460.0, amp=65.0)
            bg_UV = torch.full((2, H, W), 512.0, dtype=torch.float32)
            bg_UV[0, :, :20] = 412.0
            bg_UV[0, :, 20:] = 612.0

            pad = 24
            fg_master = _make_textured_surface(H4 + 2 * pad, W4 + 2 * pad, seed=5101, base=820.0, amp=60.0)
            fg_uv = torch.full((2, H, W), 512.0, dtype=torch.float32)

            def _compose(sh_full: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
                m4 = torch.zeros((H4, W4), dtype=torch.bool)
                m4[16:48, 48 + sh_full : 80 + sh_full] = True
                mh = torch.zeros((H, W), dtype=torch.bool)
                mh[8:24, 24 + sh_full // 2 : 40 + sh_full // 2] = True
                Y_i = torch.where(m4, _shift_from_master(fg_master, pad, sh_full, 0, H4, W4), bg_Y)
                UV_i = torch.where(mh[None], fg_uv, bg_UV)
                return Y_i, UV_i, ops.half_frame(Y_i, UV_i)

            Y_k, UV_k, I_k = _compose(0)
            Y_n, UV_n, I_n = _compose(+8)
            Y_p, UV_p, I_p = _compose(-8)

            v_a = torch.zeros((2, HC, WC), dtype=torch.float32)
            v_b = torch.zeros((2, HC, WC), dtype=torch.float32)
            v_a[0, 2:6, 6:10] = +4.0
            v_b[0, 2:6, 6:10] = -4.0
            z_cam = torch.zeros((2, HC, WC), dtype=torch.float32)
            ones_tr = torch.ones((HC, WC), dtype=torch.float32)

            out = tl.run_things_lite_frame(
                frame_idx=1,
                Y4=Y_k,
                UV_half=UV_k,
                I_half=I_k,
                v_a_cell=v_a,
                v_b_cell=v_b,
                wa_cell=z_cam,
                wb_cell=z_cam,
                trust_cell=ones_tr,
                J4=Y_n,
                J_uv=UV_n,
                J_half=I_n,
                K4=Y_p,
                K_uv=UV_p,
                K_half=I_p,
                tile_pool_cap_frac=1.0,
            )
            self.assertTrue(
                bool(out.step4.active_tile_mask[1:3, 2].all().item()),
                "Precondition failed: boundary outline tile tx=2 covering static chroma edge was not active!",
            )
            # Inspect static zero-motion chroma edge strip [16:48, 36:44) (strictly >=4 px left of moving fg at x4=48)
            static_edge_unk = int(out.unknown[16:48, 36:44].sum().item())
            static_edge_fg = int(out.fg4_pre_pull[16:48, 36:44].sum().item())
            self.assertEqual(
                static_edge_unk,
                0,
                f"Natural boundary outline tile marked {static_edge_unk} static chroma-edge pixels as unknown4=True!",
            )
            self.assertEqual(
                static_edge_fg,
                0,
                f"Natural boundary outline tile misclassified {static_edge_fg} static chroma-edge pixels as fg!",
            )

        # (b) Exact integer chroma-step rigid pan (+4.0 half-px == +8 full-px == +4 exact chroma samples):
        #     Defeats any zero-motion-only shortcut; true 4:2:0 co-siting still produces < 1.0 U-code residual!
        with self.subTest(case="exact_integer_chroma_shift_pan"):
            Y4_flat = torch.full((H4, W4), 500.0, dtype=torch.float32)
            UV_0 = torch.full((2, H, W), 512.0, dtype=torch.float32)
            UV_0[0, :, :20] = 412.0
            UV_0[0, :, 20:] = 612.0
            # J moves right by +4 chroma px (so J[:, x+4] == UV_0[:, x]); K moves left by -4 chroma px
            UV_j = torch.full((2, H, W), 512.0, dtype=torch.float32)
            UV_j[0, :, :24] = 412.0
            UV_j[0, :, 24:] = 612.0
            UV_k_prev = torch.full((2, H, W), 512.0, dtype=torch.float32)
            UV_k_prev[0, :, :16] = 412.0
            UV_k_prev[0, :, 16:] = 612.0

            wa_pan = torch.zeros((2, HC, WC), dtype=torch.float32)
            wb_pan = torch.zeros((2, HC, WC), dtype=torch.float32)
            wa_pan[0] = +4.0
            wb_pan[0] = -4.0
            unsure_mid = torch.zeros((HC, WC), dtype=torch.bool)
            unsure_mid[2:6, 4:6] = True
            scale_1code = float(ops.FIELD_WT[1]) / float(tl.UNSEEN_NOISE_MULT)

            s4_pan = tl.step4_outline_refinement(
                Y4=Y4_flat,
                UV_half=UV_0,
                J4=Y4_flat,
                J_uv=UV_j,
                K4=Y4_flat,
                K_uv=UV_k_prev,
                thing_id=torch.zeros((HC, WC), dtype=torch.int64),
                is_unsure=unsure_mid,
                ma_cell=wa_pan,
                mb_cell=wb_pan,
                wa_cell=wa_pan,
                wb_cell=wb_pan,
                sc=1.0,
                threshold_scale=scale_1code,
                tile_pool_cap_frac=1.0,
            )
            self.assertGreater(s4_pan.active_tile_count, 0)
            self.assertEqual(s4_pan.tile_overflow_count, 0)
            self.assertEqual(
                int(s4_pan.unknown4[16:48, 36:44].sum().item()),
                0,
                f"Exact +4-chroma-pixel rigid pan on sharp 200-code U step produced residual >= 1.0 code: "
                f"{int(s4_pan.unknown4[16:48, 36:44].sum().item())} unknown4 pixels!",
            )


# ==============================================================================
# 6. [H-04] `isolated_pixel_cleanup` Sparse Memory Bound & Bit-Exact Parity
# ==============================================================================
def _iter_tensors(obj: Any) -> List[torch.Tensor]:
    out: List[torch.Tensor] = []
    if isinstance(obj, torch.Tensor):
        out.append(obj)
    elif isinstance(obj, (tuple, list)):
        for item in obj:
            out.extend(_iter_tensors(item))
    elif isinstance(obj, dict):
        for item in obj.values():
            out.extend(_iter_tensors(item))
    return out


class _TensorAllocMonitor(TorchFunctionMode):
    """Deterministic PyTorch CPU tensor allocation monitor (zero OS/RSS flakiness)."""

    def __init__(self) -> None:
        super().__init__()
        self.max_tensor_numel: int = 0
        self.max_tensor_bytes: int = 0
        self.max_tensor_shape: Tuple[int, ...] = ()
        self.max_tensor_dtype: Optional[torch.dtype] = None
        self.total_new_storage_bytes: int = 0

    def __torch_function__(self, func: Any, types: Any, args: Any = (), kwargs: Any = None) -> Any:
        if kwargs is None:
            kwargs = {}
        in_ptrs = {int(t.untyped_storage().data_ptr()) for t in _iter_tensors((args, kwargs))}
        out = func(*args, **kwargs)
        seen_out_ptrs = set()
        for t in _iter_tensors(out):
            n = int(t.numel())
            b = n * int(t.element_size())
            if n > self.max_tensor_numel:
                self.max_tensor_numel = n
                self.max_tensor_shape = tuple(int(s) for s in t.shape)
                self.max_tensor_dtype = t.dtype
            if b > self.max_tensor_bytes:
                self.max_tensor_bytes = b
            ptr = int(t.untyped_storage().data_ptr())
            if ptr not in in_ptrs and ptr not in seen_out_ptrs:
                seen_out_ptrs.add(ptr)
                self.total_new_storage_bytes += int(t.untyped_storage().nbytes())
        return out


def _ref_isolated_pixel_cleanup(
    labels: torch.Tensor,
    active_mask: Optional[torch.Tensor] = None,
) -> Tuple[torch.Tensor, int]:
    """Independent pixel-by-pixel geometric reference for Entry #25 #1 isolated-pixel-only cleanup."""
    h, w = int(labels.shape[0]), int(labels.shape[1])
    grid = labels.to(torch.int64).tolist()
    act = active_mask.bool().tolist() if active_mask is not None else None
    n8 = list(ops.N8)

    # Mark every pixel participating in any 3-pixel smooth chain A - B - C with (A-B).(C-B) < 0
    in_chain = [[False] * w for _ in range(h)]
    obtuse_pairs = [
        (d1, d2)
        for i, d1 in enumerate(n8)
        for d2 in n8[i + 1 :]
        if (d1[0] * d2[0] + d1[1] * d2[1]) < 0
    ]
    for by in range(h):
        for bx in range(w):
            lb = grid[by][bx]
            for (dy1, dx1), (dy2, dx2) in obtuse_pairs:
                ay, ax = by + dy1, bx + dx1
                cy, cx = by + dy2, bx + dx2
                if 0 <= ay < h and 0 <= ax < w and 0 <= cy < h and 0 <= cx < w:
                    if grid[ay][ax] == lb and grid[cy][cx] == lb:
                        in_chain[ay][ax] = True
                        in_chain[by][bx] = True
                        in_chain[cy][cx] = True

    out = [row[:] for row in grid]
    removed = 0
    for y in range(h):
        for x in range(w):
            if in_chain[y][x]:
                continue
            if act is not None and not act[y][x]:
                continue
            removed += 1
            cur = grid[y][x]
            counts: Dict[int, int] = {}
            first_slot: Dict[int, int] = {}
            for slot_i, (dy, dx) in enumerate(n8):
                ny, nx = y + dy, x + dx
                if 0 <= ny < h and 0 <= nx < w:
                    v = grid[ny][nx]
                    if v >= 0 and v != cur:
                        counts[v] = counts.get(v, 0) + 1
                        if v not in first_slot:
                            first_slot[v] = slot_i
            if not counts:
                out[y][x] = 0
            else:
                best_v = max(
                    counts.keys(),
                    key=lambda v: (counts[v], 1 if v == 0 else 0, -first_slot[v]),
                )
                out[y][x] = best_v

    return torch.tensor(out, dtype=torch.int64, device=labels.device), removed


def _naive_dense_8x8_replacement(lbl: torch.Tensor, isolated: torch.Tensor) -> torch.Tensor:
    """Same-input negative control reproducing dense `(8, 8, H, W)` + `(8, H, W)` int64 replacement."""
    h, w = lbl.shape
    padded = Fn.pad(lbl[None, None], (1, 1, 1, 1), mode="constant", value=tl.ISOLATED_SENTINEL)[0, 0]
    nb_stack = torch.stack(
        [padded[1 + dy : 1 + dy + h, 1 + dx : 1 + dx + w] for dy, dx in ops.N8],
        dim=0,
    )
    valid_nb = (nb_stack >= 0) & (nb_stack != lbl[None])
    eq = (nb_stack[:, None] == nb_stack[None, :]) & valid_nb[:, None] & valid_nb[None, :]
    counts = eq.sum(dim=1)
    is_zero_bonus = ((nb_stack == 0) & valid_nb).long()
    score = counts * 4 + is_zero_bonus * 2 + valid_nb.long()
    best_slot = score.argmax(dim=0)
    best_lbl = nb_stack.gather(0, best_slot[None])[0]
    has_rep = valid_nb.any(dim=0)
    replacement = torch.where(has_rep, best_lbl, torch.zeros_like(lbl))
    return torch.where(isolated, replacement, lbl)


def _naive_3x3_majority_binary(mask: torch.Tensor) -> torch.Tensor:
    """Same-input negative control: naive 3x3 majority filter (>= 5 of 9 pixels)."""
    s = Fn.avg_pool2d(mask[None, None].float(), kernel_size=3, stride=1, padding=1)[0, 0] * 9.0
    return s >= 4.5


class TestH04IsolatedPixelCleanupSparseMemoryAndParity(unittest.TestCase):
    def test_isolated_pixel_cleanup_large_720x1280_no_dense_8x8_explosion_and_thin_lines_intact(self) -> None:
        """On 720x1280 with sparse isolated pixels + 1px/2px thin lines (0/45/90/135 deg), NO dense `(8,8,H,W)` or `(8,H,W)` allocation."""
        H4, W4 = 720, 1280
        N = H4 * W4
        labels_clean = torch.zeros((H4, W4), dtype=torch.int64)
        thin_1px_mask = torch.zeros((H4, W4), dtype=torch.bool)
        thin_2px_mask = torch.zeros((H4, W4), dtype=torch.bool)

        # Solid thing blocks
        labels_clean[480:640, 880:1120] = 7
        labels_clean[480:640, 100:260] = 13

        # 1-px thin lines at 0, 45, 90, 135 degrees (length 120 px each)
        labels_clean[80, 100:220] = 7
        thin_1px_mask[80, 100:220] = True

        labels_clean[120:240, 320] = 7
        thin_1px_mask[120:240, 320] = True

        for k in range(120):
            labels_clean[120 + k, 420 + k] = 7
            thin_1px_mask[120 + k, 420 + k] = True
            labels_clean[240 - k, 620 + k] = 7
            thin_1px_mask[240 - k, 620 + k] = True

        # 2-px thin lines at 0, 45, 90, 135 degrees (length 120 px each)
        labels_clean[320:322, 100:220] = 13
        thin_2px_mask[320:322, 100:220] = True

        labels_clean[340:460, 320:322] = 13
        thin_2px_mask[340:460, 320:322] = True

        for k in range(120):
            labels_clean[300 + k, 820 + k : 822 + k] = 13
            thin_2px_mask[300 + k, 820 + k : 822 + k] = True
            labels_clean[420 - k, 1020 + k : 1022 + k] = 13
            thin_2px_mask[420 - k, 1020 + k : 1022 + k] = True

        # Inject sparse truly isolated pixels (1-px speckles including corners/edges, holes, 2-px pairs, 3-px L-blob)
        labels_iso = labels_clean.clone()
        iso_coords: List[Tuple[int, int, int]] = [
            (0, 0, 9),
            (0, W4 - 1, 9),
            (H4 - 1, 0, 9),
            (H4 - 1, W4 - 1, 9),
            (0, 500, 9),
            (H4 - 1, 500, 9),
        ]
        # 40 interior 1-px speckles on scene
        for idx in range(40):
            r = 40 + (idx // 8) * 12
            c = 800 + (idx % 8) * 40
            iso_coords.append((r, c, 9))
        # 16 interior 1-px scene holes inside thing 7
        for idx in range(16):
            r = 500 + (idx // 4) * 20
            c = 900 + (idx % 4) * 40
            iso_coords.append((r, c, 0))
        # 8 interior 1-px foreign speckles inside thing 13
        for idx in range(8):
            r = 500 + (idx // 4) * 30
            c = 120 + (idx % 4) * 30
            iso_coords.append((r, c, 99))
        # Isolated 2-px pairs (H, V, diag) + 3-px 1-step 90-deg L-blob
        iso_coords.extend([
            (680, 100, 9), (680, 101, 9),
            (680, 200, 9), (681, 200, 9),
            (680, 300, 9), (681, 301, 9),
            (680, 400, 9), (680, 401, 9), (681, 400, 9),
        ])
        for r, c, val in iso_coords:
            labels_iso[r, c] = val
        expected_removed = len(iso_coords)

        # Baseline zero-isolated run on exact same 720x1280 grid (isolates replacement-path allocation delta!)
        mon_zero = _TensorAllocMonitor()
        with mon_zero:
            out_zero, rem_zero = tl.isolated_pixel_cleanup(labels_clean)
        self.assertEqual(rem_zero, 0)
        self.assertTrue(torch.equal(out_zero, labels_clean))

        # Sparse-isolated run on 720x1280 monitored with deterministic TorchFunctionMode + tracemalloc
        tracemalloc.start()
        try:
            mon_iso = _TensorAllocMonitor()
            with mon_iso:
                out_iso, rem_iso = tl.isolated_pixel_cleanup(labels_iso)
            _, py_peak_bytes = tracemalloc.get_traced_memory()
        finally:
            tracemalloc.stop()

        # 1. Exact removal count, 100% sparse cleanup accuracy, and ZERO thin-line erosion!
        self.assertEqual(rem_iso, expected_removed)
        self.assertTrue(
            torch.equal(out_iso[thin_1px_mask], labels_clean[thin_1px_mask]),
            "1-px thin lines (0/45/90/135 deg) were eroded by isolated_pixel_cleanup!",
        )
        self.assertTrue(
            torch.equal(out_iso[thin_2px_mask], labels_clean[thin_2px_mask]),
            "2-px thin lines (0/45/90/135 deg) were eroded by isolated_pixel_cleanup!",
        )
        self.assertTrue(
            torch.equal(out_iso, labels_clean),
            "isolated_pixel_cleanup did not cleanly restore sparse isolated speckles/pairs/L-blob to neighbors!",
        )

        # 2. Mandatory same-input negative controls (Rule 3) — executed BEFORE failing memory bounds so
        #    both hazards are verified real even during the pre-fix RED run!
        #    (a) Dense (8,8,H4,W4) replacement on the EXACT same 720x1280 grid allocates >= 64*N elements
        #        (>= 56 MiB single tensor) and > 200 MiB total tensor storage!
        iso_mask = labels_iso != labels_clean
        mon_dense = _TensorAllocMonitor()
        with mon_dense:
            out_dense = _naive_dense_8x8_replacement(labels_iso, iso_mask)
        self.assertTrue(torch.equal(out_dense, out_iso))
        self.assertGreaterEqual(mon_dense.max_tensor_numel, 64 * N)
        self.assertGreaterEqual(mon_dense.max_tensor_bytes, 56 * 1024 * 1024)
        self.assertGreater(mon_dense.total_new_storage_bytes, 200 * 1024 * 1024)

        #    (b) Naive 3x3 majority filter on the EXACT same 720x1280 thin-line mask destroys 100% of 1-px lines!
        maj_after = _naive_3x3_majority_binary(labels_clean > 0)
        survived_1px = int(maj_after[thin_1px_mask].sum().item())
        self.assertEqual(
            survived_1px,
            0,
            f"Negative control failed: naive 3x3 majority preserved {survived_1px} 1-px thin-line pixels!",
        )

        # 3. Strict sparse allocation bounds (catches dense (8,8,H4,W4) AND (8,H4,W4) allocations deterministically!)
        with self.subTest(bound="max_tensor_numel_lt_8HW"):
            self.assertLess(
                mon_iso.max_tensor_numel,
                8 * N,
                f"Dense tensor explosion in isolated_pixel_cleanup on {H4}x{W4}: allocated tensor of shape "
                f"{mon_iso.max_tensor_shape} ({mon_iso.max_tensor_dtype}, numel={mon_iso.max_tensor_numel:,} >= 8*H*W={8 * N:,})!",
            )
        with self.subTest(bound="max_tensor_bytes_lt_16MiB"):
            self.assertLess(
                mon_iso.max_tensor_bytes,
                16 * 1024 * 1024,
                f"Single tensor allocation {mon_iso.max_tensor_bytes / (1024 * 1024):.2f} MiB "
                f"(shape={mon_iso.max_tensor_shape}, dtype={mon_iso.max_tensor_dtype}) exceeded 16 MiB sparse cap!",
            )
        replacement_delta_bytes = mon_iso.total_new_storage_bytes - mon_zero.total_new_storage_bytes
        with self.subTest(bound="replacement_delta_lt_16MiB"):
            self.assertLess(
                replacement_delta_bytes,
                16 * 1024 * 1024,
                f"Replacement path allocated {replacement_delta_bytes / (1024 * 1024):.2f} MiB extra tensor storage "
                f"on {expected_removed} sparse isolated pixels (must be < 16 MiB, not dense > 200 MiB)!",
            )
        self.assertLess(py_peak_bytes, 16 * 1024 * 1024)

    def test_isolated_pixel_cleanup_bit_exact_parity_vs_independent_reference_and_unknown4_preserved(self) -> None:
        """Exact 0.0 bit-identical parity vs independent geometric reference + `unknown4=True` preservation in real Step 4."""
        # (A) Packed 48x64 multi-label edge-case showcase (thin lines, corners, staircases, ties, large int64 IDs, borders)
        H_s, W_s = 48, 64
        big_id = (1 << 42) + 7  # > 2^24 float32 precision boundary
        lbl = torch.zeros((H_s, W_s), dtype=torch.int64)

        # 1-px thin lines (0/45/90/135 deg) + 2-px horizontal bar
        lbl[4, 4:18] = 5
        lbl[8:22, 4] = 5
        for k in range(10):
            lbl[8 + k, 12 + k] = 5
            lbl[17 - k, 26 + k] = 5
        lbl[22:24, 4:18] = big_id

        # 90-deg L-corner of arm length 2 (preserved!) vs 3-px 1-step L-blob (removed!)
        lbl[4, 44:47] = 7
        lbl[4:7, 44] = 7
        lbl[4, 54] = 7
        lbl[4, 55] = 7
        lbl[5, 54] = 7

        # 1-px arbitrary-angle staircase (obtuse 135-deg bends -> preserved!)
        for sx, sy in ((30, 6), (31, 6), (32, 7), (33, 7), (34, 8), (35, 8)):
            lbl[sy, sx] = 11

        # 1-px speckles on borders, corners, interior + 2-px pairs (H, V, diag)
        for r, c in ((0, 0), (0, W_s - 1), (H_s - 1, 0), (H_s - 1, W_s - 1), (0, 20), (H_s - 1, 20)):
            lbl[r, c] = 9
        lbl[30, 6] = 9
        lbl[30, 7] = 9
        lbl[34, 6] = 9
        lbl[35, 6] = 9
        lbl[38, 6] = 9
        lbl[39, 7] = 9

        # Multi-label neighborhood tie-break test patches (each centered inside its own 3x3 patch):
        # 1. Clear majority: 5 x big_id vs 3 x 13 around isolated 99 -> big_id MUST win!
        lbl[28:31, 20:23] = big_id
        lbl[30, 20:23] = 13
        lbl[29, 21] = 99

        # 2. Exact 4-vs-4 tie between scene (0) and nonzero (13) around isolated 99 -> scene (0) MUST win!
        lbl[28:31, 30:33] = 0
        lbl[28, 30:33] = 13
        lbl[29, 30] = 13
        lbl[29, 31] = 99

        # 3. Exact 4-vs-4 tie between two nonzero labels (13 vs 7) around isolated 99 -> first N8 slot (13) MUST win!
        lbl[28:31, 40:43] = 7
        lbl[28, 40:43] = 13
        lbl[29, 40] = 13
        lbl[29, 41] = 99

        # Check full mask, partial active_mask, degenerate 1x1 / 2x2, and seeded random multi-label grids
        partial_act = torch.zeros((H_s, W_s), dtype=torch.bool)
        partial_act[:, : W_s // 2] = True

        g = torch.Generator(device="cpu").manual_seed(4041)
        rand_lbl = torch.randint(0, 5, (32, 40), generator=g, dtype=torch.int64)
        rand_act = torch.rand((32, 40), generator=g) > 0.35

        parity_cases = (
            ("showcase_full", lbl, None),
            ("showcase_partial_active", lbl, partial_act),
            ("degenerate_1x1", torch.tensor([[5]], dtype=torch.int64), None),
            ("degenerate_2x2", torch.tensor([[1, 2], [3, 4]], dtype=torch.int64), None),
            ("random_32x40_full", rand_lbl, None),
            ("random_32x40_partial", rand_lbl, rand_act),
        )
        for name, grid_in, act_in in parity_cases:
            with self.subTest(parity_case=name):
                ref_out, ref_rem = _ref_isolated_pixel_cleanup(grid_in, active_mask=act_in)
                got_out, got_rem = tl.isolated_pixel_cleanup(grid_in, active_mask=act_in)
                self.assertEqual(got_rem, ref_rem, f"{name}: removed count mismatch got={got_rem} vs ref={ref_rem}")
                self.assertTrue(
                    torch.equal(got_out, ref_out),
                    f"{name}: isolated_pixel_cleanup differed from independent geometric reference!",
                )

        # (B) Real `step4_outline_refinement` seam: `unknown4=True` MUST be preserved even when
        #     isolated_pixel_cleanup cleans an isolated unseen pixel's label, AND no dense (8,8,H4,W4)
        #     or (8,H4,W4) allocation occurs inside Step 4!
        H_s4, W_s4 = 128, 192
        H4_s4, W4_s4 = 2 * H_s4, 2 * W_s4  # 256 x 384
        HC_s4, WC_s4 = H_s4 // 4, W_s4 // 4
        UV_s4 = torch.full((2, H_s4, W_s4), 512.0, dtype=torch.float32)

        pad = 24
        bg_s4 = _make_textured_surface(H4_s4, W4_s4, seed=6201, base=200.0, amp=40.0)
        fg_master = _make_textured_surface(H4_s4 + 2 * pad, W4_s4 + 2 * pad, seed=6202, base=740.0, amp=45.0)

        fg_k = torch.zeros((H4_s4, W4_s4), dtype=torch.bool)
        fg_k[96:160, 144:208] = True
        fg_n = torch.zeros((H4_s4, W4_s4), dtype=torch.bool)
        fg_n[96:160, 152:216] = True
        fg_p = torch.zeros((H4_s4, W4_s4), dtype=torch.bool)
        fg_p[96:160, 136:200] = True

        Y4_s4 = torch.where(fg_k, _shift_from_master(fg_master, pad, 0, 0, H4_s4, W4_s4), bg_s4)
        J4_s4 = torch.where(fg_n, _shift_from_master(fg_master, pad, +8, 0, H4_s4, W4_s4), bg_s4)
        K4_s4 = torch.where(fg_p, _shift_from_master(fg_master, pad, -8, 0, H4_s4, W4_s4), bg_s4)

        # Inject a 1-px unseen white spike INSIDE an active foreground boundary tile at (100, 150):
        #   - Unseen in both J4 and K4 -> `unknown4[100, 150] = True`, rim fallback -> label4 = 0,
        #   - Surrounded by 8 foreground (`tid=1`) pixels -> cleaned back to `1` by `isolated_pixel_cleanup`,
        #   - `unknown4[100, 150]` MUST stay `True`!
        spike_y, spike_x = 100, 150
        Y4_s4[spike_y, spike_x] = 940.0
        J4_s4[spike_y, spike_x + 8] = 100.0
        K4_s4[spike_y, spike_x - 8] = 100.0
        J4_s4[spike_y, spike_x] = 100.0
        K4_s4[spike_y, spike_x] = 100.0

        tid_s4 = torch.zeros((HC_s4, WC_s4), dtype=torch.int64)
        tid_s4[12:20, 18:26] = 1
        ma_s4 = torch.zeros((2, HC_s4, WC_s4), dtype=torch.float32)
        mb_s4 = torch.zeros((2, HC_s4, WC_s4), dtype=torch.float32)
        ma_s4[0, 11:21, 17:27] = +4.0
        mb_s4[0, 11:21, 17:27] = -4.0
        z_cam_s4 = torch.zeros((2, HC_s4, WC_s4), dtype=torch.float32)
        no_unsure = torch.zeros((HC_s4, WC_s4), dtype=torch.bool)

        mon_s4 = _TensorAllocMonitor()
        with mon_s4:
            s4 = tl.step4_outline_refinement(
                Y4=Y4_s4,
                UV_half=UV_s4,
                J4=J4_s4,
                J_uv=UV_s4,
                K4=K4_s4,
                K_uv=UV_s4,
                thing_id=tid_s4,
                is_unsure=no_unsure,
                ma_cell=ma_s4,
                mb_cell=mb_s4,
                wa_cell=z_cam_s4,
                wb_cell=z_cam_s4,
                sc=6.0,
                tile_pool_cap_frac=0.25,
            )
        self.assertGreater(
            s4.isolated_removed_count,
            0,
            "Precondition failed: single-pixel unseen spike inside active fg tile did not trigger isolated_pixel_cleanup!",
        )
        self.assertTrue(
            bool(s4.unknown4[spike_y, spike_x].item()),
            "step4_outline_refinement cleared unknown4=True after isolated_pixel_cleanup cleaned the isolated pixel!",
        )
        self.assertLess(
            mon_s4.max_tensor_numel,
            8 * H4_s4 * W4_s4,
            f"step4_outline_refinement triggered dense tensor explosion: shape={mon_s4.max_tensor_shape}, "
            f"numel={mon_s4.max_tensor_numel:,} >= 8*H4*W4={8 * H4_s4 * W4_s4:,}!",
        )


if __name__ == "__main__":
    unittest.main()
