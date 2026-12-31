"""Independent Red Team pure-CPU test suite for Change Log #52 (one-pass edge_blur_order, tile-local blur_width, decided-piece skip, edge_blur_order_diag, and Point 5 Dispute Map).

Strictly pure CPU (`CUDA_VISIBLE_DEVICES="-1"`, `torch.device("cpu")`, zero GPU/CUDA touch).
Strictly tests-only: verifies the real production seams:
  - `stations.blur_width.compute_blur_width(..., active_mask=...)`
  - `stations.focus_edge_switches.run_edge_blur_order_multipiece` vs `run_edge_blur_order`
  - `stations.focus_face_hook.apply_edge_blur_order_round0`, `save_dispute_map`
  - Full 7-station `stations.pipeline.DejudderPipeline`

Coverage (Change Log #52 Points 1-8 + Change Log #53 #2 + adversarial traps):
  1. Test 1 — 4 Marshall (1996) cases exact parity: one-pass multipiece + tile-local blur_width
     vs original single-piece `run_edge_blur_order` + full-frame blur_width (`+1, +1, -1, -1`
     and outline pixel vote parity), with label-flip negative control.
  2. Test 2 — 50-piece synthetic picture exact parity across ALL 5 optical regimes
     (sharp-front +1, blurred-front +1, behind-sharp -1, behind-blurred -1, equal-sharpness 0)
     plus a close-neighbor pair separated by 7 px (piece-isolated normals / zero tile leakage).
  3. Test 3 — Scaling timing proof table (1, 10, and 50 fixed-size pieces on 1080x1920 HD):
     tile-local vs full-frame `compute_blur_width`, one-pass vs old per-piece loop, asserting
     `one_pass(50) / one_pass(1) < 5.0` and `speedup >= 5.0x` at 50 pieces, plus active-tile
     bit-exactness and inactive-tile `unknown` invariant.
  4. Test 4 — Decided-piece skip, `edge_blur_order_diag`, 21-column Points 5+6+7 Dispute Map
     CSV/PNG, `edge_blur_outline_points` (Change Log #53 #2), and all-decided frame skip
     end-to-end through the REAL 7-station `DejudderPipeline`, verifying 0.0 ULP bit-equality
     between `diag=False` and `diag=True` on `O, C, fr, idx, fg` and exact `dispute_mask` isolation.
  5. Test 5 — Tile-local `compute_blur_width(..., active_mask=needed)` exact bit-identical parity
     on active tiles (`max_abs_diff == 0.0`) and hard `unknown` (`valid=False, NaN, conf=0.0`)
     outside active tiles, with an active decoy-texture negative control outside the mask.
  6. Test 6 — Point 6 truly label-free `measure_outline_points` (explicit points AND auto-extracted)
     + `SilenceReason` 1-to-1 invariants + `aggregate_outline_votes_by_piece` parity + bimodal
     "two things in one piece" opposite-stretch detection (report only, no split) + negative control.
  7. Test 7 — Point 7 total-blur reading (NO decision from it): (a) moving smeared thing IN FRONT
     of sharp still background counter-test + undecided 0.0-ULP zero-decision negative control;
     (b) real CPU read-only `Jockey_247` pair 0 Frame 1 check (sleeve/post crop + `.97` 396-px post).
  8. Test 8 — Point 8 bit-exact repeatability: static 0 `.index_add_` check in
     `focus_edge_switches.py` + 2 same-process runs + 2 fresh-subprocess runs with distinct
     `PYTHONHASHSEED` values across all 10 required output tensors.
"""
from __future__ import annotations

import os

# Enforce pure CPU strictly before importing torch.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import csv
import math
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

# Save/restore module-level CUDA guards cleanly in tearDownModule.
_ORIG_CUDA_IS_AVAILABLE = torch.cuda.is_available
_ORIG_CUDA_EMPTY_CACHE = torch.cuda.empty_cache
_ORIG_GRAD_ENABLED = torch.is_grad_enabled()
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)


def tearDownModule() -> None:
    torch.cuda.is_available = _ORIG_CUDA_IS_AVAILABLE
    torch.cuda.empty_cache = _ORIG_CUDA_EMPTY_CACHE
    torch.set_grad_enabled(_ORIG_GRAD_ENABLED)


_TESTS_DIR = Path(__file__).resolve().parent
_DJ_ROOT = _TESTS_DIR.parent
if str(_DJ_ROOT) not in sys.path:
    sys.path.insert(0, str(_DJ_ROOT))

from cache import StageCache  # noqa: E402
from contracts import MotionInOutput  # noqa: E402
from datasets import RaceCutoutSource, load_manifest  # noqa: E402
import ops  # noqa: E402
from settings import load_registry  # noqa: E402
from stations import focus_face_hook as ffh  # noqa: E402
from stations import pipeline as _pipeline_mod  # noqa: E402
from stations.blur_width import TD_CELL_PX, compute_blur_width  # noqa: E402
from stations.focus_edge_switches import (  # noqa: E402
    OutlinePointMeasurements,
    SilenceReason,
    aggregate_outline_votes_by_piece,
    measure_outline_points,
    run_edge_blur_order,
    run_edge_blur_order_multipiece,
)
from stations.pipeline import DejudderPipeline  # noqa: E402

CPU = torch.device("cpu")

REQUIRED_DISPUTE_COLUMNS = (
    "frame_idx",
    "base_frame_idx",
    "piece_id",
    "motion_order_state",
    "motion_order_sign",
    "focus_answer",
    "margin",
    "area_half_px",
    "area_full_px",
    "outline_px",
    "outline_voted_px",
    "outline_voted_share",
    "in_dispute",
    "longest_pos_stretch_px",
    "longest_neg_stretch_px",
    "has_opposite_stretches",
    "total_blur_answer",
    "total_blur_margin",
    "total_blur_voted_px",
    "total_blur_voted_share",
    "total_blur_in_dispute",
)


class _TimedTestCase(unittest.TestCase):
    """Records and prints wall-clock time for every individual test method."""

    def setUp(self) -> None:
        self._t_start = time.perf_counter()
        ffh.reset_focus_face_runtime_state()

    def tearDown(self) -> None:
        dt = time.perf_counter() - self._t_start
        print(f"  [time] {self.id().split('.')[-1]}: {dt:.2f}s", flush=True)


# ---------------------------------------------------------------------------
# Pure-CPU Synthetic Physics Helpers (Self-Contained, Zero External Coupling)
# ---------------------------------------------------------------------------

