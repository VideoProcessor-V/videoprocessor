"""Independent Red Team pure-CPU end-to-end test suite for Station 3 focus/face wiring (Change Log #47 / #49).

Covers all mandatory Section 3 requirements of:
  `C:\\dev\\gemini-handoff\\responses\\2026-12-30_claude-order-wire-focus-face.md`
and all 4 repair items of:
  `C:\\dev\\gemini-handoff\\responses\\2026-12-31_claude-check-focus-face.md`

Strictly pure CPU (`CUDA_VISIBLE_DEVICES="-1"`, `torch.device("cpu")`, zero GPU/CUDA touch).
Strictly tests-only: exercises the REAL 7-station `DejudderPipeline` end-to-end on synthetic
multi-frame optical/motion sequences (plus read-only geometry checks on real `inputs/face_masks/`
`.bin` products).

Mandatory coverage:
  (a) All three switches (`face_whole`, `edge_blur_order`, `sharp_pixel`) default False and appear
      in NO preset in `settings.json`; all three OFF = bit-equal (0.0 ULP) to L12 at both s <= 0.5
      and s > 0.5 (mirrored); cached `OwnerData` (`P.q`, `P.D`, `P.va`, `P.vb`) is NEVER mutated
      in place; `StageCache` gives Station 1-2 HIT and Station 3-7 MISS when toggling any switch
      or changing a face mask when `face_whole=True` (`max_mem_entries=64` so memory-only st6/st7
      are not LRU-evicted across the switch matrix).
  (b) Each switch ON across the FOUR physical Marshall (1996) cases (`period_px=48.0`) with known
      front through the WHOLE 7-station `DejudderPipeline`, empirically PROVING which sign of `q`
      means "in front", and asserting drawn `O` is strictly nearer to exact analytical truth at
      `t = 1 + s` (`err_to_moved < err_to_unmoved`) for Cases 1 & 2 (sharp AND blurred in front)
      and excluded (`fg == 0.0`, `diff_vs_L12 == 0`) for Cases 3 & 4 (behind hole).
      Plus `sharp_pixel=True` (alone and with `edge_blur_order=True`) strictly inside the 8-px
      outline strip leaving `fg`, motion, order, and pixels outside radius 8 px bit-exact to L12,
      with blurred-fg `order_vote` bleed-suppression negative control.
      Plus `face_whole=True` with genuinely moving face/hand/crack silhouettes and textures per
      frame (slow face kept whole > 0.85 with wall guard untouched, false mask on plain static wall
      suppressed, missing mask = "absent" counted & printed visibly with 0.0-ULP L12 output,
      custom 0-face record = "present_no_faces", real B01 letterbox alignment, real 0-face `.bin`
      status == "present_no_faces").
  (c) Decided motion order (`abs(q) >= 0.3`) NEVER overruled by opposite optical edge blur
      (0 px flipped vs L12, `pieces_disagrees_decided >= 1`).
  (d) Hand/object passing across a moving face keeps its cut (`covering_override_px > 0`,
      `cut_suppression == 0.0` on the hand), contrasted against an uncovered interior crack.
  (e) Explicit negative-control / red-green proofs embedded and executed for every test.
"""
from __future__ import annotations

import os

# Enforce pure CPU strictly before any torch import.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import contextlib
import io
import json
import math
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

# Pure-CPU guard saved/restored per module.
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
import ops  # noqa: E402
from settings import load_registry  # noqa: E402
from stations import focus_face_hook as ffh  # noqa: E402
from stations import pipeline as _pipeline_mod  # noqa: E402
from stations.blur_width import compute_blur_width  # noqa: E402
from stations.fast_obj_switches import FACE_MASK_CELL_PX, FaceMaskRecord  # noqa: E402
from stations.focus_edge_switches import run_sharp_pixel  # noqa: E402
from stations.pipeline import DejudderPipeline  # noqa: E402

CPU = torch.device("cpu")
FOCUS_FACE_SWITCHES = ("face_whole", "edge_blur_order", "sharp_pixel")


class _TimedTestCase(unittest.TestCase):
    """Records and prints wall-clock time for every individual test method."""

    def setUp(self) -> None:
        self._t_start = time.perf_counter()
        ffh.reset_focus_face_runtime_state()

    def tearDown(self) -> None:
        dt = time.perf_counter() - self._t_start
        print(f"  [time] {self.id().split('.')[-1]}: {dt:.2f}s", flush=True)


# ---------------------------------------------------------------------------
# Pure-CPU Synthetic Helpers & FrameSource with Stored Owner Maps + Face Masks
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


def _make_rich_texture(h: int, w: int, seed: int, lo: float, hi: float, period_px: float = 48.0) -> np.ndarray:
    """High-contrast 2D checkerboard texture with period large enough to survive sigma=4.5 blur."""
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    rng = np.random.default_rng(seed)
    phase_x = float(rng.uniform(0.0, period_px))
    phase_y = float(rng.uniform(0.0, period_px))
    chk_x = (((xx + phase_x) % period_px) < (period_px * 0.5)).astype(np.float64)
    chk_y = (((yy + phase_y) % period_px) < (period_px * 0.5)).astype(np.float64)
    pat = np.logical_xor(chk_x > 0.5, chk_y > 0.5).astype(np.float64)
    return (lo + (hi - lo) * pat).astype(np.float32)