def _erf_np(x: np.ndarray) -> np.ndarray:
    x64 = np.asarray(x, dtype=np.float64)
    sign = np.sign(x64)
    ax = np.abs(x64)
    t = 1.0 / (1.0 + 0.3275911 * ax)
    poly = (
        ((((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592)
        * t
    )
    return sign * (1.0 - poly * np.exp(-ax * ax))


def _blur_2d(img: np.ndarray, sigma: float) -> np.ndarray:
    if sigma <= 0.0:
        return img.astype(np.float32, copy=True)
    k = max(3, int(2 * math.ceil(3.5 * sigma) + 1))
    return cv2.GaussianBlur(img.astype(np.float32), (k, k), float(sigma), borderType=cv2.BORDER_REPLICATE)


def _make_checker(h: int, w: int, seed: int, lo: float, hi: float, period_px: float = 48.0) -> np.ndarray:
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    rng = np.random.default_rng(seed)
    px = float(rng.uniform(0.0, period_px))
    py = float(rng.uniform(0.0, period_px))
    cx = (((xx + px) % period_px) < (period_px * 0.5))
    cy = (((yy + py) % period_px) < (period_px * 0.5))
    pat = np.logical_xor(cx, cy).astype(np.float64)
    return (lo + (hi - lo) * pat).astype(np.float32)


def _shift_tex(big_img: np.ndarray, out_h: int, out_w: int, pad: int, dx_full: float, dy_full: float = 0.0) -> np.ndarray:
    ox = float(pad) * 0.5 - float(dx_full)
    oy = float(pad) * 0.5 - float(dy_full)
    mat = np.array([[1.0, 0.0, -ox], [0.0, 1.0, -oy]], dtype=np.float32)
    return cv2.warpAffine(
        big_img.astype(np.float32), mat, (out_w, out_h),
        flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE,
    )


def _outline_from_labels(lbl_np: np.ndarray) -> np.ndarray:
    h, w = lbl_np.shape
    pos = lbl_np > 0
    out = np.zeros((h, w), dtype=bool)
    if h > 1:
        dv = (lbl_np[:-1, :] != lbl_np[1:, :]) & (lbl_np[:-1, :] >= 0) & (lbl_np[1:, :] >= 0)
        out[:-1, :] |= pos[:-1, :] & dv
        out[1:, :] |= pos[1:, :] & dv
    if w > 1:
        dh = (lbl_np[:, :-1] != lbl_np[:, 1:]) & (lbl_np[:, :-1] >= 0) & (lbl_np[:, 1:] >= 0)
        out[:, :-1] |= pos[:, :-1] & dh
        out[:, 1:] |= pos[:, 1:] & dh
    return out


def _single_piece_vote(out_single, margin_thr: float = 0.2) -> Tuple[int, int, int, float]:
    """Match `run_edge_blur_order_multipiece`'s exact per-piece vote pooling rule."""
    v = out_single.order_vote[out_single.boundary_mask]
    c = out_single.order_confidence[out_single.boundary_mask]
    pos_m = v > 0
    neg_m = v < 0
    n_pos = int(pos_m.sum().item())
    n_neg = int(neg_m.sum().item())
    w_pos = float(c[pos_m].sum().item())
    w_neg = float(c[neg_m].sum().item())
    w_tot = w_pos + w_neg
    margin = (w_pos - w_neg) / w_tot if w_tot > 0.0 else 0.0
    if margin >= margin_thr:
        pv = 1
    elif margin <= -margin_thr:
        pv = -1
    else:
        pv = 0
    return pv, n_pos, n_neg, margin


def _render_marshall_single(
    *,
    a_in_front: bool,
    sigma_thing: float,
    sigma_bg: float,
    H4: int = 192,
    W4: int = 256,
    sigma_grain: float = 1.2,
    period_px: float = 48.0,
    seed: int = 3100,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
    bg = _blur_2d(_make_checker(H4, W4, seed + 1, 220.0, 480.0, period_px=period_px), sigma_bg)
    fg = _blur_2d(_make_checker(H4, W4, seed + 2, 560.0, 860.0, period_px=period_px), sigma_thing)
    x0, x1, y0, y1 = 68.0, 164.0, 56.0, 136.0
    dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
    sig_front = sigma_thing if a_in_front else sigma_bg
    alpha = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * max(sig_front, 0.25))))
    y_clean = alpha * fg + (1.0 - alpha) * bg
    rng = np.random.default_rng(seed + 99)
    y10 = np.clip(y_clean + rng.normal(0.0, sigma_grain, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
    mask_a = (dist_in >= 0.0).astype(np.int32)
    gv = np.full(((H4 + 15) // 16, (W4 + 15) // 16), float(sigma_grain ** 2), dtype=np.float32)
    vel = np.zeros((2, H4, W4), dtype=np.float32)
    return y10, mask_a, gv, vel


def _render_multipiece_scene(
    *,
    H4: int,
    W4: int,
    n_pieces: int,
    box_size: int = 64,
    include_close_pair: bool = False,
    mixed_regimes: bool = True,
    period_px: float = 36.0,
    sigma_grain: float = 1.0,
    seed: int = 8100,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, Dict[int, str]]:
    """Build a deterministic synthetic frame containing `n_pieces` distinct pieces.

    When `mixed_regimes=True`, divides the background into a sharp upper band (`sigma=0.8`)
    and a blurred lower band (`sigma=4.5`) so all 5 Marshall regimes appear cleanly:
      - `sharp_front` (+1), `blur_front` (+1), `behind_sharp` (-1), `behind_blur` (-1),
      - `equal_sharp` (0).
    When `include_close_pair=True` (requires `n_pieces >= 2`), places the last two pieces
    only 8 px apart horizontally with opposite optical regimes (`blur_front` vs `behind_sharp`)
    to test piece-isolated normals and zero cross-piece tile leakage.
    """
    yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
    split_y = H4 // 2

    bg_sharp = _blur_2d(_make_checker(H4, W4, seed + 1, 180.0, 440.0, period_px=period_px), 0.8)
    bg_blur = _blur_2d(_make_checker(H4, W4, seed + 2, 180.0, 440.0, period_px=period_px), 4.5)
    if mixed_regimes:
        bg_img = np.where(yy < split_y, bg_sharp, bg_blur).astype(np.float32)
    else:
        bg_img = bg_blur

    fg_sharp_base = _blur_2d(_make_checker(H4, W4, seed + 3, 600.0, 900.0, period_px=period_px), 0.8)
    fg_blur_base = _blur_2d(_make_checker(H4, W4, seed + 4, 600.0, 900.0, period_px=period_px), 4.5)

    # Choose grid layout cleanly inside (H4, W4) with generous margins.
    margin_x = 32
    margin_y = 28
    avail_w = W4 - 2 * margin_x
    avail_h = H4 - 2 * margin_y
    if n_pieces == 1:
        cols, rows = 1, 1
    elif n_pieces <= 10:
        cols, rows = 5, 2
    else:
        cols = 10
        rows = (n_pieces + cols - 1) // cols

    pitch_x = avail_w // cols
    pitch_y = avail_h // rows
    assert pitch_x >= box_size + 12, f"pitch_x={pitch_x} too small for box_size={box_size}"
    assert pitch_y >= box_size + 12, f"pitch_y={pitch_y} too small for box_size={box_size}"

    # Compute piece centers
    specs: List[Tuple[int, int, int, str]] = []
    # For mixed_regimes=True, keep upper rows strictly above split_y - 24 and lower rows strictly below split_y + 24.
    slots: List[Tuple[int, int, bool]] = []
    for r in range(rows):
        y_center = margin_y + r * pitch_y + pitch_y // 2
        if mixed_regimes and rows >= 2:
            if r < rows // 2:
                y_center = min(y_center, split_y - box_size // 2 - 22)
            else:
                # Spread lower-band rows evenly between split_y + margin and bottom edge
                n_lo = rows - rows // 2
                lo_start = split_y + box_size // 2 + 24
                lo_end = H4 - margin_y - box_size // 2
                frac = float(r - rows // 2) / float(max(n_lo - 1, 1))
                y_center = int(round(lo_start + frac * (lo_end - lo_start)))
        y_center = int(max(margin_y + box_size // 2, min(H4 - margin_y - box_size // 2, y_center)))
        is_sharp_band = bool(mixed_regimes and (y_center < split_y))
        for c in range(cols):
            if len(slots) >= n_pieces:
                break
            x_center = int(margin_x + c * pitch_x + pitch_x // 2)
            slots.append((x_center, y_center, is_sharp_band))

    if include_close_pair and n_pieces >= 2:
        # Place the final two pieces only 8 px apart horizontally inside the sharp upper band
        # (shifted gently so they stay cleanly away from the preceding column).
        cx_pair = W4 - margin_x - box_size - 40
        cy_pair = max(margin_y + box_size // 2, min(split_y - box_size // 2 - 24, margin_y + pitch_y // 2))
        # Ensure we don't overlap earlier slots by overriding the last two slots in row 0 if cols>=2
        if len(slots) >= 2:
            x_left = int(slots[-2][0])
            y_pair = int(slots[-2][1])
            band_p = bool(slots[-2][2])
            x_right = x_left + box_size + 8  # Exact 8-px inter-piece gap!
            # Clamp inside frame if needed
            if x_right + box_size // 2 + 12 >= W4:
                shift = (x_right + box_size // 2 + 12) - W4
                x_left -= shift
                x_right -= shift
            slots[-2] = (x_left, y_pair, band_p)
            slots[-1] = (x_right, y_pair, band_p)
        else:
            _ = (cx_pair, cy_pair)

    img = bg_img.copy()
    lbl = np.zeros((H4, W4), dtype=np.int32)
    regimes: Dict[int, str] = {}
    half = box_size * 0.5

    sharp_band_cycle = ("blur_front", "behind_sharp", "equal_sharp", "blur_front", "behind_sharp")
    blur_band_cycle = ("sharp_front", "behind_blur", "sharp_front", "behind_blur", "equal_blur")
    s_idx = 0
    b_idx = 0

    for i_p, (cx, cy, is_sharp_bg) in enumerate(slots, start=1):
        if include_close_pair and i_p == n_pieces - 1:
            reg = "blur_front" if is_sharp_bg else "sharp_front"
        elif include_close_pair and i_p == n_pieces:
            reg = "behind_sharp" if is_sharp_bg else "behind_blur"
        elif not mixed_regimes:
            reg = "sharp_front"
        elif is_sharp_bg:
            reg = sharp_band_cycle[s_idx % len(sharp_band_cycle)]
            s_idx += 1
        else:
            reg = blur_band_cycle[b_idx % len(blur_band_cycle)]
            b_idx += 1

        regimes[i_p] = reg
        if reg == "sharp_front":
            fg_tex, sig_edge = fg_sharp_base, 0.8
        elif reg == "blur_front":
            fg_tex, sig_edge = fg_blur_base, 4.5
        elif reg == "behind_sharp":
            fg_tex, sig_edge = fg_blur_base, 0.8
        elif reg == "behind_blur":
            fg_tex, sig_edge = fg_sharp_base, 4.5
        elif reg == "equal_sharp":
            fg_tex, sig_edge = fg_sharp_base, 0.8
        else:  # equal_blur
            fg_tex, sig_edge = fg_blur_base, 4.5

        x0, x1 = float(cx) - half, float(cx) + half
        y0, y1 = float(cy) - half, float(cy) + half
        # Compute only inside a generous ROI box around each piece so rendering 50 pieces is instant.
        pad_r = int(math.ceil(4.0 * sig_edge)) + 4
        ry0, ry1 = max(0, int(y0) - pad_r), min(H4, int(y1) + pad_r + 1)
        rx0, rx1 = max(0, int(x0) - pad_r), min(W4, int(x1) + pad_r + 1)
        yy_r, xx_r = yy[ry0:ry1, rx0:rx1], xx[ry0:ry1, rx0:rx1]
        dist_r = np.minimum(np.minimum(xx_r - x0, x1 - xx_r), np.minimum(yy_r - y0, y1 - yy_r))
        alpha_r = 0.5 * (1.0 + _erf_np(dist_r / (math.sqrt(2.0) * max(sig_edge, 0.25))))
        bg_r = bg_sharp[ry0:ry1, rx0:rx1] if is_sharp_bg else bg_blur[ry0:ry1, rx0:rx1]
        img[ry0:ry1, rx0:rx1] = alpha_r * fg_tex[ry0:ry1, rx0:rx1] + (1.0 - alpha_r) * bg_r
        lbl[ry0:ry1, rx0:rx1] = np.where(dist_r >= 0.0, i_p, lbl[ry0:ry1, rx0:rx1])

    rng = np.random.default_rng(seed + 555)
    y10 = np.clip(img + rng.normal(0.0, sigma_grain, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
    gv = np.full(((H4 + 15) // 16, (W4 + 15) // 16), float(sigma_grain ** 2), dtype=np.float32)
    vel = np.zeros((2, H4, W4), dtype=np.float32)
    return y10, lbl, gv, vel, regimes


def _build_owner_dict(
    H: int,
    W: int,
    I_h: torch.Tensor,
    va: torch.Tensor,
    vb: torch.Tensor,
    q_cell: torch.Tensor,
    wa_cell: torch.Tensor,
    wb_cell: torch.Tensor,
    *,
    sc: float = 4.0,
) -> Dict[str, Any]:
    HC, WC = H // 4, W // 4
    S4 = ops.u2(torch.arange(H * W, dtype=torch.long).reshape(H, W))
    return {
        "a": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "b": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "va": va.clone().float(),
        "vb": vb.clone().float(),
        "trust": torch.full((H, W), 2.0, dtype=torch.float32),
        "ej": torch.full((H, W), 0.25 * sc, dtype=torch.float32),
        "ek": torch.full((H, W), 0.25 * sc, dtype=torch.float32),
        "s": float(sc),
        "D": torch.zeros((2, 2, HC, WC), dtype=torch.float32),
        "n": 2,
        "q": q_cell.clone().float(),
        "wa": wa_cell.clone().float(),
        "wb": wb_cell.clone().float(),
        "S4": S4.clone(),
        "bad4": None,
        "done": 1,
        "I": I_h.clone().float(),
    }


class StoredOwnerSyntheticSource:
    def __init__(
        self,
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]],
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        camera_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]],
        owner_maps: Dict[int, Dict[str, Any]],
        *,
        source_id: str = "syn_cl52",
        grain_var_fn: Optional[Callable[[int], Optional[np.ndarray]]] = None,
        lo: int = 0,
    ):
        self.lo = int(lo)
        self.hi = int(lo + len(frames_yu) - 1)
        self.source_id = str(source_id)
        self.hdr = False
        self.crop = None
        self.bits = 10
        self._frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        for idx, (Y, UV) in enumerate(frames_yu, start=self.lo):
            self._frames[idx] = (Y.float(), UV.float(), ops.half_frame(Y.float(), UV.float()))
        self._raw = dict(raw_pairs)
        self._cam = dict(camera_pairs)
        self._owners = dict(owner_maps)
        self._grain_var_fn = grain_var_fn

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._frames[i]

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False):
        return self._raw.get(k)

    def matcher_trust(self, k: int):
        return None

    def camera_pair(self, k: int, hc: int, wc: int, device: torch.device):
        return self._cam.get(k)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return self._owners.get(i)

    def stored_repaired_motion(self, k: int):
        return None

    def stored_thing_labels(self, i: int):
        return None

    def grain_var_N(self, i: int):
        return self._grain_var_fn(i) if self._grain_var_fn is not None else None


def _make_three_piece_dispute_sequence(
    *,
    all_decided: bool = False,
    H4: int = 256,
    W4: int = 512,
    n_frames: int = 4,
    vx_thing_half: float = 3.5,
    sigma_grain: float = 1.2,
    source_id: str = "syn_dispute3",
    seed: int = 9200,
) -> Tuple[StoredOwnerSyntheticSource, Dict[str, np.ndarray]]:
    """Build a 3-piece multi-frame sequence over a single sharp background (`sigma_bg=0.8`).

    Pieces at frame k=1 (full-res `(H4, W4)`, all `sigma_fg=4.5`, well-separated `88x88` boxes):
      - `A` (left):   motion-decided `q=+0.85`, optical `behind` (`focus=-1`) -> IN DISPUTE!
      - `B` (center): motion-decided `q=+0.85`, optical `front`  (`focus=+1`) -> AGREES
      - `C` (right):  motion-undecided `q=0.0` (or `+0.85` if `all_decided`), optical `front` (`focus=+1`)
    Returns `(src, masks_half_k1)` with keys `"A"`, `"B"`, `"C"`.
    """
    H, W = H4 // 2, W4 // 2
    HC, WC = H // 4, W // 4
    yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
    pad = 128

    sig_bg, sig_fg = 0.8, 4.5
    bg_blur = _blur_2d(_make_checker(H4, W4, seed + 1, 220.0, 460.0, period_px=48.0), sig_bg)
    fg_big_a = _blur_2d(_make_checker(H4 + pad, W4 + pad, seed + 2, 580.0, 880.0, period_px=48.0), sig_fg)
    fg_big_b = _blur_2d(_make_checker(H4 + pad, W4 + pad, seed + 3, 580.0, 880.0, period_px=48.0), sig_fg)
    fg_big_c = _blur_2d(_make_checker(H4 + pad, W4 + pad, seed + 4, 580.0, 880.0, period_px=48.0), sig_fg)

    vx_full = 2.0 * vx_thing_half
    # Boxes specified at t=1 (with plenty of horizontal room for t in 0..3 motion!)
    piece_defs = [
        ("A", 48.0,  84.0, 88.0, 88.0, False, +0.85, fg_big_a),
        ("B", 212.0, 84.0, 88.0, 88.0, True,  +0.85, fg_big_b),
        ("C", 376.0, 84.0, 88.0, 88.0, True,  (+0.85 if all_decided else 0.0), fg_big_c),
    ]

    rng = np.random.default_rng(seed + 77)
    frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
    owner_maps: Dict[int, Dict[str, Any]] = {}
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    cam_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
    masks_half_k1: Dict[str, np.ndarray] = {}
    fg_union_half: List[np.ndarray] = []

    for t in range(n_frames):
        dt = float(t - 1)
        dx = vx_full * dt
        y_clean = bg_blur.copy()
        tm_union_4 = np.zeros((H4, W4), dtype=bool)
        q_cell = torch.full((HC, WC), (+0.85 if all_decided else 0.0), dtype=torch.float32)

        for name, x0_k1, y0, bw, bh, in_front, q_piece, fg_big in piece_defs:
            fg_t = _shift_tex(fg_big, H4, W4, pad, dx_full=dx)
            cx0 = x0_k1 + (dx if in_front else 0.0)
            cx1 = cx0 + bw
            cy0, cy1 = y0, y0 + bh
            dist_in = np.minimum(np.minimum(xx - cx0, cx1 - xx), np.minimum(yy - cy0, cy1 - yy))
            sig_edge = sig_fg if in_front else sig_bg
            alpha = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * max(sig_edge, 0.25))))
            y_clean = alpha * fg_t + (1.0 - alpha) * y_clean
            tm4 = dist_in >= 0.0
            tm_union_4 |= tm4
            tm_h = tm4[::2, ::2]
            if t == 1:
                masks_half_k1[name] = tm_h.copy()
            # Paint q_cell over a generous box around each piece so mixed boundary cells stay clean
            cx_cell0 = max(0, int(math.floor(cx0 / 8.0)) - 1)
            cx_cell1 = min(WC, int(math.ceil(cx1 / 8.0)) + 1)
            cy_cell0 = max(0, int(math.floor(cy0 / 8.0)) - 1)
            cy_cell1 = min(HC, int(math.ceil(cy1 / 8.0)) + 1)
            q_cell[cy_cell0:cy_cell1, cx_cell0:cx_cell1] = float(q_piece)

        y10 = np.clip(y_clean + rng.normal(0.0, sigma_grain, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
        tm_union_h = tm_union_4[::2, ::2]
        fg_union_half.append(tm_union_h)
        u_h = np.where(tm_union_h, 620.0, 440.0).astype(np.float32)
        v_h = np.where(tm_union_h, 410.0, 560.0).astype(np.float32)
        Y_t = torch.from_numpy(y10)
        UV_t = torch.from_numpy(np.stack([u_h, v_h], axis=0))
        frames_yu.append((Y_t, UV_t))

        I_h = ops.half_frame(Y_t, UV_t)
        tm_ht = torch.from_numpy(tm_union_h)
        va = torch.zeros((2, H, W), dtype=torch.float32)
        vb = torch.zeros((2, H, W), dtype=torch.float32)
        va[0] = torch.where(tm_ht, torch.full((H, W), vx_thing_half), torch.zeros((H, W)))
        vb[0] = torch.where(tm_ht, torch.full((H, W), -vx_thing_half), torch.zeros((H, W)))
        owner_maps[t] = _build_owner_dict(
            H, W, I_h, va, vb, q_cell,
            torch.zeros((2, HC, WC), dtype=torch.float32),
            torch.zeros((2, HC, WC), dtype=torch.float32),
            sc=4.0,
        )

    for k in range(n_frames - 1):
        tm_ca = Fn.avg_pool2d(torch.from_numpy(fg_union_half[k]).float()[None, None], 4)[0, 0] > 0.5
        tm_cb = Fn.avg_pool2d(torch.from_numpy(fg_union_half[k + 1]).float()[None, None], 4)[0, 0] > 0.5
        F = torch.zeros((3, HC, WC), dtype=torch.float32)
        G = torch.zeros((3, HC, WC), dtype=torch.float32)
        F[0] = torch.where(tm_ca, vx_thing_half, 0.0)
        G[0] = torch.where(tm_cb, -vx_thing_half, 0.0)
        F[2] = 1.0
        G[2] = 1.0
        raw_pairs[k] = (F, G)
        cam_pairs[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

    gv_fn = lambda _i: np.full(((H4 + 15) // 16, (W4 + 15) // 16), float(sigma_grain ** 2), dtype=np.float32)
    src = StoredOwnerSyntheticSource(
        frames_yu=frames_yu,
        raw_pairs=raw_pairs,
        camera_pairs=cam_pairs,
        owner_maps=owner_maps,
        source_id=source_id,
        grain_var_fn=gv_fn,
    )
    return src, masks_half_k1


def _run_full_with_spies(
    pipe: DejudderPipeline,
    src: StoredOwnerSyntheticSource,
    pair_k: int,
    s: float,
    overrides: Dict[str, Any],
    *,
    case_key: Optional[str] = None,
):
    captured: Dict[str, Any] = {}
    orig_s3 = _pipeline_mod.run_station3_things_order

    def _spy_s3(*args, **kwargs):
        res = orig_s3(*args, **kwargs)
        captured["th"] = res
        return res

    _pipeline_mod.run_station3_things_order = _spy_s3
    try:
        out = pipe.run(src, pair_k=pair_k, s=s, preset="L12", overrides=overrides, case_key=case_key)
    finally:
        _pipeline_mod.run_station3_things_order = orig_s3
    return out, captured.get("th")


# ---------------------------------------------------------------------------
# Test Suite (Change Log #52 Points 1..5)
# ---------------------------------------------------------------------------

class TestOnePassEdgesChangeLog52(_TimedTestCase):
    def test_1_four_marshall_cases_exact_parity_and_flip_control(self) -> None:
        cases = [
            ("1_front_sharp_thing_blur_bg", True,  1.0, 4.5, +1),
            ("2_front_blur_thing_sharp_bg", True,  4.5, 1.0, +1),
            ("3_behind_sharp_wall_blur_thing", False, 4.5, 1.0, -1),
            ("4_behind_blur_wall_sharp_thing", False, 1.0, 4.5, -1),
        ]
        print("\n=== TEST 1: 4 MARSHALL CASES PARITY (TILE-LOCAL MULTIP vs FULL-FRAME SINGLE) ===")
        for idx_c, (cname, a_in_front, sig_t, sig_b, exp_vote) in enumerate(cases):
            y10, mask_a, gv, vel = _render_marshall_single(
                a_in_front=a_in_front, sigma_thing=sig_t, sigma_bg=sig_b, seed=3100 + idx_c * 37
            )
            H4, W4 = y10.shape
            outline = _outline_from_labels(mask_a)
            needed = ffh._outline_needed_band_mask(outline, H4, W4)

            bw_full = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10)
            bw_tile = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)
            sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw_full.block_px, CPU)
            Y_t = torch.from_numpy(y10)
            v_t = torch.from_numpy(vel)
            ma_t = torch.from_numpy(mask_a > 0)
            lbl_t = torch.from_numpy(mask_a)

            out_old = run_edge_blur_order(
                Y_t, ma_t, focus_map=bw_full, sigma_grain=sg, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )
            out_new = run_edge_blur_order_multipiece(
                Y_t, lbl_t, focus_map=bw_tile, sigma_grain=sg, num_pieces=1, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )

            old_pv, old_pos, old_neg, old_m = _single_piece_vote(out_old)
            new_pv = int(out_new.piece_vote[0].item())
            new_pos = int(out_new.piece_vote_pos_px[0].item())
            new_neg = int(out_new.piece_vote_neg_px[0].item())
            new_m = float(out_new.piece_net_margin[0].item())

            print(
                f"  {cname:32s} | old={old_pv:+d} (+{old_pos}/-{old_neg}, m={old_m:+.3f}) "
                f"| new={new_pv:+d} (+{new_pos}/-{new_neg}, m={new_m:+.3f})"
            )
            self.assertEqual(old_pv, exp_vote, f"{cname}: old reference unexpected vote {old_pv}")
            self.assertEqual(new_pv, exp_vote, f"{cname}: new multipiece unexpected vote {new_pv}")
            self.assertEqual(new_pv, old_pv, f"{cname}: vote mismatch old={old_pv} vs new={new_pv}")
            self.assertEqual(new_pos, old_pos, f"{cname}: positive outline px mismatch old={old_pos} vs new={new_pos}")
            self.assertEqual(new_neg, old_neg, f"{cname}: negative outline px mismatch old={old_neg} vs new={new_neg}")

            # Negative control: swapping foreground/background roles MUST flip the vote sign!
            flipped_lbl = torch.from_numpy((mask_a == 0).astype(np.int32))
            flipped_ma = flipped_lbl > 0
            out_flip = run_edge_blur_order_multipiece(
                Y_t, flipped_lbl, focus_map=bw_full, sigma_grain=sg, num_pieces=1, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )
            out_flip_old = run_edge_blur_order(
                Y_t, flipped_ma, focus_map=bw_full, sigma_grain=sg, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )
            flip_pv = int(out_flip.piece_vote[0].item())
            flip_old_pv, _, _, _ = _single_piece_vote(out_flip_old)
            self.assertEqual(flip_pv, -exp_vote, f"{cname}: fg/bg flip control failed (got {flip_pv}, expected {-exp_vote})")
            self.assertEqual(flip_pv, flip_old_pv, f"{cname}: flipped parity mismatch")

    def test_2_fifty_piece_synthetic_exact_parity_all_regimes_and_close_pair(self) -> None:
        H4, W4 = 896, 1280
        n_pieces = 50
        y10, lbl, gv, vel, regimes = _render_multipiece_scene(
            H4=H4, W4=W4, n_pieces=n_pieces, box_size=64, include_close_pair=True, mixed_regimes=True, seed=8200
        )
        # Verify close neighbor gap is strictly <= 10 px (exactly 8 px)
        ys_49, xs_49 = np.nonzero(lbl == n_pieces - 1)
        ys_50, xs_50 = np.nonzero(lbl == n_pieces)
        gap_px = int(xs_50.min() - xs_49.max() - 1)
        self.assertGreaterEqual(gap_px, 6)
        self.assertLessEqual(gap_px, 10)

        outline = _outline_from_labels(lbl)
        needed = ffh._outline_needed_band_mask(outline, H4, W4)
        bw_tile = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)
        sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw_tile.block_px, CPU)
        Y_t = torch.from_numpy(y10)
        lbl_t = torch.from_numpy(lbl)
        v_t = torch.from_numpy(vel)

        t0 = time.perf_counter()
        mp = run_edge_blur_order_multipiece(
            Y_t, lbl_t, focus_map=bw_tile, sigma_grain=sg, num_pieces=n_pieces, v_a=v_t, v_b=v_t, motion_unit="full_px"
        )
        t_new = time.perf_counter() - t0

        t0 = time.perf_counter()
        old_votes: List[int] = []
        old_pos_list: List[int] = []
        old_neg_list: List[int] = []
        for pid in range(1, n_pieces + 1):
            ma_i = lbl_t == pid
            out_i = run_edge_blur_order(
                Y_t, ma_i, focus_map=bw_tile, sigma_grain=sg, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )
            pv_i, np_i, nn_i, _ = _single_piece_vote(out_i)
            old_votes.append(pv_i)
            old_pos_list.append(np_i)
            old_neg_list.append(nn_i)
        t_old = time.perf_counter() - t0

        new_votes = [int(x) for x in mp.piece_vote.tolist()]
        new_pos_list = [int(x) for x in mp.piece_vote_pos_px.tolist()]
        new_neg_list = [int(x) for x in mp.piece_vote_neg_px.tolist()]

        mismatches = [
            (pid, regimes[pid], old_votes[pid - 1], new_votes[pid - 1], old_pos_list[pid - 1], new_pos_list[pid - 1], old_neg_list[pid - 1], new_neg_list[pid - 1])
            for pid in range(1, n_pieces + 1)
            if old_votes[pid - 1] != new_votes[pid - 1]
        ]
        c_pos = sum(1 for v in new_votes if v == +1)
        c_neg = sum(1 for v in new_votes if v == -1)
        c_zero = sum(1 for v in new_votes if v == 0)
        print(
            f"\n=== TEST 2: 50-PIECE PARITY ({H4}x{W4}, close_gap={gap_px}px) ===\n"
            f"  match={n_pieces - len(mismatches)}/{n_pieces} | votes=(+1:{c_pos}, -1:{c_neg}, 0:{c_zero}) "
            f"| new={t_new:.2f}s vs old={t_old:.2f}s ({t_old / max(t_new, 1e-6):.1f}x)\n"
            f"  close pair ({n_pieces-1}:{regimes[n_pieces-1]}, {n_pieces}:{regimes[n_pieces]}): "
            f"new=({new_votes[-2]:+d}, {new_votes[-1]:+d}) old=({old_votes[-2]:+d}, {old_votes[-1]:+d})"
        )
        if mismatches:
            print(f"  MISMATCHES: {mismatches[:10]}")

        self.assertEqual(len(mismatches), 0, f"50-piece parity mismatches: {mismatches}")
        self.assertGreater(c_pos, 0, "Expected non-trivial +1 votes")
        self.assertGreater(c_neg, 0, "Expected non-trivial -1 votes")
        self.assertGreater(c_zero, 0, "Expected non-trivial 0 (equal-sharpness silent) votes")
        # Close neighbors must get exact opposite signs (+1 and -1) without leaking into each other
        self.assertEqual(new_votes[-2], +1, f"Close neighbor {n_pieces-1} ({regimes[n_pieces-1]}) must vote +1")
        self.assertEqual(new_votes[-1], -1, f"Close neighbor {n_pieces} ({regimes[n_pieces]}) must vote -1")

        # Negative control: uniform equal-sharpness scene must emit 0 votes for every piece
        # (verify silent pieces in regimes really are silent, and a pure equal-sharpness control matches)
        y_eq, mask_eq, gv_eq, vel_eq = _render_marshall_single(
            a_in_front=True, sigma_thing=1.5, sigma_bg=1.5, seed=8999
        )
        bw_eq = compute_blur_width(y_eq, grain_var_N=gv_eq, motion_xy=vel_eq, bits=10)
        sg_eq = ffh._grain_var_to_sigma_tensor(gv_eq, y_eq.shape[0], y_eq.shape[1], bw_eq.block_px, CPU)
        mp_eq = run_edge_blur_order_multipiece(
            torch.from_numpy(y_eq), torch.from_numpy(mask_eq), focus_map=bw_eq, sigma_grain=sg_eq,
            num_pieces=1, v_a=torch.from_numpy(vel_eq), v_b=torch.from_numpy(vel_eq), motion_unit="full_px",
        )
        self.assertEqual(int(mp_eq.piece_vote[0].item()), 0, "Equal-sharpness negative control must stay silent (0)")

    def test_3_scaling_timing_table_1_10_50_pieces_hd(self) -> None:
        H4, W4 = 1080, 1920
        counts = (1, 10, 50)
        rows: List[Tuple[int, int, float, float, float, float, float, float]] = []
        bw_tile_1_res = None
        bw_full_1_res = None
        needed_1_ref = None

        print(f"\n=== TEST 3: SCALING TIMING TABLE ({H4}x{W4} HD, 64x64 fixed-size pieces) ===")
        print("| pieces | n_bnd | active_tile_frac | blur_width_tile_s | blur_width_full_s | one_pass_s | old_loop_s | speedup |")
        print("|---:|---:|---:|---:|---:|---:|---:|---:|")

        for k_p in counts:
            y10, lbl, gv, vel, _ = _render_multipiece_scene(
                H4=H4, W4=W4, n_pieces=k_p, box_size=64, include_close_pair=False, mixed_regimes=False, seed=8500 + k_p
            )
            outline = _outline_from_labels(lbl)
            needed = ffh._outline_needed_band_mask(outline, H4, W4)

            t0 = time.perf_counter()
            bw_tile = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)
            t_bw_tile = time.perf_counter() - t0

            if k_p == 1:
                t0 = time.perf_counter()
                bw_full = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10)
                t_bw_full = time.perf_counter() - t0
                bw_tile_1_res = bw_tile
                bw_full_1_res = bw_full
                needed_1_ref = needed
            else:
                t_bw_full = float("nan")

            sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw_tile.block_px, CPU)
            Y_t = torch.from_numpy(y10)
            lbl_t = torch.from_numpy(lbl)
            v_t = torch.from_numpy(vel)

            t0 = time.perf_counter()
            mp = run_edge_blur_order_multipiece(
                Y_t, lbl_t, focus_map=bw_tile, sigma_grain=sg, num_pieces=k_p, v_a=v_t, v_b=v_t, motion_unit="full_px"
            )
            t_new = time.perf_counter() - t0

            t0 = time.perf_counter()
            old_votes: List[int] = []
            for pid in range(1, k_p + 1):
                out_i = run_edge_blur_order(
                    Y_t, lbl_t == pid, focus_map=bw_tile, sigma_grain=sg, v_a=v_t, v_b=v_t, motion_unit="full_px"
                )
                pv_i, _, _, _ = _single_piece_vote(out_i)
                old_votes.append(pv_i)
            t_old = time.perf_counter() - t0

            n_bnd = int(mp.diagnostics["n_boundary_px"])
            atf = float(bw_tile.diagnostics.get("active_tile_fraction", 1.0))
            speedup = t_old / max(t_new, 1e-6)
            rows.append((k_p, n_bnd, atf, t_bw_tile, t_bw_full, t_new, t_old, speedup))
            bw_full_str = f"{t_bw_full:.3f}" if math.isfinite(t_bw_full) else "-"
            print(f"| {k_p} | {n_bnd} | {atf:.4f} | {t_bw_tile:.3f} | {bw_full_str} | {t_new:.3f} | {t_old:.3f} | {speedup:.2f}x |")

            # Free parity check on timed outputs
            new_votes = [int(x) for x in mp.piece_vote.tolist()]
            self.assertEqual(new_votes, old_votes, f"Scaling parity mismatch at k={k_p}")

        r1, _r10, r50 = rows
        ratio_50_1 = r50[5] / max(r1[5], 1e-6)
        cost_per_px_1 = r1[5] / max(r1[1], 1)
        cost_per_px_50 = r50[5] / max(r50[1], 1)
        print(
            f"  one_pass(50)/one_pass(1) = {ratio_50_1:.2f}x | "
            f"ms/bnd_px: 1p={1e3*cost_per_px_1:.4f} -> 50p={1e3*cost_per_px_50:.4f} | "
            f"old_loop(50)/one_pass(50) = {r50[7]:.2f}x"
        )
        # (a) Per-outline-pixel cost strictly decreases from 1 to 50 pieces (sublinear-to-linear O(N_bnd), no O(K) multiplier)
        self.assertLess(
            cost_per_px_50,
            cost_per_px_1,
            f"Per-outline-pixel cost must decrease from 1 to 50 pieces ({cost_per_px_50:.6g} vs {cost_per_px_1:.6g})",
        )
        # (b) Large speedup over old per-piece loop at 50 pieces
        self.assertGreaterEqual(r50[7], 5.0, f"one_pass(50) must be >= 5.0x faster than old_loop(50), got {r50[7]:.2f}x")

        # (c) Constant-outline-length scaling (1 vs 10 vs 50 pieces, EXACT perimeter P = 4800 px each on 1080x1920 HD)
        #     Verifies Change Log #52: cost does NOT grow with the number of things at fixed total outline length!
        #     (Skip old_loop here so test_3 stays fast.)
        eq_specs = (
            (1,  1600, 800, 1,  1),   # 1 x 1600x800 -> 2*(1600+800) = 4800 px
            (10,  120, 120, 5,  2),   # 10 x 120x120 -> 10*480       = 4800 px
            (50,   24,  24, 10, 5),   # 50 x 24x24   -> 50*96        = 4800 px
        )
        yy_hd, xx_hd = np.mgrid[0:H4, 0:W4].astype(np.float64)
        bg_eq = _blur_2d(_make_checker(H4, W4, 8701, 180.0, 440.0, period_px=36.0), 4.5)
        fg_eq = _blur_2d(_make_checker(H4, W4, 8702, 600.0, 900.0, period_px=36.0), 0.8)
        gv_eq = np.full(((H4 + 15) // 16, (W4 + 15) // 16), 1.0, dtype=np.float32)
        vel_eq = np.zeros((2, H4, W4), dtype=np.float32)
        v_eq_t = torch.from_numpy(vel_eq)
        rng_eq = np.random.default_rng(8799)
        noise_eq = rng_eq.normal(0.0, 1.0, size=(H4, W4)).astype(np.float32)

        print(f"\n=== TEST 3b: CONSTANT-OUTLINE-LENGTH SCALING ({H4}x{W4} HD, exact perimeter P=4800 px) ===")
        print("| pieces | n_bnd | active_tile_frac | one_pass_s |")
        print("|---:|---:|---:|---:|")
        eq_times: Dict[int, float] = {}
        eq_bnds: Dict[int, int] = {}
        for k_eq, bw_r, bh_r, cols_e, rows_e in eq_specs:
            img_e = bg_eq.copy()
            lbl_e = np.zeros((H4, W4), dtype=np.int32)
            mx_e, my_e = 32, 28
            px_e = (W4 - 2 * mx_e) // cols_e
            py_e = (H4 - 2 * my_e) // rows_e
            hw_e, hh_e = bw_r * 0.5, bh_r * 0.5
            pid_e = 1
            for rr in range(rows_e):
                cy_e = int(my_e + rr * py_e + py_e // 2) if k_eq > 1 else H4 // 2
                for cc in range(cols_e):
                    cx_e = int(mx_e + cc * px_e + px_e // 2) if k_eq > 1 else W4 // 2
                    x0e, x1e = float(cx_e) - hw_e, float(cx_e) + hw_e
                    y0e, y1e = float(cy_e) - hh_e, float(cy_e) + hh_e
                    ry0, ry1 = max(0, int(y0e) - 8), min(H4, int(y1e) + 9)
                    rx0, rx1 = max(0, int(x0e) - 8), min(W4, int(x1e) + 9)
                    dr = np.minimum(np.minimum(xx_hd[ry0:ry1, rx0:rx1] - x0e, x1e - xx_hd[ry0:ry1, rx0:rx1]),
                                    np.minimum(yy_hd[ry0:ry1, rx0:rx1] - y0e, y1e - yy_hd[ry0:ry1, rx0:rx1]))
                    al = 0.5 * (1.0 + _erf_np(dr / (math.sqrt(2.0) * 0.8)))
                    img_e[ry0:ry1, rx0:rx1] = al * fg_eq[ry0:ry1, rx0:rx1] + (1.0 - al) * bg_eq[ry0:ry1, rx0:rx1]
                    lbl_e[ry0:ry1, rx0:rx1] = np.where(dr >= 0.0, pid_e, lbl_e[ry0:ry1, rx0:rx1])
                    pid_e += 1
            y10_e = np.clip(img_e + noise_eq, 0.0, 1023.0).astype(np.float32)
            out_e = _outline_from_labels(lbl_e)
            need_e = ffh._outline_needed_band_mask(out_e, H4, W4)
            bw_e = compute_blur_width(y10_e, grain_var_N=gv_eq, motion_xy=vel_eq, bits=10, active_mask=need_e)
            sg_e = ffh._grain_var_to_sigma_tensor(gv_eq, H4, W4, bw_e.block_px, CPU)
            Y_e_t = torch.from_numpy(y10_e)
            lbl_e_t = torch.from_numpy(lbl_e)
            t0 = time.perf_counter()
            mp_e = run_edge_blur_order_multipiece(
                Y_e_t, lbl_e_t, focus_map=bw_e, sigma_grain=sg_e, num_pieces=k_eq,
                v_a=v_eq_t, v_b=v_eq_t, motion_unit="full_px",
            )
            t_eq = time.perf_counter() - t0
            n_bnd_e = int(mp_e.diagnostics["n_boundary_px"])
            atf_e = float(bw_e.diagnostics.get("active_tile_fraction", 1.0))
            eq_times[k_eq] = t_eq
            eq_bnds[k_eq] = n_bnd_e
            print(f"| {k_eq} | {n_bnd_e} | {atf_e:.4f} | {t_eq:.3f} |")

        self.assertLessEqual(abs(eq_bnds[50] - eq_bnds[1]) / max(eq_bnds[1], 1), 0.10, f"Equal-perimeter mismatch: {eq_bnds}")
        eq_ratio = eq_times[50] / max(eq_times[1], 1e-6)
        print(f"  equal-perimeter one_pass(50)/one_pass(1) = {eq_ratio:.2f}x (theoretical=1.00x, jitter guard < 2.0x)")
        self.assertLess(
            eq_ratio,
            2.0,
            f"At constant total outline length ({eq_bnds[1]} px), one_pass(50)/one_pass(1) must be < 2.0x, got {eq_ratio:.2f}x",
        )

        assert bw_tile_1_res is not None and bw_full_1_res is not None and needed_1_ref is not None
        self.assertLess(r1[3], r1[4], f"tile-local blur_width(1 piece) ({r1[3]:.3f}s) must beat full-frame ({r1[4]:.3f}s)")
        in_mask = needed_1_ref
        out_mask = ~needed_1_ref
        np.testing.assert_array_equal(bw_tile_1_res.edges.edge_mask[in_mask], bw_full_1_res.edges.edge_mask[in_mask])
        ev = in_mask & bw_full_1_res.edges.edge_mask
        self.assertTrue(np.any(ev))
        self.assertEqual(float(np.max(np.abs(bw_tile_1_res.edges.width_px[ev] - bw_full_1_res.edges.width_px[ev]))), 0.0)
        self.assertEqual(float(np.max(np.abs(bw_tile_1_res.edges.confidence[ev] - bw_full_1_res.edges.confidence[ev]))), 0.0)
        self.assertFalse(bool(np.any(bw_tile_1_res.edges.edge_mask[out_mask])))
        self.assertFalse(bool(np.any(bw_tile_1_res.areas.valid[out_mask])))
        self.assertTrue(bool(np.all(np.isnan(bw_tile_1_res.areas.width_px[out_mask]))))

    def test_4_decided_skip_diag_switch_dispute_map_and_all_decided_pipeline(self) -> None:
        src, masks_h = _make_three_piece_dispute_sequence(all_decided=False, source_id="syn_cl52_disp3")
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)

            # 1) edge_blur_order=True, edge_blur_order_diag=False (default): skip decided pieces A & B!
            out_def, th_def = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35,
                overrides={"edge_blur_order": True, "edge_blur_order_diag": False},
                case_key="cl52_disp3",
            )
            c_def = th_def.cuts_final[1]
            d_def = th_def.hook_diagnostics["edge_blur_order"][1]
            print(f"\n=== TEST 4: DISPUTE MAP & SKIP ===\n  diag=False: { {k: v for k, v in d_def.items() if k not in ('pieces', 'dispute_table', 'multipiece_diag')} }")
            self.assertEqual(d_def["pieces_total"], 3)
            self.assertEqual(d_def["pieces_skipped_decided"], 2)
            self.assertEqual(d_def["pieces_measured"], 1)
            self.assertEqual(d_def["pieces_decided_by_blur"], 1)
            self.assertIsNone(c_def.edge_blur_dispute_mask)
            # Undecided Piece C must be decided by blur
            self.assertGreater(float(c_def.fg.numpy()[cv2.erode(masks_h["C"].astype(np.uint8), np.ones((7, 7), np.uint8)) > 0].mean()), 0.85)

            # 2) edge_blur_order=True, edge_blur_order_diag=True: measure ALL 3, emit Point 5 dispute map, 0.0 ULP unchanged!
            out_diag, th_diag = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35,
                overrides={"edge_blur_order": True, "edge_blur_order_diag": True},
                case_key="cl52_disp3",
            )
            c_diag = th_diag.cuts_final[1]
            d_diag = th_diag.hook_diagnostics["edge_blur_order"][1]
            print(f"  diag=True : { {k: v for k, v in d_diag.items() if k not in ('pieces', 'dispute_table', 'multipiece_diag')} }")
            self.assertEqual(d_diag["pieces_total"], 3)
            self.assertEqual(d_diag["pieces_measured"], 3)
            self.assertEqual(d_diag["pieces_skipped_decided"], 0)
            self.assertEqual(d_diag["pieces_agrees_decided"], 1)
            self.assertEqual(d_diag["pieces_disagrees_decided"], 1)
            self.assertEqual(d_diag["dispute_pieces"], 1)

            # StageCache invariant: toggling edge_blur_order_diag hits st1..2 and misses st3..7
            self.assertTrue(out_diag.station_cache_hit[1])
            self.assertTrue(out_diag.station_cache_hit[2])
            for st in range(3, 8):
                self.assertFalse(out_diag.station_cache_hit[st], f"diag toggle must MISS st{st}")

            # Verify Points 5+6+7 dispute table schema & rows
            dt_rows = d_diag["dispute_table"]
            self.assertEqual(len(dt_rows), 3)
            for row in dt_rows:
                for col in REQUIRED_DISPUTE_COLUMNS:
                    self.assertIn(col, row, f"Missing Points 5/6/7 column {col!r}")
            # Verify Change Log #53 #2 + Point 6: per-point outline measurements retained on FrameCutState
            op_pts = c_diag.edge_blur_outline_points
            self.assertIsNotNone(op_pts)
            self.assertIsInstance(op_pts, OutlinePointMeasurements)
            n_op = int(op_pts.y.numel())
            self.assertGreater(n_op, 100)
            for fld_name in ("x", "ny", "nx", "sigma_edge", "vote", "confidence", "silence_reason"):
                self.assertEqual(int(getattr(op_pts, fld_name).numel()), n_op, f"{fld_name} length mismatch")
            op_norm_err = float(torch.max(torch.abs(torch.hypot(op_pts.ny, op_pts.nx) - 1.0)).item())
            self.assertLess(op_norm_err, 1e-4, f"edge_blur_outline_points normals not unit length: err={op_norm_err}")
            self.assertGreater(int(torch.isfinite(op_pts.sigma_edge).sum().item()), 0, "Expected finite per-point sigma_edge")
            dispute_rows = [r for r in dt_rows if r["in_dispute"]]
            agree_rows = [r for r in dt_rows if r["motion_order_state"] == "decided" and not r["in_dispute"]]
            undec_rows = [r for r in dt_rows if r["motion_order_state"] == "undecided"]
            self.assertEqual(len(dispute_rows), 1)
            self.assertEqual(dispute_rows[0]["motion_order_sign"], +1)
            self.assertEqual(dispute_rows[0]["focus_answer"], -1)
            self.assertEqual(len(agree_rows), 1)
            self.assertEqual(agree_rows[0]["focus_answer"], +1)
            self.assertEqual(len(undec_rows), 1)
            self.assertEqual(undec_rows[0]["focus_answer"], +1)

            # Verify dispute_mask strictly covers Piece A's decided pixels and 0 false positives on B, C, or background!
            dm = c_diag.edge_blur_dispute_mask
            self.assertIsNotNone(dm)
            dm_np = dm.detach().cpu().numpy()
            er_k = np.ones((7, 7), dtype=np.uint8)
            in_a = cv2.erode(masks_h["A"].astype(np.uint8), er_k) > 0
            in_b = cv2.erode(masks_h["B"].astype(np.uint8), er_k) > 0
            in_c = cv2.erode(masks_h["C"].astype(np.uint8), er_k) > 0
            bg_only = ~(
                cv2.dilate((masks_h["A"] | masks_h["B"] | masks_h["C"]).astype(np.uint8), np.ones((9, 9), np.uint8)) > 0
            )
            self.assertTrue(bool(dm_np[in_a].all()), "dispute_mask must be True on Piece A decided pixels")
            self.assertEqual(int(dm_np[in_b].sum()), 0, "dispute_mask false positive on agreeing Piece B!")
            self.assertEqual(int(dm_np[in_c].sum()), 0, "dispute_mask false positive on undecided Piece C!")
            self.assertEqual(int(dm_np[bg_only].sum()), 0, "dispute_mask false positive on background!")

            # Verify save_dispute_map writes valid non-empty CSV + PNG matching dispute_mask
            out_dir = os.path.join(tdir, "dispute_out")
            csv_path, mask_path = ffh.save_dispute_map(out_dir, "k1", dt_rows, dm)
            self.assertTrue(os.path.isfile(csv_path) and os.path.getsize(csv_path) > 0)
            self.assertIsNotNone(mask_path)
            assert mask_path is not None
            self.assertTrue(os.path.isfile(mask_path) and os.path.getsize(mask_path) > 0)
            with open(csv_path, "r", encoding="utf-8", newline="") as fh:
                reader = csv.DictReader(fh)
                self.assertEqual(tuple(reader.fieldnames or ()), REQUIRED_DISPUTE_COLUMNS)
                parsed = list(reader)
            self.assertEqual(len(parsed), 3)
            png_u8 = cv2.imread(mask_path, cv2.IMREAD_GRAYSCALE)
            self.assertIsNotNone(png_u8)
            np.testing.assert_array_equal(png_u8 > 127, dm_np)

            # CRITICAL INVARIANT: ZERO picture change from Point 5 (0.0 ULP bit-equal!)
            self.assertTrue(torch.equal(out_diag.O, out_def.O), "diag=True changed O!")
            self.assertTrue(torch.equal(out_diag.C, out_def.C), "diag=True changed C!")
            self.assertTrue(torch.equal(out_diag.fr, out_def.fr), "diag=True changed fr!")
            self.assertTrue(torch.equal(out_diag.idx, out_def.idx), "diag=True changed idx!")
            self.assertTrue(torch.equal(c_diag.fg, c_def.fg), "diag=True changed fg!")

            # 3) All-decided frame with edge_blur_order=True, diag=False -> skipped_all_decided & 0.0 ULP L12!
            src_all, _ = _make_three_piece_dispute_sequence(all_decided=True, source_id="syn_cl52_alldec")
            out_l12_all, _ = _run_full_with_spies(
                pipe, src_all, pair_k=1, s=0.35, overrides={"edge_blur_order": False}, case_key="cl52_alldec"
            )
            out_ebo_all, th_ebo_all = _run_full_with_spies(
                pipe, src_all, pair_k=1, s=0.35,
                overrides={"edge_blur_order": True, "edge_blur_order_diag": False},
                case_key="cl52_alldec",
            )
            d_all = th_ebo_all.hook_diagnostics["edge_blur_order"][1]
            print(f"  all-decided: status={d_all['blur_cache_status']} measured={d_all['pieces_measured']} skipped={d_all['pieces_skipped_decided']}")
            self.assertEqual(d_all["blur_cache_status"], "skipped_all_decided")
            self.assertEqual(d_all["pieces_measured"], 0)
            self.assertGreaterEqual(d_all["pieces_skipped_decided"], 1)
            self.assertTrue(torch.equal(out_ebo_all.O, out_l12_all.O))
            self.assertTrue(torch.equal(out_ebo_all.C, out_l12_all.C))
            self.assertTrue(torch.equal(out_ebo_all.fr, out_l12_all.fr))
            self.assertTrue(torch.equal(out_ebo_all.idx, out_l12_all.idx))

    def test_5_tile_local_blur_width_exact_parity_and_unknown_invariant(self) -> None:
        H4, W4 = 512, 640
        yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
        bg = _blur_2d(_make_checker(H4, W4, 7101, 200.0, 420.0, period_px=36.0), 1.0)
        fg1 = _blur_2d(_make_checker(H4, W4, 7102, 580.0, 860.0, period_px=36.0), 0.8)
        fg2 = _blur_2d(_make_checker(H4, W4, 7103, 580.0, 860.0, period_px=36.0), 4.5)
        img = bg.copy()
        lbl = np.zeros((H4, W4), dtype=np.int32)

        # Two localized pieces in the upper half; lower-right holds crisp decoy edges OUTSIDE active_mask!
        for pid, (x0, x1, y0, y1, fg, sig_e) in enumerate(
            [
                (48.0, 128.0, 48.0, 128.0, fg1, 0.8),
                (384.0, 464.0, 64.0, 144.0, fg2, 4.5),
            ],
            start=1,
        ):
            dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
            alpha = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * sig_e)))
            img = alpha * fg + (1.0 - alpha) * img
            lbl = np.where(dist_in >= 0.0, pid, lbl)

        # Decoy sharp high-contrast block strictly outside active outline tiles (bottom-right corner)
        decoy_y0, decoy_y1, decoy_x0, decoy_x1 = 360, 472, 460, 596
        img[decoy_y0:decoy_y1, decoy_x0:decoy_x1] = np.where(
            (((xx[decoy_y0:decoy_y1, decoy_x0:decoy_x1] // 24) + (yy[decoy_y0:decoy_y1, decoy_x0:decoy_x1] // 24)) % 2) == 0,
            120.0,
            900.0,
        )

        rng = np.random.default_rng(7199)
        y10 = np.clip(img + rng.normal(0.0, 1.0, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
        gv = np.full(((H4 + 15) // 16, (W4 + 15) // 16), 1.0, dtype=np.float32)
        vel = np.zeros((2, H4, W4), dtype=np.float32)

        outline = _outline_from_labels(lbl)
        needed = ffh._outline_needed_band_mask(outline, H4, W4)
        self.assertFalse(bool(np.any(needed[decoy_y0:decoy_y1, decoy_x0:decoy_x1])))

        bw_full = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10)
        bw_tile = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)

        # Negative control: full-frame MUST detect valid edges inside the decoy region outside active_mask
        decoy_full_edges = int(np.count_nonzero(bw_full.edges.edge_mask[decoy_y0:decoy_y1, decoy_x0:decoy_x1]))
        self.assertGreater(decoy_full_edges, 20, "Negative control: decoy block must have real full-frame edges")

        # Active tiles: bit-identical edge_mask, width_px, confidence (max_abs_diff == 0.0!)
        tile_px = np.repeat(
            np.repeat(
                ffh._mask_to_tile_grid(needed, TD_CELL_PX),
                TD_CELL_PX,
                axis=0,
            ),
            TD_CELL_PX,
            axis=1,
        )[:H4, :W4]
        out_px = ~tile_px
        self.assertTrue(np.any(tile_px) and np.any(out_px))

        np.testing.assert_array_equal(bw_tile.edges.edge_mask[tile_px], bw_full.edges.edge_mask[tile_px])
        act_e = tile_px & bw_full.edges.edge_mask
        self.assertGreater(int(np.count_nonzero(act_e)), 50)
        max_dw = float(np.max(np.abs(bw_tile.edges.width_px[act_e] - bw_full.edges.width_px[act_e])))
        max_dc = float(np.max(np.abs(bw_tile.edges.confidence[act_e] - bw_full.edges.confidence[act_e])))
        print(
            f"\n=== TEST 5: TILE-LOCAL BLUR_WIDTH PARITY ===\n"
            f"  active_tile_frac={bw_tile.diagnostics['active_tile_fraction']:.3f} | "
            f"active_edges={int(np.count_nonzero(act_e))} | decoy_full_edges={decoy_full_edges} | "
            f"max_dw={max_dw:.6g} | max_dc={max_dc:.6g}"
        )
        self.assertEqual(max_dw, 0.0, f"Active-tile width_px drifted: max_abs_diff={max_dw}")
        self.assertEqual(max_dc, 0.0, f"Active-tile confidence drifted: max_abs_diff={max_dc}")

        # Inactive tiles: hard unknown invariant!
        self.assertFalse(bool(np.any(bw_tile.edges.edge_mask[out_px])))
        self.assertFalse(bool(np.any(bw_tile.areas.valid[out_px])))
        self.assertTrue(bool(np.all(np.isnan(bw_tile.areas.width_px[out_px]))))
        self.assertTrue(bool(np.all(bw_tile.areas.confidence[out_px] == 0.0)))
        inactive_cells = ~ffh._mask_to_tile_grid(needed, TD_CELL_PX)
        self.assertFalse(bool(np.any(bw_tile.cells_16px.valid[inactive_cells])))
        self.assertTrue(bool(np.all(np.isnan(bw_tile.cells_16px.width_px[inactive_cells]))))
        self.assertTrue(bool(np.all(bw_tile.cells_16px.confidence[inactive_cells] == 0.0)))

    def test_6_label_free_measure_first_silence_reasons_and_opposite_stretches(self) -> None:
        print("\n=== TEST 6: LABEL-FREE MEASURE-FIRST, SILENCE REASONS & OPPOSITE STRETCHES ===")

        def _assert_point_invariants(pts: OutlinePointMeasurements, label: str) -> None:
            self.assertIsNone(pts.side_0_label, f"{label}: side_0_label must be None when label-free")
            self.assertIsNone(pts.side_1_label, f"{label}: side_1_label must be None when label-free")
            n_p = int(pts.y.numel())
            self.assertGreater(n_p, 0, f"{label}: expected non-empty outline points")
            for fld_name in (
                "x", "ny", "nx", "sigma_edge", "vote", "confidence", "silence_reason",
                "total_blur_vote", "total_blur_confidence", "total_blur_sigma_edge",
                "total_blur_sigma_side0", "total_blur_sigma_side1",
                "sigma_side0", "sigma_side1", "spread_side0", "spread_side1",
            ):
                fld_t = getattr(pts, fld_name)
                self.assertIsNotNone(fld_t, f"{label}: {fld_name} must not be None")
                self.assertEqual(int(fld_t.numel()), n_p, f"{label}: {fld_name} length mismatch")
            # Change Log #54 Stage 1: side blur widths & spreads must be non-negative wherever finite, never ±Inf
            for s_name in ("sigma_side0", "sigma_side1", "spread_side0", "spread_side1"):
                s_t = getattr(pts, s_name)
                self.assertFalse(bool(torch.isinf(s_t).any().item()), f"{label}: {s_name} contains ±Inf")
                fin_s = torch.isfinite(s_t)
                if bool(fin_s.any()):
                    self.assertTrue(bool((s_t[fin_s] >= 0.0).all().item()), f"{label}: {s_name} has negative finite value")
            norm_err = float(torch.max(torch.abs(torch.hypot(pts.ny, pts.nx) - 1.0)).item())
            self.assertLess(norm_err, 1e-4, f"{label}: normals not unit length (max_err={norm_err})")
            # Exact 1-to-1 silence-reason invariant
            self.assertTrue(
                torch.equal(pts.vote != 0, pts.silence_reason == int(SilenceReason.VOTED)),
                f"{label}: (vote != 0) != (silence_reason == VOTED)",
            )
            self.assertEqual(
                sum(int(v) for v in pts.abstain_reasons.values()),
                int((pts.vote == 0).sum().item()),
                f"{label}: sum(abstain_reasons) != count(vote == 0)",
            )

        # (a) Auto-extracted AND explicit-point label-free calls on Marshall Case 1 (+1) & Case 3 (-1)
        for cname, a_in_front, sig_t, sig_b, exp_vote in (
            ("front_sharp_blur_bg", True, 1.0, 4.5, +1),
            ("behind_sharp_wall", False, 4.5, 1.0, -1),
        ):
            y10, mask_a, gv, vel = _render_marshall_single(
                a_in_front=a_in_front, sigma_thing=sig_t, sigma_bg=sig_b, seed=6100 + (0 if exp_vote > 0 else 73)
            )
            H4, W4 = y10.shape
            bw = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10)
            sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw.block_px, CPU)
            Y_t = torch.from_numpy(y10)
            lbl_t = torch.from_numpy(mask_a)

            # Truly label-free auto-extraction from BlurWidthResult.edges (NO labels, NO points, NO normals)
            pts_auto = measure_outline_points(Y_t, focus_map=bw, sigma_grain=sg, piece_labels=None)
            _assert_point_invariants(pts_auto, f"{cname}/auto")
            self.assertTrue(pts_auto.diagnostics.get("label_free", False))

            # Truly label-free with explicit boundary coords & outward normals, then aggregate by label
            outline_np = _outline_from_labels(mask_a)
            by_np, bx_np = np.nonzero(outline_np)
            by_t = torch.from_numpy(by_np.astype(np.int64))
            bx_t = torch.from_numpy(bx_np.astype(np.int64))
            ma_f = (lbl_t > 0).float()
            signed = (1.0 - ma_f) - ma_f
            k_g = torch.exp(-0.5 * (torch.arange(-6, 7, dtype=torch.float32) / 2.0) ** 2)
            k_g = k_g / k_g.sum()
            sm = Fn.conv2d(Fn.pad(signed[None, None], (6, 6, 6, 6), mode="replicate"), k_g.view(1, 1, 1, -1))
            sm = Fn.conv2d(sm, k_g.view(1, 1, -1, 1))[0, 0]
            gx = sm[by_t, (bx_t + 1).clamp(max=W4 - 1)] - sm[by_t, (bx_t - 1).clamp(min=0)]
            gy = sm[(by_t + 1).clamp(max=H4 - 1), bx_t] - sm[(by_t - 1).clamp(min=0), bx_t]
            gn = torch.hypot(gx, gy).clamp(min=1e-12)
            pts_exp = measure_outline_points(
                Y_t, focus_map=bw, sigma_grain=sg,
                points_yx=(by_t, bx_t), normals_nyx=(gy / gn, gx / gn), piece_labels=None,
            )
            _assert_point_invariants(pts_exp, f"{cname}/explicit")
            # Textured Marshall Case 1/3 outlines must carry finite non-negative side widths & spreads
            for s_name in ("sigma_side0", "sigma_side1", "spread_side0", "spread_side1"):
                s_t = getattr(pts_exp, s_name)
                n_fin_s = int(torch.isfinite(s_t).sum().item())
                self.assertGreater(n_fin_s, 0, f"{cname}/explicit: expected finite values in {s_name}")
            voted_m = pts_exp.vote != 0
            if bool(voted_m.any()):
                self.assertTrue(bool(torch.isfinite(pts_exp.sigma_side0[voted_m]).all().item()))
                self.assertTrue(bool(torch.isfinite(pts_exp.sigma_side1[voted_m]).all().item()))
            agg = aggregate_outline_votes_by_piece(pts_exp, piece_labels=lbl_t, num_pieces=1)
            pv_agg = int(agg.piece_vote[0].item())
            print(f"  {cname}: auto_pts={int(pts_auto.y.numel())} exp_pts={int(pts_exp.y.numel())} agg_vote={pv_agg:+d} (exp={exp_vote:+d})")
            self.assertEqual(pv_agg, exp_vote, f"{cname}: label-free aggregate vote mismatch")

        # (b) Bimodal "two things in one piece" rectangle (left half sharp-front +1, right half behind-sharp-wall -1)
        H4, W4 = 256, 384
        yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
        mid_x = W4 // 2
        bg_sharp = _blur_2d(_make_checker(H4, W4, 6201, 200.0, 440.0, period_px=36.0), 0.8)
        bg_blur = _blur_2d(_make_checker(H4, W4, 6201, 200.0, 440.0, period_px=36.0), 4.5)
        fg_sharp = _blur_2d(_make_checker(H4, W4, 6202, 580.0, 880.0, period_px=36.0), 0.8)
        fg_blur = _blur_2d(_make_checker(H4, W4, 6202, 580.0, 880.0, period_px=36.0), 4.5)
        bg_bi = np.where(xx < mid_x, bg_blur, bg_sharp).astype(np.float32)
        fg_bi = np.where(xx < mid_x, fg_sharp, fg_blur).astype(np.float32)
        x0, x1, y0, y1 = 64.0, 320.0, 72.0, 184.0
        dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
        alpha_bi = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * 0.8)))
        rng = np.random.default_rng(6299)
        y10_bi = np.clip(alpha_bi * fg_bi + (1.0 - alpha_bi) * bg_bi + rng.normal(0.0, 1.0, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
        lbl_bi = (dist_in >= 0.0).astype(np.int32)
        gv_bi = np.full(((H4 + 15) // 16, (W4 + 15) // 16), 1.0, dtype=np.float32)
        vel_bi = np.zeros((2, H4, W4), dtype=np.float32)

        outline_bi = _outline_from_labels(lbl_bi)
        needed_bi = ffh._outline_needed_band_mask(outline_bi, H4, W4)
        bw_bi = compute_blur_width(y10_bi, grain_var_N=gv_bi, motion_xy=vel_bi, bits=10, active_mask=needed_bi)
        sg_bi = ffh._grain_var_to_sigma_tensor(gv_bi, H4, W4, bw_bi.block_px, CPU)
        mp_bi = run_edge_blur_order_multipiece(
            torch.from_numpy(y10_bi), torch.from_numpy(lbl_bi), focus_map=bw_bi, sigma_grain=sg_bi,
            num_pieces=1, v_a=torch.from_numpy(vel_bi), v_b=torch.from_numpy(vel_bi), motion_unit="full_px",
        )
        self.assertEqual(int(mp_bi.piece_vote.numel()), 1, "Point 6 must report only, NEVER split pieces")
        lpos = int(mp_bi.piece_longest_pos_stretch_px[0].item())
        lneg = int(mp_bi.piece_longest_neg_stretch_px[0].item())
        hopp = bool(mp_bi.piece_has_opposite_stretches[0].item())
        print(f"  bimodal single piece: longest_pos={lpos}px longest_neg={lneg}px has_opposite_stretches={hopp}")
        self.assertTrue(hopp, f"Expected bimodal piece flagged has_opposite_stretches=True (pos={lpos}, neg={lneg})")
        self.assertGreaterEqual(lpos, 32)
        self.assertGreaterEqual(lneg, 32)

        # Negative control: uniform-depth single piece MUST have has_opposite_stretches == False
        y_u, lbl_u, gv_u, vel_u = _render_marshall_single(a_in_front=True, sigma_thing=1.0, sigma_bg=4.5, seed=6333)
        bw_u = compute_blur_width(y_u, grain_var_N=gv_u, motion_xy=vel_u, bits=10)
        sg_u = ffh._grain_var_to_sigma_tensor(gv_u, y_u.shape[0], y_u.shape[1], bw_u.block_px, CPU)
        mp_u = run_edge_blur_order_multipiece(
            torch.from_numpy(y_u), torch.from_numpy(lbl_u), focus_map=bw_u, sigma_grain=sg_u,
            num_pieces=1, v_a=torch.from_numpy(vel_u), v_b=torch.from_numpy(vel_u), motion_unit="full_px",
        )
        self.assertFalse(bool(mp_u.piece_has_opposite_stretches[0].item()), "Uniform-depth negative control must NOT flag opposite stretches")

        # (c) Plain unmeasurable side negative control (CL#54 Stage 1): Side 0 MUST be NaN, never fake 0.0!
        Hp, Wp = 192, 256
        _yyp, xxp = np.mgrid[0:Hp, 0:Wp].astype(np.float64)
        tex_right = _blur_2d(_make_checker(Hp, Wp, 6401, 560.0, 860.0, period_px=36.0), 0.8)
        y_plain = np.where(xxp < 128.0, 40.0, tex_right).astype(np.float32)
        gv_plain = np.full(((Hp + 15) // 16, (Wp + 15) // 16), 1.0, dtype=np.float32)
        vel_plain = np.zeros((2, Hp, Wp), dtype=np.float32)
        bw_plain = compute_blur_width(y_plain, grain_var_N=gv_plain, motion_xy=vel_plain, bits=10)
        sg_plain = ffh._grain_var_to_sigma_tensor(gv_plain, Hp, Wp, bw_plain.block_px, CPU)
        by_p = torch.arange(40, 152, dtype=torch.int64)
        bx_p = torch.full_like(by_p, 128)
        ny_p = torch.zeros(int(by_p.numel()), dtype=torch.float32)
        nx_p = torch.ones(int(by_p.numel()), dtype=torch.float32)  # points plain Side 0 (-n) -> textured Side 1 (+n)
        pts_plain = measure_outline_points(
            torch.from_numpy(y_plain), focus_map=bw_plain, sigma_grain=sg_plain,
            points_yx=(by_p, bx_p), normals_nyx=(ny_p, nx_p), piece_labels=None,
        )
        _assert_point_invariants(pts_plain, "plain_side_neg_ctrl")
        self.assertTrue(bool(torch.isnan(pts_plain.sigma_side0).all().item()), "Plain Side 0 sigma_side0 must be NaN, never 0.0!")
        self.assertTrue(bool(torch.isnan(pts_plain.spread_side0).all().item()), "Plain Side 0 spread_side0 must be NaN, never 0.0!")
        self.assertGreater(int(torch.isfinite(pts_plain.sigma_side1).sum().item()), 0, "Textured Side 1 sigma_side1 must be measured")
        self.assertTrue(bool((pts_plain.vote == 0).all().item()), "Plain-side boundary must abstain")
        self.assertTrue(bool((pts_plain.silence_reason == int(SilenceReason.PLAIN_SIDE)).all().item()))
        print(f"  plain-side neg-ctrl: side0 all-NaN OK | side1 finite={int(torch.isfinite(pts_plain.sigma_side1).sum().item())}/{int(by_p.numel())} | all PLAIN_SIDE")

    def test_7_total_blur_moving_smeared_countertest_and_jockey247_pair0(self) -> None:
        print("\n=== TEST 7: POINT 7 TOTAL BLUR (NO DECISION) ===")

        # (a) Synthetic counter-test: moving smeared thing (vx=24 full-px/frame, L=12 px box blur)
        #     IN FRONT of sharp still background (both lens sigma=0.7 px)
        H4, W4 = 320, 384
        yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
        vx_full = 24.0
        tau = 0.5
        box_len = 12
        k_mot = np.ones((1, box_len), dtype=np.float32) / float(box_len)

        def _smear_h(arr: np.ndarray) -> np.ndarray:
            return cv2.filter2D(arr.astype(np.float32), cv2.CV_32F, k_mot, borderType=cv2.BORDER_REPLICATE)

        bg_still = _blur_2d(_make_checker(H4, W4, 7201, 180.0, 420.0, period_px=48.0), 0.7)
        fg_lens = _blur_2d(_make_checker(H4, W4, 7202, 580.0, 900.0, period_px=48.0), 0.7)
        fg_smeared = _smear_h(fg_lens)
        x0, x1, y0, y1 = 128.0, 256.0, 96.0, 224.0
        dist_in = np.minimum(np.minimum(xx - x0, x1 - xx), np.minimum(yy - y0, y1 - yy))
        hard_fg = (dist_in >= 0.0).astype(np.float32)
        alpha_fg = _smear_h(_blur_2d(hard_fg, 0.7))
        rng = np.random.default_rng(7299)
        y10_sm = np.clip(alpha_fg * fg_smeared + (1.0 - alpha_fg) * bg_still + rng.normal(0.0, 1.0, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
        lbl_sm = (alpha_fg >= 0.5).astype(np.int32)
        gv_sm = np.full(((H4 + 15) // 16, (W4 + 15) // 16), 1.0, dtype=np.float32)
        vel_sm = np.zeros((2, H4, W4), dtype=np.float32)
        vel_sm[0] = np.where(lbl_sm > 0, np.float32(vx_full), np.float32(0.0))

        outline_sm = _outline_from_labels(lbl_sm)
        needed_sm = ffh._outline_needed_band_mask(outline_sm, H4, W4)
        bw_sm = compute_blur_width(y10_sm, grain_var_N=gv_sm, motion_xy=vel_sm, bits=10, shutter_duty=tau, active_mask=needed_sm)
        sg_sm = ffh._grain_var_to_sigma_tensor(gv_sm, H4, W4, bw_sm.block_px, CPU)
        v_t = torch.from_numpy(vel_sm)
        mp_sm = run_edge_blur_order_multipiece(
            torch.from_numpy(y10_sm), torch.from_numpy(lbl_sm), focus_map=bw_sm, sigma_grain=sg_sm,
            num_pieces=1, v_a=v_t, v_b=v_t, motion_unit="full_px", shutter_duty=tau,
        )
        opt_v = int(mp_sm.piece_vote[0].item())
        tot_v = int(mp_sm.piece_total_blur_vote[0].item())
        op_sm = mp_sm.outline_points
        assert op_sm is not None
        is_vert = op_sm.nx.abs() >= 0.85
        is_horiz = op_sm.ny.abs() >= 0.85
        v_pos = int((op_sm.total_blur_vote[is_vert] > 0).sum().item())
        v_neg = int((op_sm.total_blur_vote[is_vert] < 0).sum().item())
        h_sil = int((op_sm.total_blur_vote[is_horiz] == 0).sum().item())
        h_vot = int((op_sm.total_blur_vote[is_horiz] != 0).sum().item())
        print(
            f"  (a) smeared-in-front: opt_vote={opt_v:+d} total_blur_vote={tot_v:+d} "
            f"| vert(+{v_pos}/-{v_neg}) | horiz(silent={h_sil}/voted={h_vot})"
        )
        self.assertEqual(opt_v, 0, f"Expected optical vote silent (0) under fast horizontal smear, got {opt_v}")
        self.assertEqual(tot_v, +1, f"Expected Point 7 total_blur_vote == +1 ('smeared thing in front'), got {tot_v}")
        self.assertGreater(v_pos, 20, "Vertical smeared edges must vote +1 under Point 7")
        self.assertGreater(v_pos, v_neg, "Vertical edges must strongly favor smeared box (+1 over -1)")
        self.assertGreater(h_sil, h_vot, "Horizontal parallel edges must stay mostly silent under Point 7")

        # Negative control: ZERO decision from Point 7 on undecided (q=0.0) moving smeared thing!
        H, W = H4 // 2, W4 // 2
        HC, WC = H // 4, W // 4
        Y_t = torch.from_numpy(y10_sm)
        UV_t = torch.full((2, H, W), 512.0, dtype=torch.float32)
        I_h = ops.half_frame(Y_t, UV_t)
        lbl_h = torch.from_numpy(lbl_sm[::2, ::2] > 0)
        va_h = torch.zeros((2, H, W), dtype=torch.float32)
        vb_h = torch.zeros((2, H, W), dtype=torch.float32)
        va_h[0] = torch.where(lbl_h, torch.full((H, W), vx_full * 0.5), torch.zeros((H, W)))
        vb_h[0] = torch.where(lbl_h, torch.full((H, W), -vx_full * 0.5), torch.zeros((H, W)))
        owner_sm = {
            1: _build_owner_dict(
                H, W, I_h, va_h, vb_h,
                torch.zeros((HC, WC), dtype=torch.float32),
                torch.zeros((2, HC, WC), dtype=torch.float32),
                torch.zeros((2, HC, WC), dtype=torch.float32),
                sc=4.0,
            )
        }
        src_sm = StoredOwnerSyntheticSource(
            frames_yu=[(Y_t, UV_t), (Y_t, UV_t), (Y_t, UV_t)],
            raw_pairs={},
            camera_pairs={},
            owner_maps=owner_sm,
            source_id="syn_smear_nodec",
            grain_var_fn=lambda _i: gv_sm,
        )
        grid_sm = ops.get_grid(H, W, CPU)
        P_sm = ops.owner_from_stored(owner_sm[1], CPU)
        wa_sm = torch.zeros((2, H, W), dtype=torch.float32)
        wb_sm = torch.zeros((2, H, W), dtype=torch.float32)
        d_sm = torch.minimum((P_sm.va - wa_sm).norm(dim=0), (P_sm.vb - wb_sm).norm(dim=0))
        o_sm = dict(ops.PLAIN_D0)
        T_sm = o_sm["tol"] + 0.03 * wa_sm.norm(dim=0)
        q_sm = torch.zeros((H, W), dtype=torch.float32)
        mi_sm = MotionInOutput(
            motion_source="raw", opt4_active=False, opt4_scale=1.0, opt4_hold=False,
            raw_pairs={}, trust_pairs={}, walls={1: (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))},
            camera_status={1: "stored_cam"},
        )
        with tempfile.TemporaryDirectory() as tdir:
            q_eff_sm, _, _, _, diag_sm = ffh.apply_edge_blur_order_round0(
                src_sm, 1, P_sm, mi_sm, Y_t, d_sm, T_sm, q_sm, grid_sm, CPU, o_sm,
                measure_decided=False, blur_cache_dir=tdir,
            )
        self.assertEqual(diag_sm["pieces_decided_by_blur"], 0, "Point 7 MUST NEVER decide undecided pieces!")
        self.assertEqual(diag_sm["dispute_table"][0]["focus_answer"], 0)
        self.assertEqual(diag_sm["dispute_table"][0]["total_blur_answer"], +1)
        self.assertTrue(torch.equal(q_eff_sm, q_sm), "q_ord_eff must be 0.0 ULP bit-equal to q_ord when only Point 7 votes!")

        # (b) Real CPU read-only Jockey_247 pair 0 Frame 1 check
        manifest = load_manifest()
        j_spec = next((r for r in manifest["full"]["races"] if r["id"] == "Jockey_247"), None)
        self.assertIsNotNone(j_spec, "Jockey_247 spec missing from manifests/test_sets.json")
        src_j = RaceCutoutSource(j_spec, manifest, CPU)
        fi_j = 1
        clip_path = src_j._clip["path"]
        self.assertTrue(os.path.isfile(clip_path), f"Jockey_247 clip file missing: {clip_path}")
        stored_j = src_j.stored_owner_map(fi_j)
        self.assertIsNotNone(stored_j, "Jockey_247 frame 1 stored_owner_map missing")

        Y4_j, _, I_h_j = src_j.frame(fi_j)
        P_j = ops.owner_from_stored(stored_j, CPU)
        Hj, Wj = int(I_h_j.shape[-2]), int(I_h_j.shape[-1])
        grid_j = ops.get_grid(Hj, Wj, CPU)
        wa_cell = getattr(P_j, "wa", None)
        wb_cell = getattr(P_j, "wb", None)
        if wa_cell is None:
            cp_f = src_j.camera_pair(fi_j, grid_j.HC, grid_j.WC, CPU)
            wa_cell = cp_f[0] if cp_f is not None else None
        if wb_cell is None:
            cp_b = src_j.camera_pair(fi_j - 1, grid_j.HC, grid_j.WC, CPU)
            wb_cell = cp_b[1] if cp_b is not None else None
        self.assertIsNotNone(wa_cell, "Jockey_247 frame 1 wa unavailable")
        self.assertIsNotNone(wb_cell, "Jockey_247 frame 1 wb unavailable")
        up_j = lambda z: Fn.interpolate(z.to(CPU).float()[None], scale_factor=4, mode="bilinear", align_corners=False)[0]
        wa_j = up_j(wa_cell)
        wb_j = up_j(wb_cell)
        d_j = torch.minimum((P_j.va.to(CPU).float() - wa_j).norm(dim=0), (P_j.vb.to(CPU).float() - wb_j).norm(dim=0))
        o_j = dict(ops.PLAIN_D0)
        T_j = o_j["tol"] + 0.03 * wa_j.norm(dim=0)
        q_j = ops.u4(P_j.q.to(CPU).float()) if P_j.q is not None else torch.ones((Hj, Wj), dtype=torch.float32)
        mi_j = MotionInOutput(
            motion_source="raw", opt4_active=False, opt4_scale=1.0, opt4_hold=False,
            raw_pairs={}, trust_pairs={}, walls={fi_j: (wa_cell, wb_cell)},
            camera_status={fi_j: "stored_cam"},
        )
        with tempfile.TemporaryDirectory() as tdir:
            q_eff_j, _, dm_j, pts_j, diag_j = ffh.apply_edge_blur_order_round0(
                src_j, fi_j, P_j, mi_j, Y4_j, d_j, T_j, q_j, grid_j, CPU, o_j,
                measure_decided=True, blur_cache_dir=tdir,
            )
        self.assertTrue(torch.equal(q_eff_j, q_j), "Jockey_247: Point 7/diag must be 0.0 ULP zero change to q_ord!")
        self.assertIsNotNone(dm_j)
        self.assertIsNotNone(pts_j)
        dt_j = diag_j["dispute_table"]
        # Map raw piece_id to compact label (1..K) matching diag_j["dispute_table"] order when measure_decided=True
        jockey_hits = [(ci + 1, r) for ci, r in enumerate(dt_j) if int(r["piece_id"]) == 1]
        self.assertEqual(len(jockey_hits), 1, f"Expected pid=1 in Jockey_247 dispute_table; got {[r['piece_id'] for r in dt_j]}")
        jockey_ci, jockey_row = jockey_hits[0]
        in_sleeve = (
            (pts_j.x >= 2100) & (pts_j.x <= 2260)
            & (pts_j.y >= 500) & (pts_j.y <= 820)
            & (pts_j.side_0_label == jockey_ci)
        )
        pos_sleeve = int((pts_j.total_blur_vote[in_sleeve] > 0).sum().item())
        neg_sleeve = int((pts_j.total_blur_vote[in_sleeve] < 0).sum().item())
        print(
            f"  (b) Jockey_247 f1 pid=1: sleeve/post (+{pos_sleeve}/-{neg_sleeve}) | "
            f"total_blur_answer={jockey_row['total_blur_answer']:+d} in_dispute={jockey_row['total_blur_in_dispute']}"
        )
        self.assertGreater(pos_sleeve, 50, f"Expected >50 positive Point 7 votes on sleeve/post edge, got {pos_sleeve}")
        self.assertEqual(neg_sleeve, 0, f"Expected 0 negative Point 7 votes on sleeve/post edge, got {neg_sleeve}")
        self.assertEqual(int(jockey_row["total_blur_answer"]), +1)
        self.assertFalse(bool(jockey_row["total_blur_in_dispute"]))

        # Verify wrongly-decided .97 white-post patch (area_half_px == 396)
        post_hits = [(ci + 1, r) for ci, r in enumerate(dt_j) if int(r["area_half_px"]) == 396]
        self.assertGreaterEqual(len(post_hits), 1, "Expected area_half_px==396 white-post patch in Jockey_247 f1")
        # Rebuild CC map to confirm overlap with x in [2100..2260], y in [500..820] (half-res [1050..1130], [250..410])
        bar_hj = ffh._detect_dark_bar_half(Y4_j)
        cand_hj = ((d_j > T_j) & (~bar_hj)).detach().cpu().numpy().astype(np.uint8)
        _, l_cc_j, _, _ = cv2.connectedComponentsWithStats(cand_hj, connectivity=8)
        matched_post = None
        for _ci_p, r_p in post_hits:
            p_mask = l_cc_j == int(r_p["piece_id"])
            ov_px = int(np.count_nonzero(p_mask[250:411, 1050:1131]))
            if ov_px > 0:
                matched_post = (r_p, p_mask)
                break
        self.assertIsNotNone(matched_post, "No area_half_px==396 patch overlapped x=[2100..2260], y=[500..820]")
        post_row, post_mask_h = matched_post
        print(
            f"  (b) Jockey_247 f1 post pid={post_row['piece_id']} area={post_row['area_half_px']}: "
            f"motion={post_row['motion_order_sign']:+d} total_blur={post_row['total_blur_answer']:+d} "
            f"in_dispute={post_row['total_blur_in_dispute']}"
        )
        self.assertEqual(int(post_row["motion_order_sign"]), +1)
        self.assertEqual(int(post_row["total_blur_answer"]), -1)
        self.assertTrue(bool(post_row["total_blur_in_dispute"]))
        dm_j_np = dm_j.detach().cpu().numpy()
        self.assertGreater(int(np.count_nonzero(dm_j_np & post_mask_h)), 0, "White-post patch must appear in dispute_mask_half")

    def test_8_bit_repeatability_same_process_and_fresh_processes(self) -> None:
        print("\n=== TEST 8: POINT 8 BIT-EXACT REPEATABILITY ===")
        # Static invariant: ZERO `.index_add_(` calls remaining in focus_edge_switches.py
        fes_path = _DJ_ROOT / "stations" / "focus_edge_switches.py"
        fes_text = fes_path.read_text(encoding="utf-8")
        n_idx_add = fes_text.count(".index_add_(")
        self.assertEqual(n_idx_add, 0, f"focus_edge_switches.py still contains {n_idx_add} '.index_add_(' calls!")

        compare_fields = (
            "piece_vote",
            "piece_vote_pos_px",
            "piece_vote_neg_px",
            "piece_net_margin",
            "px_vote",
            "px_confidence",
            "px_sigma_edge",
            "px_silence_reason",
            "piece_total_blur_vote",
            "piece_total_blur_pos_px",
            "piece_total_blur_neg_px",
        )

        def _extract_dict(mp_out) -> Dict[str, torch.Tensor]:
            return {k: getattr(mp_out, k).detach().cpu().clone() for k in compare_fields}

        def _assert_bit_equal(ref: Dict[str, torch.Tensor], cur: Dict[str, torch.Tensor], tag: str) -> None:
            for k in compare_fields:
                a, b = ref[k], cur[k]
                if a.is_floating_point():
                    same = bool(torch.equal(a, b)) or (
                        tuple(a.shape) == tuple(b.shape)
                        and bool(torch.equal(torch.isnan(a), torch.isnan(b)))
                        and bool(torch.equal(torch.nan_to_num(a, nan=0.0), torch.nan_to_num(b, nan=0.0)))
                    )
                    self.assertTrue(same, f"{tag}: float tensor {k} drifted!")
                else:
                    self.assertTrue(bool(torch.equal(a, b)), f"{tag}: tensor {k} drifted!")

        H4, W4 = 512, 896
        y10, lbl, gv, vel, _ = _render_multipiece_scene(
            H4=H4, W4=W4, n_pieces=10, box_size=64, include_close_pair=True, mixed_regimes=True, seed=8888
        )
        outline = _outline_from_labels(lbl)
        needed = ffh._outline_needed_band_mask(outline, H4, W4)

        def _run_once() -> Dict[str, torch.Tensor]:
            bw = compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)
            sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw.block_px, CPU)
            mp = run_edge_blur_order_multipiece(
                torch.from_numpy(y10), torch.from_numpy(lbl), focus_map=bw, sigma_grain=sg,
                num_pieces=10, v_a=torch.from_numpy(vel), v_b=torch.from_numpy(vel), motion_unit="full_px",
            )
            return _extract_dict(mp)

        r_same_1 = _run_once()
        r_same_2 = _run_once()
        _assert_bit_equal(r_same_1, r_same_2, "same_process_run2")

        with tempfile.TemporaryDirectory() as tdir:
            inp_npz = os.path.join(tdir, "rep_in.npz")
            np.savez(inp_npz, y10=y10, lbl=lbl, gv=gv, vel=vel, needed=needed)
            sub_code = (
                "import os, sys, numpy as np, torch\n"
                "os.environ['CUDA_VISIBLE_DEVICES']='-1'\n"
                "torch.cuda.is_available=lambda: False\n"
                f"sys.path.insert(0, {str(_DJ_ROOT)!r})\n"
                "from stations import focus_face_hook as ffh\n"
                "from stations.blur_width import compute_blur_width\n"
                "from stations.focus_edge_switches import run_edge_blur_order_multipiece\n"
                "z=np.load(sys.argv[1]); y10,lbl,gv,vel,needed=z['y10'],z['lbl'],z['gv'],z['vel'],z['needed']\n"
                "bw=compute_blur_width(y10, grain_var_N=gv, motion_xy=vel, bits=10, active_mask=needed)\n"
                "sg=ffh._grain_var_to_sigma_tensor(gv, y10.shape[0], y10.shape[1], bw.block_px, torch.device('cpu'))\n"
                "mp=run_edge_blur_order_multipiece(torch.from_numpy(y10), torch.from_numpy(lbl), focus_map=bw, sigma_grain=sg, num_pieces=10, v_a=torch.from_numpy(vel), v_b=torch.from_numpy(vel), motion_unit='full_px')\n"
                f"fields={compare_fields!r}\n"
                "torch.save({k: getattr(mp, k).detach().cpu().clone() for k in fields}, sys.argv[2])\n"
            )
            sub_outs = []
            for hseed in ("1", "42"):
                out_pt = os.path.join(tdir, f"rep_out_{hseed}.pt")
                env = dict(os.environ)
                env["CUDA_VISIBLE_DEVICES"] = "-1"
                env["PYTHONHASHSEED"] = hseed
                proc = subprocess.run(
                    [sys.executable, "-B", "-c", sub_code, inp_npz, out_pt],
                    env=env, capture_output=True, text=True, check=True,
                )
                _ = proc
                sub_outs.append(torch.load(out_pt, map_location="cpu", weights_only=False))
            _assert_bit_equal(r_same_1, sub_outs[0], "fresh_proc_seed1")
            _assert_bit_equal(r_same_1, sub_outs[1], "fresh_proc_seed42")
        print(f"  0 '.index_add_(' calls | 4/4 runs (2 same-proc + 2 fresh-proc seeds 1,42) BIT-EXACT on {len(compare_fields)} fields!")


if __name__ == "__main__":
    unittest.main()