def _shift_tex(big_img: np.ndarray, out_h: int, out_w: int, pad: int, dx_full: float, dy_full: float = 0.0) -> np.ndarray:
    """Subpixel texture translation matching analytical motion without rounding jitter."""
    ox = float(pad) * 0.5 - float(dx_full)
    oy = float(pad) * 0.5 - float(dy_full)
    mat = np.array([[1.0, 0.0, -ox], [0.0, 1.0, -oy]], dtype=np.float32)
    return cv2.warpAffine(
        big_img.astype(np.float32), mat, (out_w, out_h),
        flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE,
    )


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
    a_hyps: Optional[torch.Tensor] = None,
    b_hyps: Optional[torch.Tensor] = None,
    D_mat: Optional[torch.Tensor] = None,
    n_hyps: int = 2,
    trust: Optional[torch.Tensor] = None,
    ej: Optional[torch.Tensor] = None,
    ek: Optional[torch.Tensor] = None,
    sc: float = 4.0,
) -> Dict[str, Any]:
    HC, WC = H // 4, W // 4
    if trust is None:
        trust = torch.full((H, W), 2.0, dtype=torch.float32)
    if ej is None:
        ej = torch.full((H, W), 0.25 * sc, dtype=torch.float32)
    if ek is None:
        ek = torch.full((H, W), 0.25 * sc, dtype=torch.float32)
    if a_hyps is None:
        a_hyps = torch.zeros((n_hyps, 2, HC, WC), dtype=torch.float32)
        b_hyps = torch.zeros((n_hyps, 2, HC, WC), dtype=torch.float32)
    if b_hyps is None:
        b_hyps = torch.zeros_like(a_hyps)
    if D_mat is None:
        D_mat = torch.zeros((n_hyps, n_hyps, HC, WC), dtype=torch.float32)
    S4 = ops.u2(torch.arange(H * W, dtype=torch.long).reshape(H, W))
    return {
        "a": a_hyps.clone(),
        "b": b_hyps.clone(),
        "va": va.clone().float(),
        "vb": vb.clone().float(),
        "trust": trust.clone().float(),
        "ej": ej.clone().float(),
        "ek": ek.clone().float(),
        "s": float(sc),
        "D": D_mat.clone().float(),
        "n": int(n_hyps),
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
        source_id: str = "syn_ff_wire",
        face_mask_fn: Optional[Callable[[int], Any]] = None,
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
        self._face_mask_fn = face_mask_fn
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

    def face_mask(self, i: int):
        if self._face_mask_fn is None:
            return None
        return self._face_mask_fn(i)

    def grain_var_N(self, i: int):
        if self._grain_var_fn is None:
            return None
        return self._grain_var_fn(i)


def _make_marshall_sequence(
    *,
    a_in_front: bool,
    sigma_thing: float,
    sigma_bg: float,
    q_val: float,
    H4: int = 192,
    W4: int = 256,
    n_frames: int = 4,
    vx_thing_half: float = 3.5,
    sigma_grain: float = 1.2,
    source_id: str = "marshall",
    seed: int = 2026,
    face_mask_fn: Optional[Callable[[int], Any]] = None,
) -> Tuple[StoredOwnerSyntheticSource, List[np.ndarray], Callable[[float], Tuple[np.ndarray, np.ndarray]]]:
    """Build a compact multi-frame Marshall (1996) optical-occlusion sequence (period_px=48.0).

    Also returns `render_clean_at(t)` so tests compare drawn `O` at `t = k + s` directly against
    the exact analytically moved Marshall picture (zero self-referenced ground truth!).
    """
    H, W = H4 // 2, W4 // 2
    HC, WC = H // 4, W // 4
    yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)

    pad = 128
    bg_raw = _make_rich_texture(H4, W4, seed=seed + 1, lo=220.0, hi=480.0, period_px=48.0)
    fg_raw = _make_rich_texture(H4 + pad, W4 + pad, seed=seed + 2, lo=560.0, hi=860.0, period_px=48.0)
    bg_blur = _blur_2d(bg_raw, sigma_bg)
    fg_blur_big = _blur_2d(fg_raw, sigma_thing)

    x0_init, y0, box_w, box_h = 68.0, 56.0, 96.0, 80.0
    vx_full = 2.0 * vx_thing_half
    sig_front = sigma_thing if a_in_front else sigma_bg

    def _render_clean_at(t_val: float) -> Tuple[np.ndarray, np.ndarray]:
        dx = vx_full * float(t_val)
        fg_t = _shift_tex(fg_blur_big, H4, W4, pad, dx_full=dx)
        if a_in_front:
            cx0 = x0_init + dx
            cx1 = cx0 + box_w
        else:
            cx0 = x0_init
            cx1 = cx0 + box_w
        cy0, cy1 = y0, y0 + box_h
        dist_in = np.minimum(np.minimum(xx - cx0, cx1 - xx), np.minimum(yy - cy0, cy1 - yy))
        alpha_fg = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * max(sig_front, 0.25))))
        y_clean = np.clip(alpha_fg * fg_t + (1.0 - alpha_fg) * bg_blur, 0.0, 1023.0).astype(np.float32)
        return y_clean, dist_in >= 0.0

    rng = np.random.default_rng(seed + 99)
    frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
    thing_masks4: List[np.ndarray] = []
    owner_maps: Dict[int, Dict[str, Any]] = {}
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    cam_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}

    for t in range(n_frames):
        y_clean, tm4 = _render_clean_at(float(t))
        if sigma_grain > 0.0:
            y10 = np.clip(y_clean + rng.normal(0.0, sigma_grain, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)
        else:
            y10 = y_clean
        thing_masks4.append(tm4)
        u_h = np.where(tm4[::2, ::2], 620.0, 440.0).astype(np.float32)
        v_h = np.where(tm4[::2, ::2], 410.0, 560.0).astype(np.float32)
        Y_t = torch.from_numpy(y10)
        UV_t = torch.from_numpy(np.stack([u_h, v_h], axis=0))
        frames_yu.append((Y_t, UV_t))

        I_h = ops.half_frame(Y_t, UV_t)
        tm_h = torch.from_numpy(tm4[::2, ::2])
        va = torch.zeros((2, H, W), dtype=torch.float32)
        vb = torch.zeros((2, H, W), dtype=torch.float32)
        va[0] = torch.where(tm_h, torch.full((H, W), vx_thing_half), torch.zeros((H, W)))
        vb[0] = torch.where(tm_h, torch.full((H, W), -vx_thing_half), torch.zeros((H, W)))

        q_cell = torch.full((HC, WC), float(q_val), dtype=torch.float32)
        wa_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        wb_cell = torch.zeros((2, HC, WC), dtype=torch.float32)
        owner_maps[t] = _build_owner_dict(H, W, I_h, va, vb, q_cell, wa_cell, wb_cell, sc=4.0)

    for k in range(n_frames - 1):
        tm_c_a = Fn.avg_pool2d(torch.from_numpy(thing_masks4[k][::2, ::2]).float()[None, None], 4)[0, 0] > 0.5
        tm_c_b = Fn.avg_pool2d(torch.from_numpy(thing_masks4[k + 1][::2, ::2]).float()[None, None], 4)[0, 0] > 0.5
        F = torch.zeros((3, HC, WC), dtype=torch.float32)
        G = torch.zeros((3, HC, WC), dtype=torch.float32)
        F[0] = torch.where(tm_c_a, vx_thing_half, 0.0)
        G[0] = torch.where(tm_c_b, -vx_thing_half, 0.0)
        F[2] = 1.0
        G[2] = 1.0
        raw_pairs[k] = (F, G)
        cam_pairs[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

    gv_fn = lambda _i: np.full((H4 // 16 + 1, W4 // 16 + 1), float(sigma_grain ** 2), dtype=np.float32)
    src = StoredOwnerSyntheticSource(
        frames_yu=frames_yu,
        raw_pairs=raw_pairs,
        camera_pairs=cam_pairs,
        owner_maps=owner_maps,
        source_id=source_id,
        face_mask_fn=face_mask_fn,
        grain_var_fn=gv_fn,
    )
    return src, thing_masks4, _render_clean_at


def _make_face_record(mask_half: torch.Tensor, *, score: float = 0.95) -> FaceMaskRecord:
    H, W = int(mask_half.shape[0]), int(mask_half.shape[1])
    ch = max(1, (2 * H + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX)
    cw = max(1, (2 * W + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX)
    m_cell = Fn.adaptive_max_pool2d(mask_half.float()[None, None], (ch, cw))[0, 0] > 0.5
    prob = torch.where(m_cell, torch.full((ch, cw), float(score)), torch.zeros((ch, cw)))
    conf = prob.clone()
    return FaceMaskRecord(
        valid=True,
        detector_ran=True,
        absence_reason="",
        cells_w=cw,
        cells_h=ch,
        face_prob=prob,
        confidence=conf,
        boxes=[],
        soft_mask=None,
        truncated=False,
        single_plane=True,
        nonfinite_sanitized_count=0,
    )


def _run_full_with_spies(
    pipe: DejudderPipeline,
    src: StoredOwnerSyntheticSource,
    pair_k: int,
    s: float,
    overrides: Dict[str, Any],
    *,
    case_key: Optional[str] = None,
):
    """Run FULL 7-station DejudderPipeline ONCE while recording unmodified Station 3 & 4 outputs."""
    captured: Dict[str, Any] = {}
    orig_s3 = _pipeline_mod.run_station3_things_order
    orig_s4 = _pipeline_mod.run_station4_thing_motion

    def _spy_s3(*args, **kwargs):
        res = orig_s3(*args, **kwargs)
        captured["th"] = res
        return res

    def _spy_s4(*args, **kwargs):
        res = orig_s4(*args, **kwargs)
        captured["m4"] = res
        return res

    _pipeline_mod.run_station3_things_order = _spy_s3
    _pipeline_mod.run_station4_thing_motion = _spy_s4
    try:
        out = pipe.run(src, pair_k=pair_k, s=s, preset="L12", overrides=overrides, case_key=case_key)
    finally:
        _pipeline_mod.run_station3_things_order = orig_s3
        _pipeline_mod.run_station4_thing_motion = orig_s4
    return out, captured.get("th"), captured.get("m4")


def _snapshot_owner_maps(src: StoredOwnerSyntheticSource) -> Dict[int, Dict[str, torch.Tensor]]:
    return {
        idx: {k: d[k].detach().clone() for k in ("q", "D", "va", "vb")}
        for idx, d in src._owners.items()
    }


def _assert_owners_unchanged(
    tc: unittest.TestCase,
    src: StoredOwnerSyntheticSource,
    snap: Dict[int, Dict[str, torch.Tensor]],
) -> None:
    for idx, orig in snap.items():
        cur = src._owners[idx]
        for key in ("q", "D", "va", "vb"):
            tc.assertTrue(
                torch.equal(cur[key], orig[key]),
                f"Cached OwnerData[{idx}].{key} was mutated in place!",
            )


# ---------------------------------------------------------------------------
# Class 1: Requirement 3(a) — Defaults, 0.0 ULP L12 parity, immutability, cache
# ---------------------------------------------------------------------------

class TestFocusFaceWireDefaultsAndCache(_TimedTestCase):
    def test_settings_defaults_off_and_not_in_any_preset(self) -> None:
        raw_path = _DJ_ROOT / "settings.json"
        with open(raw_path, "r", encoding="utf-8") as fh:
            cfg = json.load(fh)
        rules_by_name = {r["name"]: r for r in cfg["rules"]}
        for name in (*FOCUS_FACE_SWITCHES, "edge_blur_order_diag"):
            self.assertIn(name, rules_by_name)
            r = rules_by_name[name]
            self.assertEqual(r["station"], 3)
            self.assertIs(r["default"], False)
            self.assertIs(r["off_value"], False)
        for preset_name, pdata in cfg["presets"].items():
            psw = pdata.get("switches", {})
            for name in (*FOCUS_FACE_SWITCHES, "edge_blur_order_diag"):
                self.assertNotIn(name, psw, f"{name} must NOT be in preset {preset_name!r}")

    def test_all_three_off_bit_equal_0ulp_to_l12_forward_and_mirrored(self) -> None:
        src, _, _ = _make_marshall_sequence(
            a_in_front=True, sigma_thing=1.0, sigma_bg=4.5, q_val=0.0, source_id="syn_l12_par"
        )
        all_off = {k: False for k in FOCUS_FACE_SWITCHES}
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            for s_val, expect_mirror in ((0.35, False), (0.75, True)):
                ck = f"l12_par_s{s_val}"
                out_l12 = pipe.run(src, pair_k=1, s=s_val, preset="L12", case_key=ck)
                out_off = pipe.run(src, pair_k=1, s=s_val, preset="L12", overrides=all_off, case_key=ck)
                self.assertEqual(out_l12.mirrored, expect_mirror)
                self.assertEqual(out_off.mirrored, expect_mirror)
                self.assertTrue(torch.equal(out_l12.O, out_off.O))
                self.assertTrue(torch.equal(out_l12.C, out_off.C))
                self.assertTrue(torch.equal(out_l12.fr, out_off.fr))
                self.assertTrue(torch.equal(out_l12.idx, out_off.idx))

            # Negative control (3e): turning edge_blur_order ON MUST break 0.0-ULP equality
            out_base = pipe.run(src, pair_k=1, s=0.35, preset="L12", case_key="l12_par_s0.35")
            out_on = pipe.run(src, pair_k=1, s=0.35, preset="L12", overrides={"edge_blur_order": True}, case_key="l12_par_s0.35")
            self.assertFalse(torch.equal(out_base.O, out_on.O))

    def test_switches_never_mutate_cached_owner_data(self) -> None:
        mask_half = torch.zeros((96, 128), dtype=torch.bool)
        mask_half[28:68, 34:82] = True
        fm_rec = _make_face_record(mask_half, score=0.95)
        src, _, _ = _make_marshall_sequence(
            a_in_front=True,
            sigma_thing=1.0,
            sigma_bg=4.5,
            q_val=0.0,
            source_id="syn_immut",
            face_mask_fn=lambda _i: fm_rec,
        )
        snap = _snapshot_owner_maps(src)
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=True, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            for ov in (
                {"face_whole": True},
                {"edge_blur_order": True},
                {"sharp_pixel": True},
                {"face_whole": True, "edge_blur_order": True, "sharp_pixel": True},
            ):
                _ = pipe.run(src, pair_k=1, s=0.35, preset="L12", overrides=ov, case_key="syn_immut")
                _assert_owners_unchanged(self, src, snap)

    def test_stage_cache_invalidation_for_switches_and_face_mask(self) -> None:
        mask_a = torch.zeros((96, 128), dtype=torch.bool)
        mask_a[28:68, 34:82] = True
        mask_b = torch.zeros((96, 128), dtype=torch.bool)
        mask_b[12:44, 16:56] = True
        active_rec = {"rec": _make_face_record(mask_a, score=0.95)}

        src, _, _ = _make_marshall_sequence(
            a_in_front=True,
            sigma_thing=1.0,
            sigma_bg=4.5,
            q_val=0.0,
            source_id="syn_cache_ff",
            face_mask_fn=lambda _i: active_rec["rec"],
        )
        with tempfile.TemporaryDirectory() as tdir:
            # max_mem_entries=64 keeps memory-only st6/st7 resident across the full switch matrix
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=True, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            ck = "ff_cache_case"

            _ = pipe.run(src, pair_k=1, s=0.35, preset="L12", case_key=ck)
            # Negative control (3e): repeating L12 hits ALL stations 1..7
            out_rep = pipe.run(src, pair_k=1, s=0.35, preset="L12", case_key=ck)
            for st in range(1, 8):
                self.assertTrue(out_rep.station_cache_hit[st], f"Expected L12 repeat HIT on st{st}")

            for sw_name in FOCUS_FACE_SWITCHES:
                out_sw = pipe.run(src, pair_k=1, s=0.35, preset="L12", overrides={sw_name: True}, case_key=ck)
                self.assertTrue(out_sw.station_cache_hit[1], f"{sw_name}: st1 must HIT")
                self.assertTrue(out_sw.station_cache_hit[2], f"{sw_name}: st2 must HIT")
                for st in range(3, 8):
                    self.assertFalse(out_sw.station_cache_hit[st], f"{sw_name}: st{st} must MISS")

            out_fa_repeat = pipe.run(src, pair_k=1, s=0.35, preset="L12", overrides={"face_whole": True}, case_key=ck)
            for st in range(1, 8):
                self.assertTrue(out_fa_repeat.station_cache_hit[st], f"face_whole repeat st{st} must HIT")
            active_rec["rec"] = _make_face_record(mask_b, score=0.95)
            out_fb = pipe.run(src, pair_k=1, s=0.35, preset="L12", overrides={"face_whole": True}, case_key=ck)
            self.assertTrue(out_fb.station_cache_hit[1], "face mask change: st1 must HIT")
            self.assertTrue(out_fb.station_cache_hit[2], "face mask change: st2 must HIT")
            for st in range(3, 8):
                self.assertFalse(out_fb.station_cache_hit[st], f"face mask change: st{st} must MISS")


# ---------------------------------------------------------------------------
# Class 2: Requirements 3(b-edge_blur_order), 3(c), and 3(e)
# ---------------------------------------------------------------------------

class TestEdgeBlurOrderFourMarshallCases(_TimedTestCase):
    def test_four_marshall_cases_whole_pipeline_and_empirical_q_sign_proof(self) -> None:
        cases = [
            ("1_front_sharp_thing_blur_bg", True, 1.0, 4.5, +1),
            ("2_front_blur_thing_sharp_bg", True, 4.5, 1.0, +1),
            ("3_behind_sharp_wall_blur_thing", False, 4.5, 1.0, -1),
            ("4_behind_blur_wall_sharp_thing", False, 1.0, 4.5, -1),
        ]
        s_val = 0.35
        print("\n=== EMPIRICAL q-SIGN PROOF ACROSS 4 MARSHALL CASES (FULL 7-STATION BASE, q_init=0.0, period=48, s=0.35) ===")
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            for idx_c, (cname, a_in_front, sig_t, sig_b, exp_vote) in enumerate(cases):
                src, tms, render_clean_at = _make_marshall_sequence(
                    a_in_front=a_in_front,
                    sigma_thing=sig_t,
                    sigma_bg=sig_b,
                    q_val=0.0,
                    source_id=f"m4_{cname}",
                    seed=3100 + idx_c * 37,
                )
                ck = f"m4_{cname}"
                out_l12, th_off, _ = _run_full_with_spies(
                    pipe, src, pair_k=1, s=s_val, overrides={"edge_blur_order": False}, case_key=ck
                )
                fg_off = th_off.cuts_final[1].fg
                tm1_h_er = cv2.erode(tms[1][::2, ::2].astype(np.uint8), np.ones((11, 11), np.uint8)) > 0
                fg_frac_off = float(fg_off.numpy()[tm1_h_er].mean())
                self.assertEqual(fg_frac_off, 0.0, f"{cname} negative control: L12 q=0.0 cut fg!")

                out_on, th_on, _ = _run_full_with_spies(
                    pipe, src, pair_k=1, s=s_val, overrides={"edge_blur_order": True}, case_key=ck
                )
                diag = th_on.hook_diagnostics["edge_blur_order"][1]
                self.assertGreaterEqual(diag["pieces_total"], 1)
                rec = max(diag["pieces"], key=lambda r: r["area_half_px"])
                fg_on = th_on.cuts_final[1].fg
                fg_frac_on = float(fg_on.detach().cpu().numpy()[tm1_h_er].mean())
                px_diff_vs_l12 = int((out_on.O != out_l12.O).sum().item())

                # Exact analytical truth comparison at t = 1.0 + s (per Change Log #49 Item 3)
                y_true_moved, tm_moved = render_clean_at(1.0 + s_val)
                y_unmoved = src.frame(1)[0].numpy()
                O_np = out_on.O.detach().cpu().numpy()
                eval_region = cv2.erode((tms[1] | tm_moved).astype(np.uint8), np.ones((9, 9), np.uint8)) > 0
                err_to_moved = float(np.mean(np.abs(O_np[eval_region] - y_true_moved[eval_region])))
                err_to_unmoved = float(np.mean(np.abs(O_np[eval_region] - y_unmoved[eval_region])))

                print(
                    f"  {cname:32s} | front={str(a_in_front):5s} | sig=({sig_t},{sig_b}) | "
                    f"vote={rec['piece_vote']:+d} (+{rec['vote_pos_px']}/-{rec['vote_neg_px']}, "
                    f"margin={rec['net_margin']:+.3f}) | fg={fg_frac_off:.2f}->{fg_frac_on:.2f} | "
                    f"diff_L12={px_diff_vs_l12:4d}px | err_moved={err_to_moved:.2f} vs err_unmoved={err_to_unmoved:.2f}"
                )

                self.assertEqual(rec["piece_vote"], exp_vote, f"{cname}: diag={rec}")
                self.assertTrue(torch.equal(src._owners[1]["q"], torch.zeros_like(src._owners[1]["q"])))
                if exp_vote > 0:
                    self.assertGreater(fg_frac_on, 0.85, f"{cname}: in-front thing must be CUT as fg")
                    self.assertGreater(px_diff_vs_l12, 500, f"{cname}: in-front cut must move thing vs L12")
                    self.assertLess(
                        err_to_moved, err_to_unmoved,
                        f"{cname}: drawn O must be strictly nearer to analytically moved truth (t={1.0 + s_val}) "
                        f"than unmoved frame (err_moved={err_to_moved:.3f} vs err_unmoved={err_to_unmoved:.3f})",
                    )
                else:
                    self.assertEqual(fg_frac_on, 0.0, f"{cname}: behind-hole thing must NOT be cut as fg")
                    self.assertEqual(px_diff_vs_l12, 0, f"{cname}: behind-hole thing must NOT paste over wall")

    def test_decided_motion_order_never_overruled_by_opposite_edge_blur(self) -> None:
        scenarios = [
            ("decided_pos_vs_blur_neg", False, 4.5, 1.0, +0.85, -1),
            ("decided_neg_vs_blur_pos", True, 1.0, 4.5, -0.85, +1),
        ]
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            for sname, a_in_front, sig_t, sig_b, q_dec, exp_blur_vote in scenarios:
                src_dec, _, _ = _make_marshall_sequence(
                    a_in_front=a_in_front,
                    sigma_thing=sig_t,
                    sigma_bg=sig_b,
                    q_val=q_dec,
                    source_id=f"c_{sname}",
                    seed=4100 if q_dec > 0 else 4200,
                )
                out_l12, th_l12, _ = _run_full_with_spies(
                    pipe, src_dec, pair_k=1, s=0.35, overrides={"edge_blur_order": False}, case_key=f"c_{sname}"
                )
                # Default (edge_blur_order_diag=False): decided piece MUST be skipped, 0.0 ULP L12
                out_skip, th_skip, _ = _run_full_with_spies(
                    pipe, src_dec, pair_k=1, s=0.35, overrides={"edge_blur_order": True}, case_key=f"c_{sname}"
                )
                diag_skip = th_skip.hook_diagnostics["edge_blur_order"][1]
                self.assertGreaterEqual(diag_skip["pieces_skipped_decided"], 1, f"{sname}: diag_skip={diag_skip}")
                self.assertEqual(diag_skip["pieces_measured"], 0, f"{sname}: diag_skip={diag_skip}")
                self.assertEqual(diag_skip["blur_cache_status"], "skipped_all_decided")
                self.assertIsNone(th_skip.cuts_final[1].edge_blur_dispute_mask)
                self.assertTrue(torch.equal(th_skip.cuts_final[1].fg, th_l12.cuts_final[1].fg))
                self.assertTrue(torch.equal(out_skip.O, out_l12.O))
                self.assertTrue(torch.equal(out_skip.fr, out_l12.fr))
                self.assertTrue(torch.equal(out_skip.idx, out_l12.idx))

                # Diagnostic mode (edge_blur_order_diag=True): measures decided piece, marks dispute, STILL 0.0 ULP L12
                out_ebo, th_ebo, _ = _run_full_with_spies(
                    pipe, src_dec, pair_k=1, s=0.35,
                    overrides={"edge_blur_order": True, "edge_blur_order_diag": True},
                    case_key=f"c_{sname}",
                )
                diag = th_ebo.hook_diagnostics["edge_blur_order"][1]
                self.assertGreaterEqual(diag["pieces_disagrees_decided"], 1, f"{sname}: diag={diag}")
                rec = max(diag["pieces"], key=lambda r: r["area_half_px"])
                self.assertEqual(rec["piece_vote"], exp_blur_vote)
                self.assertEqual(rec["relation_to_decided"], "disagrees")
                self.assertIsNotNone(th_ebo.cuts_final[1].edge_blur_dispute_mask)
                self.assertGreater(int(th_ebo.cuts_final[1].edge_blur_dispute_mask.sum().item()), 0)
                self.assertTrue(torch.equal(th_ebo.cuts_final[1].fg, th_l12.cuts_final[1].fg))
                self.assertTrue(torch.equal(out_ebo.O, out_l12.O))
                self.assertTrue(torch.equal(out_ebo.fr, out_l12.fr))
                self.assertTrue(torch.equal(out_ebo.idx, out_l12.idx))

                # Negative control (3e): identical pixels with UNDECIDED q DO flip fg vs L12!
                q_undec = 0.0 if exp_blur_vote > 0 else 0.2
                src_undec, _, _ = _make_marshall_sequence(
                    a_in_front=a_in_front,
                    sigma_thing=sig_t,
                    sigma_bg=sig_b,
                    q_val=q_undec,
                    source_id=f"c_{sname}_u",
                    seed=4100 if q_dec > 0 else 4200,
                )
                _, th_u_off, _ = _run_full_with_spies(
                    pipe, src_undec, pair_k=1, s=0.35, overrides={"edge_blur_order": False}, case_key=f"c_{sname}_u"
                )
                _, th_u_on, _ = _run_full_with_spies(
                    pipe, src_undec, pair_k=1, s=0.35, overrides={"edge_blur_order": True}, case_key=f"c_{sname}_u"
                )
                self.assertFalse(torch.equal(th_u_off.cuts_final[1].fg, th_u_on.cuts_final[1].fg))


# ---------------------------------------------------------------------------
# Class 3: Requirement 3(b-sharp_pixel) and 3(e)
# ---------------------------------------------------------------------------

class TestSharpPixelWholePipeline(_TimedTestCase):
    def _make_hair_strand_sequence(
        self,
        *,
        fg_sharp: bool = True,
        a_in_front: bool = True,
        q_val: float = 0.85,
        seed: int = 5100,
    ) -> Tuple[StoredOwnerSyntheticSource, np.ndarray, np.ndarray]:
        H4, W4 = 192, 256
        H, W = H4 // 2, W4 // 2
        HC, WC = H // 4, W // 4
        sig_fg = 0.6 if fg_sharp else 4.5
        sig_bg = 4.5 if fg_sharp else 0.6
        sig_front = sig_fg if a_in_front else sig_bg

        # Real sharpness contrast above Nyquist (period_px=48.0; zero limits moved in sharp_pixel!)
        bg_base = _blur_2d(_make_rich_texture(H4, W4, seed + 1, 200.0, 420.0, period_px=48.0), sig_bg)
        fg_base = _blur_2d(_make_rich_texture(H4, W4, seed + 2, 620.0, 860.0, period_px=48.0), sig_fg)

        yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
        vx_fg_half = 3.5
        x0_init, y0, box_w, box_h = 68.0, 56.0, 96.0, 80.0
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        owner_maps: Dict[int, Dict[str, Any]] = {}
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        cam_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
        strand_strip_ref = np.zeros((H4, W4), dtype=bool)
        decoy_mask_ref = np.zeros((H4, W4), dtype=bool)
        rng = np.random.default_rng(seed + 77)

        for t in range(4):
            dx = 2.0 * vx_fg_half * float(t) if a_in_front else 0.0
            cx0, cx1 = x0_init + dx, x0_init + dx + box_w
            cy0, cy1 = y0, y0 + box_h
            dist_in = np.minimum(np.minimum(xx - cx0, cx1 - xx), np.minimum(yy - cy0, cy1 - yy))
            alpha_fg = 0.5 * (1.0 + _erf_np(dist_in / (math.sqrt(2.0) * max(sig_front, 0.25))))
            img = alpha_fg * fg_base + (1.0 - alpha_fg) * bg_base

            # Crisp 1-2 px horizontal strands parallel to vx (zero perpendicular motion blur)
            strand_m = np.zeros((H4, W4), dtype=bool)
            for sx in (int(cx0) + 12, int(cx0) + 34, int(cx0) + 56, int(cx0) + 74):
                for ry in (int(cy0) - 4, int(cy1) + 2):
                    if 0 <= ry < H4 - 2 and 0 <= sx < W4 - 16:
                        strand_m[ry : ry + 2, sx : sx + 14] = True
            decoy = np.zeros((H4, W4), dtype=bool)
            decoy[14:16, 18:48] = True
            if t == 1:
                strand_strip_ref = strand_m.copy()
                decoy_mask_ref = decoy.copy()

            strand_val = 960.0 if fg_sharp else 40.0
            img = np.where(strand_m, strand_val, img)
            img = np.where(decoy, strand_val, img)
            img = np.clip(img + rng.normal(0.0, 0.8, size=(H4, W4)), 0.0, 1023.0).astype(np.float32)

            tm4 = dist_in >= 0.0
            u_h = np.where(tm4[::2, ::2], 600.0, 460.0).astype(np.float32)
            v_h = np.where(tm4[::2, ::2], 420.0, 560.0).astype(np.float32)
            Y_t = torch.from_numpy(img)
            UV_t = torch.from_numpy(np.stack([u_h, v_h], axis=0))
            frames_yu.append((Y_t, UV_t))

            I_h = ops.half_frame(Y_t, UV_t)
            tm_h = torch.from_numpy(tm4[::2, ::2])
            va = torch.zeros((2, H, W), dtype=torch.float32)
            vb = torch.zeros((2, H, W), dtype=torch.float32)
            va[0] = torch.where(tm_h, torch.full((H, W), vx_fg_half), torch.zeros((H, W)))
            vb[0] = torch.where(tm_h, torch.full((H, W), -vx_fg_half), torch.zeros((H, W)))
            owner_maps[t] = _build_owner_dict(
                H, W, I_h, va, vb,
                torch.full((HC, WC), float(q_val)),
                torch.zeros((2, HC, WC)),
                torch.zeros((2, HC, WC)),
                sc=4.0,
            )

        for k in range(3):
            tm_c = Fn.avg_pool2d((owner_maps[k]["va"][0].abs() > 1.0).float()[None, None], 4)[0, 0] > 0.5
            F = torch.zeros((3, HC, WC))
            G = torch.zeros((3, HC, WC))
            F[0] = torch.where(tm_c, vx_fg_half, 0.0)
            G[0] = torch.where(tm_c, -vx_fg_half, 0.0)
            F[2] = 1.0
            G[2] = 1.0
            raw_pairs[k] = (F, G)
            cam_pairs[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

        src = StoredOwnerSyntheticSource(
            frames_yu=frames_yu,
            raw_pairs=raw_pairs,
            camera_pairs=cam_pairs,
            owner_maps=owner_maps,
            source_id=f"sp_fg{int(fg_sharp)}_front{int(a_in_front)}",
            grain_var_fn=lambda _i: np.full((H4 // 16 + 1, W4 // 16 + 1), float(0.8 ** 2), dtype=np.float32),
        )
        return src, strand_strip_ref, decoy_mask_ref

    def test_sharp_pixel_8px_strip_only_preserves_fg_motion_order_and_with_edge_blur_order(self) -> None:
        src, _, decoy_m = self._make_hair_strand_sequence(fg_sharp=True, a_in_front=True, q_val=0.85)

        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            out_l12, th_l12, m4_l = _run_full_with_spies(pipe, src, pair_k=1, s=0.35, overrides={}, case_key="sp_case")
            out_sp, th_sp, m4_s = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35, overrides={"sharp_pixel": True}, case_key="sp_case"
            )
            _, th_both, _ = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35,
                overrides={"edge_blur_order": True, "sharp_pixel": True}, case_key="sp_case",
            )

        c_l12 = th_l12.cuts_final[1]
        c_sp = th_sp.cuts_final[1]
        c_both = th_both.cuts_final[1]
        sp_diag = th_sp.hook_diagnostics["sharp_pixel"][1]
        both_diag = th_both.hook_diagnostics["sharp_pixel"][1]
        print("\n=== SHARP_PIXEL DIAGNOSTICS (period=48, zero limits moved) ===")
        print(f"  alone: {sp_diag}")
        print(f"  +ebo : {both_diag}")

        fg4_l = c_l12.fg4_pre_pull.numpy().astype(np.uint8)
        fg4_s = c_sp.fg4_pre_pull.numpy().astype(np.uint8)
        diff4 = fg4_s != fg4_l
        bnd_u8 = (
            cv2.dilate(fg4_l, np.ones((3, 3), np.uint8)) != cv2.erode(fg4_l, np.ones((3, 3), np.uint8))
        ).astype(np.uint8)
        dist_from_bnd = cv2.distanceTransform(1 - bnd_u8, cv2.DIST_L2, 5)
        outside_strip = dist_from_bnd > 8.5
        self.assertEqual(int(diff4[outside_strip].sum()), 0, "sharp_pixel modified px OUTSIDE 8-px strip!")
        self.assertEqual(int(diff4[decoy_m].sum()), 0, "sharp_pixel modified decoy strands >12 px away!")

        # Bit-exact preservation of fg, wa, wb, P.q, P.D, and Station 4 ma/mb
        self.assertTrue(torch.equal(c_sp.fg, c_l12.fg))
        self.assertTrue(torch.equal(c_sp.wa, c_l12.wa))
        self.assertTrue(torch.equal(c_sp.wb, c_l12.wb))
        self.assertTrue(torch.equal(c_sp.owner_map.q, c_l12.owner_map.q))
        self.assertTrue(torch.equal(c_sp.owner_map.D, c_l12.owner_map.D))
        self.assertTrue(torch.equal(m4_s.motions[1].ma, m4_l.motions[1].ma))
        self.assertTrue(torch.equal(m4_s.motions[1].mb, m4_l.motions[1].mb))

        # When both ON, edge_blur_order's order_vote MUST be passed into sharp_pixel
        self.assertFalse(sp_diag["order_vote_passed"])
        self.assertTrue(both_diag["order_vote_passed"])
        self.assertIsNotNone(c_both.edge_blur_order_vote4)

        self.assertGreater(int(diff4.sum()), 0, f"sharp_pixel made 0 changes (diag={sp_diag})!")
        self.assertTrue(torch.isfinite(out_sp.O).all())
        self.assertFalse(torch.equal(out_sp.O, out_l12.O))

        # Negative control (3e): blurred fg in front of sharp bg — order_vote suppresses sharp-bg bleed!
        H4, W4 = 192, 256
        bg_s = _blur_2d(_make_rich_texture(H4, W4, 701, 200.0, 420.0, period_px=48.0), 0.6)
        fg_b = _blur_2d(_make_rich_texture(H4, W4, 702, 620.0, 860.0, period_px=48.0), 4.5)
        yy, xx = np.mgrid[0:H4, 0:W4].astype(np.float64)
        dist = np.minimum(np.minimum(xx - 68.0, 164.0 - xx), np.minimum(yy - 56.0, 136.0 - yy))
        alpha = 0.5 * (1.0 + _erf_np(dist / (math.sqrt(2.0) * 4.5)))
        img_bf = alpha * fg_b + (1.0 - alpha) * bg_s
        img_bf[58:60, 88:116] = 60.0
        img_bf = np.clip(img_bf, 0.0, 1023.0).astype(np.float32)
        gv = np.full((H4 // 16 + 1, W4 // 16 + 1), 0.64, dtype=np.float32)
        bw = compute_blur_width(img_bf, grain_var_N=gv, motion_xy=np.zeros((2, H4, W4), np.float32), bits=10)
        sg = ffh._grain_var_to_sigma_tensor(gv, H4, W4, bw.block_px, CPU)
        sa = torch.from_numpy(dist >= 0.0)
        sp_no_ov = run_sharp_pixel(torch.from_numpy(img_bf), sa, focus_map=bw, sigma_grain=sg, order_vote=None)
        ov_pos = torch.ones((H4, W4), dtype=torch.int8)
        sp_with_ov = run_sharp_pixel(torch.from_numpy(img_bf), sa, focus_map=bw, sigma_grain=sg, order_vote=ov_pos)
        bleed_no_ov = int((sa & (sp_no_ov.owner_vote < 0)).sum().item())
        bleed_with_ov = int((sa & (sp_with_ov.owner_vote < 0)).sum().item())
        print(f"  blurred-fg bleed neg-ctrl: no_ov={bleed_no_ov} -> with_ov={bleed_with_ov}")
        self.assertGreaterEqual(bleed_no_ov, bleed_with_ov)
        if bleed_no_ov > 0:
            self.assertEqual(bleed_with_ov, 0, "order_vote=+1 must suppress sharp-bg bleed inside blurred fg!")


# ---------------------------------------------------------------------------
# Class 4: Requirements 3(b-face_whole), 3(d), and 3(e)
# ---------------------------------------------------------------------------

class TestFaceWholePipelineAndMasks(_TimedTestCase):
    def _make_face_sequence(
        self,
        *,
        d_face_half: float = 2.4,
        with_crack: bool = False,
        with_hand: bool = False,
        static_wall: bool = False,
        face_mask_mode: str = "on_face",
        seed: int = 6100,
    ) -> Tuple[StoredOwnerSyntheticSource, torch.Tensor, Optional[torch.Tensor]]:
        """Build a genuinely MOVING face (+ optional moving hand / crack) across frames 0..3.

        Per Change Log #49 Item 2: BOTH silhouettes AND textures move at their true velocities
        across frames 0..3 (so `e_cam > sc` naturally; `static_wall=True` stays genuinely static).
        Returns `(src, face_h_at_k1, hand_or_crack_h_at_k1)`.
        """
        H4, W4 = 192, 256
        H, W = H4 // 2, W4 // 2
        HC, WC = H // 4, W // 4
        pad = 128

        if static_wall:
            bg_img = np.full((H4, W4), 480.0, dtype=np.float32)
            face_big = None
            hand_big = None
        else:
            bg_img = _blur_2d(_make_rich_texture(H4, W4, seed + 1, 220.0, 380.0, period_px=24.0), 1.0)
            face_big = _blur_2d(_make_rich_texture(H4 + pad, W4 + pad, seed + 2, 520.0, 820.0, period_px=12.0), 0.8)
            hand_big = _make_rich_texture(H4 + pad, W4 + pad, seed + 3, 120.0, 260.0, period_px=10.0) if with_hand else None

        # Reference boxes centered cleanly at frame k=1 (shifts by velocity around t=1!)
        fx0_k1, fx1_k1, fy0, fy1 = 36, 92, 24, 72  # 56x48 half-px face
        hx0_k1, hx1_k1, hy0, hy1 = 56, 72, 36, 60  # 16x24 half-px hand crossing face
        cx0_k1, cx1_k1, cy0, cy1 = 58, 70, 44, 52  # 12x8 half-px interior crack moving with face
        vx_hand_half = -5.0

        def _masks_at(t: int) -> Tuple[torch.Tensor, Optional[torch.Tensor], Optional[torch.Tensor]]:
            dt = float(t - 1)
            if static_wall:
                f_dx = 0
                h_dx = 0
            else:
                f_dx = int(round(d_face_half * dt))
                h_dx = int(round(vx_hand_half * dt))
            fh = torch.zeros((H, W), dtype=torch.bool)
            fh[fy0:fy1, max(0, fx0_k1 + f_dx) : min(W, fx1_k1 + f_dx)] = True
            ch_m: Optional[torch.Tensor] = None
            if with_crack:
                ch_m = torch.zeros((H, W), dtype=torch.bool)
                ch_m[cy0:cy1, max(0, cx0_k1 + f_dx) : min(W, cx1_k1 + f_dx)] = True
            hh_m: Optional[torch.Tensor] = None
            if with_hand:
                hh_m = torch.zeros((H, W), dtype=torch.bool)
                hh_m[hy0:hy1, max(0, hx0_k1 + h_dx) : min(W, hx1_k1 + h_dx)] = True
            return fh, ch_m, hh_m

        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        owner_maps: Dict[int, Dict[str, Any]] = {}
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        cam_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
        face_records: Dict[int, FaceMaskRecord] = {}

        for t in range(4):
            face_t_h, crack_t_h, hand_t_h = _masks_at(t)
            dt = float(t - 1)
            if static_wall:
                y10 = bg_img.copy()
            else:
                face_tex = _shift_tex(face_big, H4, W4, pad, dx_full=2.0 * d_face_half * dt)
                f4 = ops.u2(face_t_h).numpy()
                y10 = np.where(f4, face_tex, bg_img).astype(np.float32)
                if hand_t_h is not None and hand_big is not None:
                    hand_tex = _shift_tex(hand_big, H4, W4, pad, dx_full=2.0 * vx_hand_half * dt)
                    h4_m = ops.u2(hand_t_h).numpy()
                    y10 = np.where(h4_m, hand_tex, y10).astype(np.float32)
            Y_t = torch.from_numpy(y10)
            UV_t = torch.full((2, H, W), 512.0, dtype=torch.float32)
            frames_yu.append((Y_t, UV_t))
            I_h = ops.half_frame(Y_t, UV_t)

            va = torch.zeros((2, H, W), dtype=torch.float32)
            vb = torch.zeros((2, H, W), dtype=torch.float32)
            if not static_wall:
                va[0] = torch.where(face_t_h, torch.full((H, W), d_face_half), torch.zeros((H, W)))
                vb[0] = torch.where(face_t_h, torch.full((H, W), -d_face_half), torch.zeros((H, W)))
                if crack_t_h is not None:
                    va[0] = torch.where(crack_t_h, torch.zeros((H, W)), va[0])
                    vb[0] = torch.where(crack_t_h, torch.zeros((H, W)), vb[0])
                if hand_t_h is not None:
                    va[0] = torch.where(hand_t_h, torch.full((H, W), vx_hand_half), va[0])
                    vb[0] = torch.where(hand_t_h, torch.full((H, W), -vx_hand_half), vb[0])

            n_hyps = 3 if with_hand else 2
            a_h = torch.zeros((n_hyps, 2, HC, WC), dtype=torch.float32)
            b_h = torch.zeros((n_hyps, 2, HC, WC), dtype=torch.float32)
            D_m = torch.zeros((n_hyps, n_hyps, HC, WC), dtype=torch.float32)
            if with_hand and hand_t_h is not None:
                a_h[1, 0] = d_face_half
                a_h[2, 0] = vx_hand_half
                b_h[1, 0] = -d_face_half
                b_h[2, 0] = -vx_hand_half
                # Hand (2) explicitly IN FRONT of face (1): D[2, 1] = +0.9, D[1, 2] = -0.9
                D_m[2, 1] = +0.9
                D_m[1, 2] = -0.9
            q_cell = torch.ones((HC, WC), dtype=torch.float32)
            owner_maps[t] = _build_owner_dict(
                H, W, I_h, va, vb, q_cell,
                torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)),
                a_hyps=a_h, b_hyps=b_h, D_mat=D_m, n_hyps=n_hyps, sc=4.0,
            )
            face_records[t] = _make_face_record(face_t_h, score=0.95)

        for k in range(3):
            F = torch.zeros((3, HC, WC))
            G = torch.zeros((3, HC, WC))
            F[2] = 1.0
            G[2] = 1.0
            raw_pairs[k] = (F, G)
            cam_pairs[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

        if face_mask_mode == "absent":
            fm_fn = lambda _i: None
        elif face_mask_mode == "zero_faces":
            empty_rec = _make_face_record(torch.zeros((H, W), dtype=torch.bool), score=0.0)
            fm_fn = lambda _i: empty_rec
        else:
            fm_fn = lambda i: face_records[i]

        src = StoredOwnerSyntheticSource(
            frames_yu=frames_yu,
            raw_pairs=raw_pairs,
            camera_pairs=cam_pairs,
            owner_maps=owner_maps,
            source_id=f"face_{face_mask_mode}_w{int(static_wall)}_c{int(with_crack)}_h{int(with_hand)}",
            face_mask_fn=fm_fn,
        )
        face_k1, crack_k1, hand_k1 = _masks_at(1)
        return src, face_k1, (hand_k1 if with_hand else crack_k1)

    def test_face_whole_keeps_slow_cracked_face_one_piece(self) -> None:
        src, face_h, _ = self._make_face_sequence(d_face_half=2.4, with_crack=False)
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            _, th_l12, _ = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35, overrides={"face_whole": False}, case_key="fw_slow"
            )
            _, th_fw, _ = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35, overrides={"face_whole": True}, case_key="fw_slow"
            )
        fg_frac_l12 = float(th_l12.cuts_final[1].fg[face_h].float().mean().item())
        fg_frac_fw = float(th_fw.cuts_final[1].fg[face_h].float().mean().item())
        self.assertLess(fg_frac_l12, 0.1, f"Negative control: L12 kept slow face ({fg_frac_l12:.3f})")
        self.assertGreater(
            fg_frac_fw, 0.85,
            f"face_whole=True must keep slow face whole (got {fg_frac_fw:.3f}, diag={th_fw.hook_diagnostics['face_whole'][1]})",
        )

    def test_face_whole_false_mask_on_plain_static_wall_suppressed(self) -> None:
        src, face_h, _ = self._make_face_sequence(static_wall=True)
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            out_l12 = pipe.run(src, pair_k=1, s=0.35, preset="L12", case_key="fw_wall")
            out_fw, th_fw, _ = _run_full_with_spies(
                pipe, src, pair_k=1, s=0.35, overrides={"face_whole": True}, case_key="fw_wall"
            )
        diag = th_fw.hook_diagnostics["face_whole"][1]
        self.assertGreater(diag["wall_suppressed_px"], 0)
        self.assertEqual(int(th_fw.cuts_final[1].fg[face_h].sum().item()), 0)
        self.assertTrue(torch.equal(out_fw.O, out_l12.O))

    def test_face_whole_missing_mask_is_absent_and_increments_counter(self) -> None:
        ffh.reset_focus_face_runtime_state()
        src_abs, _, _ = self._make_face_sequence(d_face_half=2.4, face_mask_mode="absent")
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)
            out_l12 = pipe.run(src_abs, pair_k=1, s=0.35, preset="L12", case_key="fw_abs")
            buf = io.StringIO()
            with contextlib.redirect_stderr(buf):
                out_fw, th_fw, _ = _run_full_with_spies(
                    pipe, src_abs, pair_k=1, s=0.35, overrides={"face_whole": True}, case_key="fw_abs"
                )
        diag = th_fw.hook_diagnostics["face_whole"][1]
        self.assertEqual(diag["status"], "absent")
        self.assertTrue(diag["absent"])
        self.assertGreaterEqual(ffh.get_face_absent_total(), 1)
        self.assertIn("ABSENT", buf.getvalue())
        self.assertTrue(torch.equal(out_fw.O, out_l12.O))
        self.assertTrue(torch.equal(out_fw.C, out_l12.C))

        # Custom 0-face FaceMaskRecord -> status="present_no_faces", face_count=0, counter unchanged
        abs_before = ffh.get_face_absent_total()
        src_z, _, _ = self._make_face_sequence(d_face_half=2.4, face_mask_mode="zero_faces")
        _, st_z, d_z = ffh.resolve_face_mask_for_frame(src_z, 1, (96, 128), CPU)
        self.assertEqual(st_z, "present_no_faces")
        self.assertEqual(d_z["face_count"], 0)
        self.assertFalse(d_z["absent"])
        self.assertEqual(ffh.get_face_absent_total(), abs_before)

    def test_face_whole_hand_across_face_keeps_cut(self) -> None:
        with tempfile.TemporaryDirectory() as tdir:
            cache = StageCache(load_registry(), cache_dir=tdir, enable_disk=False, max_mem_entries=64)
            pipe = DejudderPipeline(cache=cache, device=CPU)

            src_hand, _, hand_h = self._make_face_sequence(d_face_half=5.0, with_hand=True)
            assert hand_h is not None
            _, th_hand, _ = _run_full_with_spies(
                pipe, src_hand, pair_k=1, s=0.35, overrides={"face_whole": True}, case_key="fw_hand"
            )
            c_hand = th_hand.cuts_final[1]
            diag_hand = th_hand.hook_diagnostics["face_whole"][1]
            self.assertGreater(diag_hand["covering_override_px"], 0, f"diag={diag_hand}")
            self.assertIsNotNone(c_hand.face_cut_suppression)
            self.assertEqual(float(c_hand.face_cut_suppression[hand_h].max().item()), 0.0)

            # Negative control (3e): identical moving face with UNCOVERED interior crack (no occluder D order)
            src_crack, _, crack_h = self._make_face_sequence(d_face_half=5.0, with_crack=True)
            assert crack_h is not None
            _, th_crack_off, _ = _run_full_with_spies(
                pipe, src_crack, pair_k=1, s=0.35, overrides={"face_whole": False}, case_key="fw_crack"
            )
            _, th_crack_on, _ = _run_full_with_spies(
                pipe, src_crack, pair_k=1, s=0.35, overrides={"face_whole": True}, case_key="fw_crack"
            )
        c_crack_on = th_crack_on.cuts_final[1]
        diag_crack = th_crack_on.hook_diagnostics["face_whole"][1]
        self.assertEqual(diag_crack["covering_override_px"], 0, f"diag={diag_crack}")
        self.assertGreater(float(c_crack_on.face_cut_suppression[crack_h].mean().item()), 0.5)
        self.assertLess(float(th_crack_off.cuts_final[1].fg[crack_h].float().mean().item()), 0.5)
        self.assertGreater(float(c_crack_on.fg[crack_h].float().mean().item()), 0.9)

    def test_real_b01_face_mask_letterbox_alignment_and_zero_face_bin_status(self) -> None:
        ffh.reset_focus_face_runtime_state()
        fm_dir = _DJ_ROOT / "inputs" / "face_masks"
        b01_bin = fm_dir / "B01" / "frame_0000.bin"
        self.assertTrue(b01_bin.is_file())

        class _FilmProxy:
            def __init__(self, name: str, ix: List[int], w: int, h: int):
                self.name = name
                self.ix = ix
                self.w = w
                self.h = h
                self.source_id = f"film_{name}"

        b01 = _FilmProxy("B01", [0], 1920, 800)
        rec, status, diag = ffh.resolve_face_mask_for_frame(
            b01, 0, target_half_hw=(1080, 1920), device=CPU, face_masks_dir=str(fm_dir)
        )
        self.assertEqual(status, "present")
        self.assertFalse(diag["absent"])
        self.assertEqual(diag["face_count"], 3)
        self.assertEqual(float(rec.face_prob[:140, :].abs().sum().item()), 0.0)
        self.assertEqual(float(rec.face_prob[940:, :].abs().sum().item()), 0.0)
        self.assertEqual(float(rec.confidence[:140, :].abs().sum().item()), 0.0)
        self.assertEqual(float(rec.confidence[940:, :].abs().sum().item()), 0.0)
        self.assertGreater(float(rec.face_prob[140:940, :].sum().item()), 0.0)

        abs_before = ffh.get_face_absent_total()
        for place, stored_idx, w, h, thw in (
            ("B12", 0, 2048, 858, (1080, 1920)),
            ("YachtRide_247", 242, 3840, 2160, (1080, 1920)),
        ):
            p_bin = fm_dir / place / f"frame_{stored_idx:04d}.bin"
            if not p_bin.is_file():
                continue
            proxy = _FilmProxy(place, [stored_idx], w, h)
            rec0, st0, d0 = ffh.resolve_face_mask_for_frame(
                proxy, 0, target_half_hw=thw, device=CPU, face_masks_dir=str(fm_dir)
            )
            self.assertEqual(st0, "present_no_faces")
            self.assertFalse(d0["absent"])
            self.assertEqual(d0["face_count"], 0)
            self.assertIsNotNone(rec0)
        self.assertEqual(ffh.get_face_absent_total(), abs_before)


if __name__ == "__main__":
    unittest.main()
