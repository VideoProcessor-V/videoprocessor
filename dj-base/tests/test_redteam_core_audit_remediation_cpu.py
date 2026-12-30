r"""Cross-Model Independent Adversarial Red-Team CPU Suite for Core `dj-base` Audit Remediation + `M7`.

Strictly PURE CPU ONLY (ZERO GPU / CUDA, ZERO bytecode files, ZERO edits to production/existing tests).
Covers all 16 items against real production functions/classes in `D:\codex\reviews-scratch\dj-base\`,
with genuine same-input negative controls and zero skips:

  1.  M7       : `stations/frame_fetch.py` — thing + `unk=True` -> UNKNOWN (3), trust 0.0; `unconfirmed_fg=True` only -> VISIBLE (0), trust 0.5
  2.  BH5 #6   : `stations/frame_fetch.py` — missing frame key in `thing_labels` -> ALL UNKNOWN (3), trust/luma/chroma 0.0
  3.  BH5 #7   : `ext_modules.py` & `run.py` — non-16:9 `cam.plane`/`cam.local` cell stride uses `n_cols`, no `*16` wrap/overflow
  4.  BH5 #4   : `stations/opt5_rim.py` — `opt2=1` loads `opt2_bar` via `ext_modules.load_opt2()` without `setL_v5c` on `sys.path`
  5.  H-02     : `stations/station7_limits_checks.py` — `motion_a_half` / `motion_b_half` aligned to `P_cut.fg` / `Q_cut.fg`, not `pasted_h`
  6.  H-11     : `stations/station7_limits_checks.py` — `repaired_status` & `camera_status` surfaced in `FinalOutput.diagnostics`
  7.  H-12     : AST lint regex catches underscore-adjacent clips/places across `test_dj_base_cpu.py` + 5 sibling test files; prod clean
  8.  M-04     : `ops.py:owner_rel` — clamps non-multiple-of-4 and OOB `q` without `IndexError` or row-wrap; 0.0 ULP mult-4 parity
  9.  M-05     : `ops.py:fill` — empty mask, `least=0.0`, and `NaN`/`Inf` where `w==0` return finite clean results; 0.0 ULP finite parity
  10. M-06     : `cache.py:fingerprint_source_inputs` — `opt2_black_bar=True` hashes scene frames into Stage 7 only (preserving Stages 1..6)
  11. M-07/M-08: `ext_modules.py` — `_load_file_module` & `_load_frozen_plain_bundle` clean `sys.modules` on exec failure
  12. M-11     : `ext_modules.py` & `cache.py` — canonical `opt6b_module_path()` / `load_opt6b()` / `StageCache` point to `stations/opt6b_referee.py`
  13. M-17     : `stations/station3_things_order.py` — empty `bb` in `_round0_cut` `len(L_m)==2` avoids `LinAlgError`, sets `wb=-wa`, logs fallback
  14. M-21     : `stations/station2_motion_in.py` & pipeline — `fg_id_mismatch_a=0.000` loud in `motion_in` & `FinalOutput.diagnostics`
  15. M-22     : `stations/opt5_rim.py` — `share=1, grow=0` dark-body bright-skirt, thin-strand retention, `kn=False` + pre-fix `setL_v5c` neg control
  16. L-04/06/07/15/19: `opt6b_referee.py` NaN isolation, isolated `opt1_checks.tol_bt` contract, `datasets.py` `with open` AST & short-read `EOFError`
"""
from __future__ import annotations

import os

# Hard pure-CPU + zero-bytecode guards BEFORE importing torch or dj-base modules.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["OMP_NUM_THREADS"] = "1"
os.environ["MKL_NUM_THREADS"] = "1"
os.environ["ME_DEV"] = "cpu"
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

import ast
import importlib
import importlib.util
import math
import re
import shutil
import sys
import tempfile
import types
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

sys.dont_write_bytecode = True

DJ_BASE_ROOT = str(Path(__file__).resolve().parent.parent)
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import numpy as np
import torch
import torch.nn.functional as Fn

# Hard CPU-only runtime lock (ZERO GPU usage)
torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)
torch.set_num_threads(1)

import cache as dj_cache
import contracts
import datasets
import ext_modules
import metrics
import ops
from settings import load_registry
from stations.frame_fetch import fetch_frame_place
from stations.pipeline import DejudderPipeline
from stations.station1_time import build_effective_source, run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import run_station3_things_order
from stations.station7_limits_checks import run_station7_limits_checks

CPU = torch.device("cpu")
_EXT_FIXTURES_ROOT = os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", "").strip()
PREFIX_OPT5_PATH = (
    os.path.join(_EXT_FIXTURES_ROOT, "layers-options", "setL_v5c", "opt5_rim.py")
    if _EXT_FIXTURES_ROOT
    else os.path.join("layers-options", "setL_v5c", "opt5_rim.py")
)
OPT6B_REFEREE_PATH = os.path.join(DJ_BASE_ROOT, "stations", "opt6b_referee.py")


# ==============================================================================
# Shared Synthetic Helpers (Pure CPU, Small Tensors, Zero Clip Data)
# ==============================================================================
def _load_module_readonly(mod_name: str, file_path: str) -> Any:
    """Load a Python file by path into an isolated module key without touching sys.path."""
    if mod_name in sys.modules:
        return sys.modules[mod_name]
    spec = importlib.util.spec_from_file_location(mod_name, file_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Unable to build module spec for {file_path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    try:
        spec.loader.exec_module(mod)
    except Exception:
        sys.modules.pop(mod_name, None)
        raise
    return mod


def _make_textured_yu(
    H: int,
    W: int,
    *,
    base_y: float = 280.0,
    amp_y: float = 65.0,
    base_u: float = 490.0,
    base_v: float = 530.0,
    shift_x4: float = 0.0,
    shift_y4: float = 0.0,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Deterministic smooth textured (Y4, UV_h) pair on CPU."""
    H4, W4 = 2 * H, 2 * W
    y4, x4 = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )
    xs = x4 - float(shift_x4)
    ys = y4 - float(shift_y4)
    Y = (
        base_y
        + amp_y * 0.6 * torch.sin(xs * 0.27 + 0.3)
        + amp_y * 0.4 * torch.cos(ys * 0.23 - 0.2)
    ).clamp(80.0, 920.0)
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    xhs = xh - 0.5 * float(shift_x4)
    yhs = yh - 0.5 * float(shift_y4)
    U = (base_u + 24.0 * torch.cos(xhs * 0.25)).clamp(128.0, 896.0)
    V = (base_v + 24.0 * torch.sin(yhs * 0.21)).clamp(128.0, 896.0)
    return Y, torch.stack([U, V], dim=0)


def _make_minimal_frame_cut(
    frame_idx: int,
    H: int,
    W: int,
    *,
    fg: Optional[torch.Tensor] = None,
    zone: Optional[torch.Tensor] = None,
    un: Optional[torch.Tensor] = None,
    unk: Optional[torch.Tensor] = None,
    unconfirmed_fg: Optional[torch.Tensor] = None,
    bar: Optional[torch.Tensor] = None,
    wa: Optional[torch.Tensor] = None,
    wb: Optional[torch.Tensor] = None,
    sc: float = 8.0,
) -> contracts.FrameCutState:
    """Build a valid minimal `FrameCutState` on CPU for Station 5/7 & `frame_fetch` tests."""
    fg_t = fg.clone().bool() if fg is not None else torch.zeros((H, W), dtype=torch.bool)
    zone_t = zone.clone().bool() if zone is not None else fg_t.clone()
    un_t = un.clone().bool() if un is not None else torch.zeros((H, W), dtype=torch.bool)
    unk_t = unk.clone().bool() if unk is not None else torch.zeros((H, W), dtype=torch.bool)
    bar_t = bar.clone().bool() if bar is not None else torch.zeros((H, W), dtype=torch.bool)
    wa_t = wa.clone().float() if wa is not None else torch.zeros((2, H, W), dtype=torch.float32)
    wb_t = wb.clone().float() if wb is not None else -wa_t.clone()
    z_h = torch.zeros((H, W), dtype=torch.float16)
    mats = (z_h, z_h, z_h, z_h, wa_t.clone(), wb_t.clone())
    return contracts.FrameCutState(
        frame_idx=int(frame_idx),
        owner_map=None,
        fg=fg_t,
        fg4_pre_pull=ops.u2(fg_t),
        zone=zone_t,
        un=un_t,
        bar=bar_t,
        barp=100.0 * float(bar_t.float().mean()),
        wa=wa_t,
        wb=wb_t,
        sc=float(sc),
        unk=unk_t,
        mats=mats,
        low="",
        unconfirmed_fg=None if unconfirmed_fg is None else unconfirmed_fg.clone().bool(),
    )


def _make_station7_bundle(
    H: int = 24,
    W: int = 36,
    *,
    vx_fg: float = 8.0,
    s_eff: float = 0.5,
) -> Dict[str, Any]:
    """Construct complete synthetic inputs for `run_station7_limits_checks` with distinct A/shown/B fg positions."""
    H4, W4 = 2 * H, 2 * W
    grid = ops.get_grid(H, W, CPU)

    # Distinct background (dark) vs bright moving foreground rectangle:
    #   Frame 0 (k):   x_h in [8, 18)  -> x4 in [16, 36)
    #   Shown (s=0.5): x_h in [12, 22) -> x4 in [24, 44)
    #   Frame 1 (k+1): x_h in [16, 26) -> x4 in [32, 52)
    y0_h, y1_h = 6, 18
    x0_a, x1_a = 8, 18
    x0_s, x1_s = 12, 22
    x0_b, x1_b = 16, 26

    fg_a = torch.zeros((H, W), dtype=torch.bool)
    fg_a[y0_h:y1_h, x0_a:x1_a] = True
    fg_s = torch.zeros((H, W), dtype=torch.bool)
    fg_s[y0_h:y1_h, x0_s:x1_s] = True
    fg_b = torch.zeros((H, W), dtype=torch.bool)
    fg_b[y0_h:y1_h, x0_b:x1_b] = True

    bg_Y, bg_UV = _make_textured_yu(H, W, base_y=170.0, amp_y=30.0, base_u=512.0, base_v=512.0)

    def _render_rect(x0: int, x1: int, shift_x4: float) -> Tuple[torch.Tensor, torch.Tensor]:
        # High-contrast left-vs-middle-vs-right color stripes inside the foreground object so landing
        # at the wrong x coordinate during warp_pair_bgr_for_worst_check produces a huge BGR error!
        y4, x4 = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        yh, xh = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        lx4 = x4 - 2.0 * float(x0)
        lxh = xh - float(x0)
        # Left 4 half-px: bright red-yellow (Y=880, U=260, V=780); middle: dark green (Y=360, U=380, V=360);
        # right 4 half-px: bright cyan (Y=860, U=780, V=260).
        fg_Y = torch.where(lx4 < 8.0, 880.0, torch.where(lx4 >= 12.0, 860.0, 360.0))
        fg_U = torch.where(lxh < 4.0, 260.0, torch.where(lxh >= 6.0, 780.0, 380.0))
        fg_V = torch.where(lxh < 4.0, 780.0, torch.where(lxh >= 6.0, 260.0, 360.0))
        fg_UV = torch.stack([fg_U, fg_V], dim=0)
        m_h = torch.zeros((H, W), dtype=torch.bool)
        m_h[y0_h:y1_h, x0:x1] = True
        m4 = ops.u2(m_h)
        return torch.where(m4, fg_Y, bg_Y), torch.where(m_h[None], fg_UV, bg_UV)

    A_yu = _render_rect(x0_a, x1_a, 0.0)
    B_yu = _render_rect(x0_b, x1_b, 2.0 * vx_fg)
    S_true_yu = _render_rect(x0_s, x1_s, 2.0 * vx_fg * s_eff)

    src = datasets.SyntheticSource(frames_yu=[A_yu, B_yu], source_id="rt_st7_h02")
    time_out = contracts.TimeOutput(
        pair_k=0,
        s_requested=float(s_eff),
        s_eff=float(s_eff),
        mirrored=False,
        base_frame_idx=0,
        passthrough_frame_idx=None,
        clock_state="direct",
        tolerance_ms=0.0,
        film_hz=24000.0 / 1001.0,
        stencil_indices=(0, 1),
    )

    P_cut = _make_minimal_frame_cut(0, H, W, fg=fg_a, zone=fg_a)
    Q_cut = _make_minimal_frame_cut(1, H, W, fg=fg_b, zone=fg_b)
    things_out = contracts.ThingsOrderOutput(
        cuts_final={0: P_cut, 1: Q_cut},
        cuts_round0={0: P_cut, 1: Q_cut},
    )

    ma_fg = torch.zeros((2, H, W), dtype=torch.float32)
    ma_fg[0] = float(vx_fg)
    mb_fg = torch.zeros((2, H, W), dtype=torch.float32)
    mb_fg[0] = float(-vx_fg)
    P_tm = contracts.FrameThingMotion(frame_idx=0, ma=ma_fg, mb=mb_fg, stiff_models=[], thrown_pct=0.0)
    Q_tm = contracts.FrameThingMotion(frame_idx=1, ma=ma_fg, mb=mb_fg, stiff_models=[], thrown_pct=0.0)
    thing_motion = contracts.ThingMotionOutput(motions={0: P_tm, 1: Q_tm})

    z_bg = torch.zeros((2, H, W), dtype=torch.float32)
    idx_id = torch.arange(H4 * W4, dtype=torch.long).reshape(H4, W4)
    bg_out = contracts.BackgroundOutput(
        ba_k=z_bg.clone(),
        bb_k=z_bg.clone(),
        ba_k1=z_bg.clone(),
        bb_k1=z_bg.clone(),
        fb=torch.zeros((H4, W4), dtype=torch.long),
        ib=idx_id.clone(),
        seen=torch.ones((H4, W4), dtype=torch.bool),
        O_bg=bg_Y.clone(),
        C_bg=bg_UV.clone(),
    )

    pasted_fg4 = ops.u2(fg_s)
    draw_out = contracts.DrawingOutput(
        O=S_true_yu[0].clone(),
        C=S_true_yu[1].clone(),
        fr=torch.zeros((H4, W4), dtype=torch.long),
        idx=idx_id.clone(),
        fg4_P=ops.u2(fg_a),
        fg4_Q=ops.u2(fg_b),
        pasted_fg4=pasted_fg4,
    )

    return {
        "H": H,
        "W": W,
        "grid": grid,
        "src": src,
        "A_yu": A_yu,
        "B_yu": B_yu,
        "S_true_yu": S_true_yu,
        "fg_a": fg_a,
        "fg_s": fg_s,
        "fg_b": fg_b,
        "time_out": time_out,
        "things_out": things_out,
        "thing_motion": thing_motion,
        "bg_out": bg_out,
        "draw_out": draw_out,
        "P_cut": P_cut,
        "Q_cut": Q_cut,
        "P_tm": P_tm,
        "Q_tm": Q_tm,
    }


def _make_opt5_synthetic_patch(
    H_h: int = 28,
    W_h: int = 44,
    *,
    bg_old_y: float = 880.0,
    bg_old_uv: Tuple[float, float] = (512.0, 512.0),
    bg_new_y: float = 420.0,
    bg_new_uv: Tuple[float, float] = (512.0, 512.0),
    fg_y: float = 240.0,
    fg_uv: Tuple[float, float] = (460.0, 550.0),
    mv_x: float = 24.0,
    sc: float = 10.0,
    share: int = 1,
    grow: int = 0,
) -> Dict[str, Any]:
    """Build small synthetic inputs for direct `apply_opt5_rim` calls."""
    H4, W4 = 2 * H_h, 2 * W_h
    grid = ops.get_grid(H_h, W_h, CPU)
    F_y = torch.full((H4, W4), float(bg_old_y), dtype=torch.float32)
    F_uv = torch.empty((2, H_h, W_h), dtype=torch.float32)
    F_uv[0], F_uv[1] = float(bg_old_uv[0]), float(bg_old_uv[1])

    fg_h = torch.zeros((H_h, W_h), dtype=torch.bool)
    fg4 = torch.zeros((H4, W4), dtype=torch.bool)
    m = torch.zeros((2, H_h, W_h), dtype=torch.float32)
    m[0] = float(mv_x)

    O = torch.full((H4, W4), float(bg_new_y), dtype=torch.float32)
    C = torch.empty((2, H_h, W_h), dtype=torch.float32)
    C[0], C[1] = float(bg_new_uv[0]), float(bg_new_uv[1])

    wo = torch.full((H4, W4), float(bg_old_y), dtype=torch.float32)
    wc = torch.empty((2, H_h, W_h), dtype=torch.float32)
    wc[0], wc[1] = float(bg_old_uv[0]), float(bg_old_uv[1])
    kn = torch.ones((H4, W4), dtype=torch.bool)

    o_base = dict(ops.PLAIN_D0)
    o_base["share"] = int(share)
    o_base["grow"] = int(grow)
    o_base["soft"] = 1
    o_base["smooth"] = 1

    return {
        "H_h": H_h,
        "W_h": W_h,
        "H4": H4,
        "W4": W4,
        "grid": grid,
        "F_y": F_y,
        "F_uv": F_uv,
        "fg_h": fg_h,
        "fg4": fg4,
        "m": m,
        "O": O,
        "C": C,
        "wo": wo,
        "wc": wc,
        "kn": kn,
        "sc": float(sc),
        "fg_y": float(fg_y),
        "fg_uv": fg_uv,
        "o_base": o_base,
        "bar": torch.zeros((H_h, W_h), dtype=torch.bool),
        "bar4": torch.zeros((H4, W4), dtype=torch.bool),
        "bar_box4": None,
    }


def _invoke_opt5(
    opt5_mod: Any,
    d: Dict[str, Any],
    *,
    opt5_scale: float = 1.0,
    opt2: int = 0,
    shift_x4: int = 0,
    shift_y4: int = 0,
):
    """Call real `opt5_mod.apply_opt5_rim` cleanly with exact Station 6 argument contract."""
    grid = d["grid"]
    H4, W4 = d["H4"], d["W4"]
    F_frame = (d["F_y"], d["F_uv"], ops.half_frame(d["F_y"], d["F_uv"]))
    fg4 = d["fg4"]
    o_base = d["o_base"]
    ix = (grid.X4.long() + int(shift_x4)).clamp(0, W4 - 1)
    iy = (grid.Y4.long() + int(shift_y4)).clamp(0, H4 - 1)
    ins = torch.ones((H4, W4), dtype=torch.bool)
    only = torch.ones((H4, W4), dtype=torch.bool)
    al = fg4.float()
    if o_base.get("grow", 0):
        gr = int(o_base["grow"])
        al = Fn.max_pool2d(al[None, None], 2 * gr + 1, 1, gr)[0, 0]
    a = Fn.avg_pool2d(al[None, None], 5, 1, 2)[0, 0] if o_base["soft"] else al
    q = iy * W4 + ix
    y_ = d["F_y"].reshape(-1)[q.reshape(-1)].reshape(H4, W4)
    c_ = ops.cub(d["F_uv"], ix[::2, ::2] - grid.X4[::2, ::2], iy[::2, ::2] - grid.Y4[::2, ::2], grid)
    Wo = (d["wo"], d["wc"], d["kn"])

    cut_proxy = types.SimpleNamespace(
        fg=d["fg_h"],
        fg4=d["fg4"],
        sc=d["sc"],
        bar=d["bar"],
        bar4=d["bar4"],
    )
    if d.get("bar_box4") is not None:
        cut_proxy.bar_box4 = d["bar_box4"]

    cub_wrap = lambda M_c, dx_c, dy_c: ops.cub(M_c, dx_c, dy_c, grid)
    return opt5_mod.apply_opt5_rim(
        cut_proxy,
        F_frame,
        d["m"],
        ix,
        iy,
        q,
        ins,
        only,
        al,
        a,
        y_,
        c_,
        d["O"].clone(),
        d["C"].clone(),
        Wo,
        o_base,
        {"opt5": 1, "opt5_scale": float(opt5_scale), "opt2": int(opt2)},
        ops.fill,
        ops.along,
        cub_wrap,
        ops.rd4,
        ops.u2,
        grid.WT,
        grid.X4,
        grid.Y4,
    )


# ==============================================================================
# Item 1: M7 (`stations/frame_fetch.py:483-492`) — MUST FAIL RED PRE-FIX
# ==============================================================================
class Test01_M7_FrameFetchThingUnkContract(unittest.TestCase):
    def test_m7_thing_unk_returns_unknown_zero_trust_while_unconfirmed_fg_returns_visible_half_trust(self):
        """M7: On thing>0 with per-thing labels, `unk=True` (with or without `unconfirmed_fg=True`)
        MUST return UNKNOWN (3) with trust==0.0; `unconfirmed_fg=True` alone returns VISIBLE (0) with
        trust==0.5; clean thing-1 returns VISIBLE/1.0; thing-2 & bg return HIDDEN/0.0; OOB returns OUTSIDE/0.0.
        Negative control: thing=0 (bg) returns VISIBLE/0.5 on `un=True`, VISIBLE/1.0 on clean bg, HIDDEN/0.0 on zone."""
        H, W = 24, 32
        H4, W4 = 2 * H, 2 * W
        Y1, UV1 = _make_textured_yu(H, W, base_y=450.0, amp_y=40.0)

        fg = torch.zeros((H, W), dtype=torch.bool)
        zone = torch.zeros((H, W), dtype=torch.bool)
        un = torch.zeros((H, W), dtype=torch.bool)
        unk = torch.zeros((H, W), dtype=torch.bool)
        unconf = torch.zeros((H, W), dtype=torch.bool)
        labels = torch.zeros((H, W), dtype=torch.long)

        # Disjoint half-res regions (each 4x4 block -> 8x8 full-res pixels):
        #   clean_bg        : y in [0..4),  x in [0..4)
        #   bg_un           : y in [0..4),  x in [4..8)   (zone=False, un=True)
        #   clean_t1        : y in [4..8),  x in [0..4)   (fg=True, lbl=1)
        #   t1_unk_only     : y in [4..8),  x in [4..8)   (fg=True, lbl=1, unk=True)
        #   t1_unconf_only  : y in [4..8),  x in [8..12)  (fg=True, lbl=1, unconfirmed_fg=True)
        #   t1_both         : y in [4..8),  x in [12..16) (fg=True, lbl=1, unk=True & unconfirmed_fg=True)
        #   thing_2         : y in [4..8),  x in [16..20) (fg=True, lbl=2)
        un[0:4, 4:8] = True

        fg[4:8, 0:20] = True
        zone[4:8, 0:20] = True
        labels[4:8, 0:16] = 1
        labels[4:8, 16:20] = 2
        unk[4:8, 4:8] = True
        unconf[4:8, 8:12] = True
        unk[4:8, 12:16] = True
        unconf[4:8, 12:16] = True

        cut1 = _make_minimal_frame_cut(1, H, W, fg=fg, zone=zone, un=un, unk=unk, unconfirmed_fg=unconf)
        z_flow = torch.zeros((2, H, W), dtype=torch.float32)

        # 1. Explicit `place` query covering all 7 states + 2 OOB probes (negative & past-right/bottom)
        #    Half-res cell (hy, hx) center in full-res coords is (2*hx + 1, 2*hy + 1).
        pts_x = torch.tensor([3.0, 11.0, 3.0, 11.0, 19.0, 27.0, 35.0, -4.0, float(W4) + 5.0])
        pts_y = torch.tensor([3.0, 3.0, 11.0, 11.0, 11.0, 11.0, 11.0, 4.0, float(H4) + 3.0])

        res_t1 = fetch_frame_place(
            frame_idx=1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=1,
            place=(pts_x, pts_y),
            cuts={1: cut1},
            fwd_motion={1: z_flow},
            thing_labels={1: labels},
            target_frame_yu=(Y1, UV1),
            fetch_picture=True,
        )
        vis_expected = [
            int(contracts.FrameFetchVisibility.HIDDEN),   # 0: clean bg
            int(contracts.FrameFetchVisibility.HIDDEN),   # 1: bg_un
            int(contracts.FrameFetchVisibility.VISIBLE),  # 2: clean thing-1
            int(contracts.FrameFetchVisibility.UNKNOWN),  # 3: thing-1 + unk=True ONLY  (RED pre-fix: returns VISIBLE!)
            int(contracts.FrameFetchVisibility.VISIBLE),  # 4: thing-1 + unconfirmed_fg=True ONLY
            int(contracts.FrameFetchVisibility.UNKNOWN),  # 5: thing-1 + unk & unconfirmed_fg (RED pre-fix: returns VISIBLE!)
            int(contracts.FrameFetchVisibility.HIDDEN),   # 6: thing-2
            int(contracts.FrameFetchVisibility.OUTSIDE),  # 7: OOB negative
            int(contracts.FrameFetchVisibility.OUTSIDE),  # 8: OOB past edge
        ]
        trust_expected = [0.0, 0.0, 1.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0]

        self.assertEqual(
            res_t1.visibility.tolist(),
            vis_expected,
            f"M7 visibility contract violated: got={res_t1.visibility.tolist()} expected={vis_expected}",
        )
        self.assertTrue(
            torch.allclose(res_t1.trust, torch.tensor(trust_expected, dtype=torch.float32), atol=1e-6),
            f"M7 trust contract violated: got={res_t1.trust.tolist()} expected={trust_expected}",
        )

        # 2. Full-grid (`place=None`) verification of the exact same M7 contract
        res_full = fetch_frame_place(
            frame_idx=1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=1,
            place=None,
            cuts={1: cut1},
            fwd_motion={1: z_flow},
            thing_labels={1: labels},
            target_frame_yu=(Y1, UV1),
            fetch_picture=True,
        )
        self.assertTrue(bool((res_full.visibility[8:16, 0:8] == int(contracts.FrameFetchVisibility.VISIBLE)).all()))
        self.assertTrue(bool((res_full.trust[8:16, 0:8] == 1.0).all()))
        self.assertTrue(bool((res_full.visibility[8:16, 8:16] == int(contracts.FrameFetchVisibility.UNKNOWN)).all()))
        self.assertTrue(bool((res_full.trust[8:16, 8:16] == 0.0).all()))
        self.assertTrue(bool((res_full.visibility[8:16, 16:24] == int(contracts.FrameFetchVisibility.VISIBLE)).all()))
        self.assertTrue(bool((res_full.trust[8:16, 16:24] == 0.5).all()))
        self.assertTrue(bool((res_full.visibility[8:16, 24:32] == int(contracts.FrameFetchVisibility.UNKNOWN)).all()))
        self.assertTrue(bool((res_full.trust[8:16, 24:32] == 0.0).all()))
        self.assertTrue(bool((res_full.visibility[8:16, 32:40] == int(contracts.FrameFetchVisibility.HIDDEN)).all()))
        self.assertTrue(bool((res_full.trust[8:16, 32:40] == 0.0).all()))

        # 3. Same-input negative control: thing=0 (background) uses `zone` & `un` (NOT `unk`!)
        res_bg = fetch_frame_place(
            frame_idx=1,
            anchor_frame_idx=1,
            moment=0.0,
            thing=contracts.FRAME_FETCH_THING_BG,
            place=(pts_x, pts_y),
            cuts={1: cut1},
            fwd_motion={1: z_flow},
            thing_labels={1: labels},
            target_frame_yu=(Y1, UV1),
            fetch_picture=True,
        )
        bg_vis_expected = [
            int(contracts.FrameFetchVisibility.VISIBLE),  # 0: clean bg
            int(contracts.FrameFetchVisibility.VISIBLE),  # 1: bg_un -> VISIBLE with trust 0.5
            int(contracts.FrameFetchVisibility.HIDDEN),   # 2: zone=True
            int(contracts.FrameFetchVisibility.HIDDEN),   # 3: zone=True
            int(contracts.FrameFetchVisibility.HIDDEN),   # 4: zone=True
            int(contracts.FrameFetchVisibility.HIDDEN),   # 5: zone=True
            int(contracts.FrameFetchVisibility.HIDDEN),   # 6: zone=True
            int(contracts.FrameFetchVisibility.OUTSIDE),  # 7: OOB
            int(contracts.FrameFetchVisibility.OUTSIDE),  # 8: OOB
        ]
        bg_trust_expected = [1.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]
        self.assertEqual(res_bg.visibility.tolist(), bg_vis_expected)
        self.assertTrue(torch.allclose(res_bg.trust, torch.tensor(bg_trust_expected, dtype=torch.float32), atol=1e-6))


# ==============================================================================
# Item 2: BH5 #6 (`stations/frame_fetch.py:400-408`) — PASSING REGRESSION PROOF
# ==============================================================================
class Test02_BH5_6_FrameFetchMissingFrameKey(unittest.TestCase):
    def test_bh5_6_missing_frame_key_in_thing_labels_returns_unknown_not_outside_or_visible(self):
        """BH5 #6: Querying `frame_idx=2` when `thing_labels` has only `{1: labels}` fails closed to
        ALL `UNKNOWN (3)`, `trust == 0.0`, `luma == 0.0`, `chroma == 0.0` (never OUTSIDE or VISIBLE).
        Negative controls prove `thing=0` with `{}` and `thing=1` with `{2: labels}` return VISIBLE/1.0."""
        H, W = 24, 32
        Y1, UV1 = _make_textured_yu(H, W, base_y=360.0)
        Y2, UV2 = _make_textured_yu(H, W, base_y=620.0)

        fg = torch.zeros((H, W), dtype=torch.bool)
        fg[6:18, 8:24] = True
        labels = torch.where(fg, torch.ones((H, W), dtype=torch.long), torch.zeros((H, W), dtype=torch.long))
        cut1 = _make_minimal_frame_cut(1, H, W, fg=fg, zone=fg)
        cut2 = _make_minimal_frame_cut(2, H, W, fg=fg, zone=fg)
        flow_fwd = torch.zeros((2, H, W), dtype=torch.float32)
        flow_bwd = torch.zeros((2, H, W), dtype=torch.float32)

        # Full-grid query: frame_idx=2 missing from thing_labels={1: labels}
        res_miss = fetch_frame_place(
            frame_idx=2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=1,
            cuts={1: cut1, 2: cut2},
            fwd_motion={1: flow_fwd},
            bwd_motion={2: flow_bwd},
            thing_labels={1: labels},
            target_frame_yu=(Y2, UV2),
            fetch_picture=True,
        )
        self.assertTrue(
            bool((res_miss.visibility == int(contracts.FrameFetchVisibility.UNKNOWN)).all()),
            f"Expected ALL UNKNOWN (3), got unique={res_miss.visibility.unique().tolist()}",
        )
        self.assertFalse(bool((res_miss.visibility == int(contracts.FrameFetchVisibility.OUTSIDE)).any()))
        self.assertFalse(bool((res_miss.visibility == int(contracts.FrameFetchVisibility.VISIBLE)).any()))
        self.assertEqual(float(res_miss.trust.abs().max()), 0.0)
        self.assertIsNotNone(res_miss.luma)
        self.assertIsNotNone(res_miss.chroma)
        self.assertEqual(float(res_miss.luma.abs().max()), 0.0)
        self.assertEqual(float(res_miss.chroma.abs().max()), 0.0)

        # Point-place query with missing key 2 also fails closed identically
        px = torch.tensor([20.0, 24.0, 4.0])
        py = torch.tensor([20.0, 24.0, 4.0])
        res_miss_pts = fetch_frame_place(
            frame_idx=2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=1,
            place=(px, py),
            cuts={1: cut1, 2: cut2},
            fwd_motion={1: flow_fwd},
            bwd_motion={2: flow_bwd},
            thing_labels={1: labels},
            target_frame_yu=(Y2, UV2),
            fetch_picture=True,
        )
        self.assertTrue(bool((res_miss_pts.visibility == int(contracts.FrameFetchVisibility.UNKNOWN)).all()))
        self.assertEqual(float(res_miss_pts.trust.abs().max()), 0.0)
        self.assertEqual(float(res_miss_pts.luma.abs().max()), 0.0)
        self.assertEqual(float(res_miss_pts.chroma.abs().max()), 0.0)

        # Negative control 1: same call with thing=0 (bg) and thing_labels={} -> VISIBLE/1.0 on bg!
        res_bg = fetch_frame_place(
            frame_idx=2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=contracts.FRAME_FETCH_THING_BG,
            cuts={1: cut1, 2: cut2},
            fwd_motion={1: flow_fwd},
            bwd_motion={2: flow_bwd},
            thing_labels={},
            target_frame_yu=(Y2, UV2),
            fetch_picture=True,
        )
        bg_mask4 = ops.u2(~fg)
        self.assertTrue(bool((res_bg.visibility[bg_mask4] == int(contracts.FrameFetchVisibility.VISIBLE)).all()))
        self.assertTrue(bool((res_bg.trust[bg_mask4] == 1.0).all()))
        self.assertGreater(float(res_bg.luma[bg_mask4].mean()), 400.0)

        # Negative control 2: same call with thing=1 and thing_labels={2: labels} -> VISIBLE/1.0 on thing-1!
        res_ok = fetch_frame_place(
            frame_idx=2,
            anchor_frame_idx=1,
            moment=0.25,
            thing=1,
            cuts={1: cut1, 2: cut2},
            fwd_motion={1: flow_fwd},
            bwd_motion={2: flow_bwd},
            thing_labels={2: labels},
            target_frame_yu=(Y2, UV2),
            fetch_picture=True,
        )
        fg_mask4 = ops.u2(fg)
        self.assertTrue(bool((res_ok.visibility[fg_mask4] == int(contracts.FrameFetchVisibility.VISIBLE)).all()))
        self.assertTrue(bool((res_ok.trust[fg_mask4] == 1.0).all()))
        self.assertGreater(float(res_ok.luma[fg_mask4].mean()), 400.0)


# ==============================================================================
# Item 3: BH5 #7 (`ext_modules.py:336` & `run.py:190-193`) — PASSING PROOF
# ==============================================================================
class Test03_BH5_7_CamPlaneNon16x9Stride(unittest.TestCase):
    def test_bh5_7_frozen_plain_cam_plane_and_local_non16x9_no_overflow_plus_negative_control(self):
        """BH5 #7: `_load_frozen_plain_bundle(40, 50, cpu)` uses `n_cols = 17` (not `*16`),
        so `cam.plane` & `cam.local` execute cleanly on non-16:9 fields with `X >= 48`.
        Negative control proves old `*16` stride collides at `(X=48, Y=0)` vs `(X=0, Y=3)` and overflows."""
        H, W = 40, 50
        step = max(1, W // 16)
        self.assertEqual(step, 3)
        n_cols = (W - 1) // step + 1
        self.assertEqual(n_cols, 17)
        self.assertGreater(n_cols, 16)

        _, cm_m, _, _ = ext_modules._load_frozen_plain_bundle(H, W, CPU)

        # Test BOTH floor cell grid (10, 12) AND ceil cell grid (10, 13) where col 12 reaches X=50.0 >= 48!
        for h_c, w_c in ((10, 12), (10, 13)):
            y_g, x_g = cm_m.grid(h_c, w_c)
            F = torch.zeros((3, h_c, w_c), dtype=torch.float32)
            F[0] = 2.5 + 0.03 * (x_g - W / 2.0)
            F[1] = -1.25 + 0.02 * (y_g - H / 2.0)
            s = torch.ones((h_c, w_c), dtype=torch.float32)
            cf, qf = cm_m.plane(F, s)
            self.assertIsNotNone(cf, f"cam.plane returned None on {(h_c, w_c)}")
            self.assertGreater(qf, 0.90)
            self.assertTrue(bool(torch.isfinite(cf).all()))
            loc_v, m_loc, P_plane = cm_m.local(F, s, cf)
            self.assertEqual(tuple(loc_v.shape), (2, h_c, w_c))
            self.assertTrue(bool(torch.isfinite(loc_v).all()))
            self.assertLess(float((loc_v - F[:2]).abs().max()), 0.5)

        # Also verify exact-multiple-of-4 non-16:9 (44, 52) -> (11, 13), max X = 50.0 >= 48
        _, cm_m2, _, _ = ext_modules._load_frozen_plain_bundle(44, 52, CPU)
        y_g2, x_g2 = cm_m2.grid(11, 13)
        self.assertGreaterEqual(float(x_g2.max()), 48.0)
        F2 = torch.zeros((3, 11, 13), dtype=torch.float32)
        F2[0] = 3.0
        F2[1] = -1.0
        s2 = torch.ones((11, 13), dtype=torch.float32)
        cf2, qf2 = cm_m2.plane(F2, s2)
        self.assertIsNotNone(cf2)
        self.assertGreater(qf2, 0.95)
        loc2, _, _ = cm_m2.local(F2, s2, cf2)
        self.assertTrue(bool(torch.isfinite(loc2).all()))

        # Same-input negative control: prove old `*16` formula collides & overflows at X >= 48
        old_cell = lambda x_v, y_v: (int(y_v) // step) * 16 + (int(x_v) // step)
        new_cell = lambda x_v, y_v: (int(y_v) // step) * n_cols + (int(x_v) // step)
        # Collision: (X=48, Y=0) maps to 16 == (X=0, Y=3) under old `*16`, whereas fixed `n_cols=17` separates 16 != 17
        self.assertEqual(old_cell(48, 0), old_cell(0, 3))
        self.assertNotEqual(new_cell(48, 0), new_cell(0, 3))
        # Overflow: at (X=48, Y=39), old index = 13*16 + 16 = 224 overflows original 9*16+16=160 and exact-row 14*16=224;
        # and for a slightly taller non-16:9 block at (X=48, Y=42), old index = 14*16 + 16 = 240 overflows ((40-1)//3+2)*16 = 240!
        old_n_exact = ((H - 1) // step + 1) * 16
        old_n_orig = 9 * 16 + 16
        old_idx_39_48 = torch.tensor([old_cell(48, 39)], dtype=torch.long)
        with self.assertRaises(IndexError):
            torch.zeros(old_n_exact).index_add_(0, old_idx_39_48, torch.ones(1))
        with self.assertRaises(IndexError):
            torch.zeros(old_n_orig).index_add_(0, old_idx_39_48, torch.ones(1))
        new_n = ((H - 1) // step + 2) * n_cols
        new_idx_39_48 = torch.tensor([new_cell(48, 39)], dtype=torch.long)
        buf_ok = torch.zeros(new_n).index_add_(0, new_idx_39_48, torch.ones(1))
        self.assertEqual(float(buf_ok[new_idx_39_48[0]]), 1.0)

        # Verify `run.py` replacement string for `cell=(Y//120)` uses `n_cols`, NOT `*16`
        with open(os.path.join(DJ_BASE_ROOT, "run.py"), "r", encoding="utf-8") as fh:
            run_src = fh.read()
        idx_c = run_src.find("cell=(Y//120)")
        self.assertNotEqual(idx_c, -1, "Expected cam.py patch site in run.py")
        idx_rep = run_src.find('f"cell=(Y//', idx_c)
        self.assertNotEqual(idx_rep, -1, "Expected f-string replacement after cell=(Y//120) in run.py")
        rep_snippet = run_src[idx_rep : idx_rep + 220]
        self.assertIn("(W_h-1)//max(1, W_h//16)+1", rep_snippet)
        self.assertNotIn("long()*16+", rep_snippet)


# ==============================================================================
# Item 4: BH5 #4 (`stations/opt5_rim.py:297-300`) — PASSING REGRESSION PROOF
# ==============================================================================
class Test04_BH5_4_Opt5Opt2Isolation(unittest.TestCase):
    def test_bh5_4_opt5_with_opt2_succeeds_without_opt2_bar_on_sys_path(self):
        """BH5 #4: With `opt2_bar` removed from `sys.modules` and `SETL_V5C_DIR` absent from `sys.path`,
        bare `importlib.import_module("opt2_bar")` fails (negative control), while `apply_opt5_rim(..., opts={'opt2': 1})`
        succeeds via `ext_modules.load_opt2()`, produces finite outputs, and prevents bright-bar chroma bleed."""
        prev_path = list(sys.path)
        prev_opt2_mod = sys.modules.pop("opt2_bar", None)
        setl_norm = os.path.normcase(os.path.abspath(ext_modules.SETL_V5C_DIR))
        try:
            sys.path[:] = [
                p for p in sys.path if os.path.normcase(os.path.abspath(p or ".")) != setl_norm
            ]
            # Same-environment negative control: bare import of opt2_bar MUST fail!
            with self.assertRaises(ModuleNotFoundError):
                importlib.import_module("opt2_bar")

            H_h, W_h = 24, 32
            d = _make_opt5_synthetic_patch(
                H_h,
                W_h,
                bg_old_y=320.0,
                bg_old_uv=(512.0, 512.0),
                bg_new_y=320.0,
                bg_new_uv=(512.0, 512.0),
                fg_y=640.0,
                fg_uv=(480.0, 540.0),
                mv_x=6.0,
                share=1,
                grow=0,
            )
            # Top & bottom 8-px full-res (4-px half-res) black bars; poison bar chroma with 920.0!
            bar_h4 = 8
            bar_hh = 4
            d["bar"][:bar_hh, :] = True
            d["bar"][-bar_hh:, :] = True
            d["bar4"][:bar_h4, :] = True
            d["bar4"][-bar_h4:, :] = True
            d["bar_box4"] = (0, bar_h4, d["W4"], d["H4"] - bar_h4)

            d["F_y"][d["bar4"]] = 64.0
            d["wo"][d["bar4"]] = 64.0
            d["O"][d["bar4"]] = 64.0
            # Extreme bright chroma strictly inside bar rows to prove cub_clamped prevents bleed
            d["wc"][:, d["bar"]] = 920.0
            d["F_uv"][:, d["bar"]] = 920.0

            # Foreground object abutting top bar boundary (y_h in [4..16), x_h in [8..24))
            d["fg_h"][bar_hh:16, 8:24] = True
            d["fg4"][bar_h4:32, 16:48] = True
            d["F_y"][d["fg4"]] = d["fg_y"]
            d["F_uv"][0, d["fg_h"]] = d["fg_uv"][0]
            d["F_uv"][1, d["fg_h"]] = d["fg_uv"][1]

            opt5_mod = ext_modules.load_opt5()
            # Shift by 1 full-res pixel vertically so 4-tap cubic taps would touch bar row 3 if unclamped!
            y_out, c_out, on, aa, al2 = _invoke_opt5(
                opt5_mod, d, opt5_scale=1.0, opt2=1, shift_x4=1, shift_y4=-1
            )

            self.assertTrue(bool(torch.isfinite(y_out).all()))
            self.assertTrue(bool(torch.isfinite(c_out).all()))
            self.assertTrue(bool(torch.isfinite(aa).all()))
            self.assertTrue(bool(torch.isfinite(al2).all()))
            # Active picture chroma right next to top bar (row bar_hh = 4) must NEVER bleed toward 920.0!
            active_c = c_out[:, bar_hh : H_h - bar_hh, :]
            self.assertLessEqual(
                float(active_c.max()),
                560.0,
                f"Bright bar chroma (920.0) bled into active region: max={float(active_c.max()):.2f}",
            )
            self.assertGreaterEqual(float(active_c.min()), 450.0)
            self.assertNotIn("opt2_bar", sys.modules)
        finally:
            sys.path[:] = prev_path
            sys.modules.pop("opt2_bar", None)
            if prev_opt2_mod is not None:
                sys.modules["opt2_bar"] = prev_opt2_mod


# ==============================================================================
# Item 5: H-02 (`stations/station7_limits_checks.py:517-524`) — MUST FAIL RED
# ==============================================================================
class Test05_H02_Station7MotionFrameAlignment(unittest.TestCase):
    def test_h02_station7_motion_a_and_b_aligned_to_P_cut_and_Q_cut_not_pasted_h(self):
        """H-02: `motion_a_half` MUST be muxed on `P_cut.fg` (frame k coords) and `motion_b_half`
        on `Q_cut.fg` (frame k+1 coords), NOT shown-moment `pasted_h`.
        Same-input negative control via `metrics.warp_pair_bgr_for_worst_check` proves frame-aligned
        motion warps A & B to the true `s=0.5` object far more accurately than `pasted_h`-muxed motion."""
        b = _make_station7_bundle(H=24, W=36, vx_fg=8.0, s_eff=0.5)
        reg = load_registry()
        _, sw = reg.resolve_preset("L12")

        out = run_station7_limits_checks(
            b["src"],
            b["time_out"],
            b["things_out"],
            b["thing_motion"],
            b["bg_out"],
            b["draw_out"],
            sw,
            CPU,
        )

        expected_ma = torch.where(b["P_cut"].fg[None], b["P_tm"].ma, b["bg_out"].ba_k)
        expected_mb = torch.where(b["Q_cut"].fg[None], b["Q_tm"].mb, b["bg_out"].bb_k1)
        pasted_h = b["draw_out"].pasted_fg4[::2, ::2]

        # Same-input geometry sanity: trailing & leading edges are non-empty!
        trail_a = b["P_cut"].fg & (~pasted_h)
        lead_a = pasted_h & (~b["P_cut"].fg)
        trail_b = b["Q_cut"].fg & (~pasted_h)
        lead_b = pasted_h & (~b["Q_cut"].fg)
        self.assertGreater(int(trail_a.sum()), 20)
        self.assertGreater(int(lead_a.sum()), 20)
        self.assertGreater(int(trail_b.sum()), 20)
        self.assertGreater(int(lead_b.sum()), 20)

        # Negative control on exact same inputs via metrics.warp_pair_bgr_for_worst_check:
        # Compare true frame-aligned motion vs pre-fix `pasted_h`-muxed motion on the lookback zones
        # whose true source pixels lie in `P_cut.fg & ~pasted_h` (left half of shown object for A)
        # and `Q_cut.fg & ~pasted_h` (right half of shown object for B):
        #   - Frame A lookback zone: shown `x_h in [12, 16)` (maps back to frame A `x_h in [8, 12)` == trail_a)
        #   - Frame B lookback zone: shown `x_h in [18, 22)` (maps back to frame B `x_h in [22, 26)` == trail_b)
        buggy_ma = torch.where(pasted_h[None], b["P_tm"].ma, b["bg_out"].ba_k)
        buggy_mb = torch.where(pasted_h[None], b["Q_tm"].mb, b["bg_out"].bb_k1)
        true_bgr = metrics.yuv_to_bgr8(b["S_true_yu"][0], b["S_true_yu"][1]).astype(np.float32)

        a_ok, av_ok, b_ok, bv_ok = metrics.warp_pair_bgr_for_worst_check(
            b["A_yu"], b["B_yu"], expected_ma, expected_mb, 0.5
        )
        a_bad, av_bad, b_bad, bv_bad = metrics.warp_pair_bgr_for_worst_check(
            b["A_yu"], b["B_yu"], buggy_ma, buggy_mb, 0.5
        )
        zone_a4 = np.zeros_like(av_ok, dtype=bool)
        zone_a4[14:34, 25:31] = True  # Interior of shown x_h in [12, 16), y_h in [6, 18)
        zone_b4 = np.zeros_like(bv_ok, dtype=bool)
        zone_b4[14:34, 37:43] = True  # Interior of shown x_h in [18, 22), y_h in [6, 18)

        err_ok_a = float(np.abs(a_ok.astype(np.float32) - true_bgr)[zone_a4 & av_ok].mean())
        err_ok_b = float(np.abs(b_ok.astype(np.float32) - true_bgr)[zone_b4 & bv_ok].mean())
        err_bad_a = float(np.abs(a_bad.astype(np.float32) - true_bgr)[zone_a4 & av_bad].mean())
        err_bad_b = float(np.abs(b_bad.astype(np.float32) - true_bgr)[zone_b4 & bv_bad].mean())
        self.assertLess(
            err_ok_a,
            err_bad_a * 0.25,
            f"Negative control weak on A lookback zone: aligned={err_ok_a:.2f} vs pasted_h={err_bad_a:.2f}",
        )
        self.assertLess(
            err_ok_b,
            err_bad_b * 0.25,
            f"Negative control weak on B lookback zone: aligned={err_ok_b:.2f} vs pasted_h={err_bad_b:.2f}",
        )

        # Primary assertions (FAIL RED pre-fix!):
        self.assertTrue(
            torch.equal(out.motion_a_half[:, trail_a], b["P_tm"].ma[:, trail_a]),
            "H-02: Trailing edge P_cut.fg & ~pasted_h must carry P_tm.ma (not background motion)!",
        )
        self.assertTrue(
            torch.equal(out.motion_a_half[:, lead_a], b["bg_out"].ba_k[:, lead_a]),
            "H-02: Leading edge pasted_h & ~P_cut.fg must carry bg_out.ba_k (not foreground motion)!",
        )
        self.assertTrue(
            torch.equal(out.motion_a_half, expected_ma),
            "H-02: motion_a_half must match torch.where(P_cut.fg[None], P_tm.ma, bg_out.ba_k)!",
        )
        self.assertTrue(
            torch.equal(out.motion_b_half[:, trail_b], b["Q_tm"].mb[:, trail_b]),
            "H-02: Trailing edge Q_cut.fg & ~pasted_h must carry Q_tm.mb!",
        )
        self.assertTrue(
            torch.equal(out.motion_b_half[:, lead_b], b["bg_out"].bb_k1[:, lead_b]),
            "H-02: Leading edge pasted_h & ~Q_cut.fg must carry bg_out.bb_k1!",
        )
        self.assertTrue(
            torch.equal(out.motion_b_half, expected_mb),
            "H-02: motion_b_half must match torch.where(Q_cut.fg[None], Q_tm.mb, bg_out.bb_k1)!",
        )


# ==============================================================================
# Item 6: H-11 (`stations/station7_limits_checks.py:606-624`) — MUST FAIL RED
# ==============================================================================
class Test06_H11_Station7DiagnosticsPropagation(unittest.TestCase):
    def test_h11_station7_propagates_repaired_status_and_camera_status_to_diagnostics(self):
        """H-11: `run_station7_limits_checks(..., motion_in=motion_in)` MUST expose both
        `repaired_status` (preserving `fg_id_mismatch_a=0.125`) and `camera_status` in
        `FinalOutput.diagnostics` (and stay consistent with any `motion` sub-dict if present)."""
        b = _make_station7_bundle(H=24, W=36)
        H, W = b["H"], b["W"]
        reg = load_registry()
        _, sw = reg.resolve_preset("L12")
        sw_rep = {**sw, "motion_source": "repaired"}

        dummy_rep = contracts.RepairedFrameMotion(
            a=(torch.zeros((2, H, W)), torch.ones((H, W), dtype=torch.bool)),
            b=(torch.zeros((2, H, W)), torch.ones((H, W), dtype=torch.bool)),
            thing_map=torch.zeros((H, W), dtype=torch.long),
            un_scene=torch.zeros((H, W), dtype=torch.bool),
            source="disk_frozen_M+fg_id_mismatch_a=0.125",
            un_mark=torch.zeros((H, W), dtype=torch.bool),
        )
        motion_in = contracts.MotionInOutput(
            motion_source="repaired",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs={},
            trust_pairs={},
            walls={0: (None, None), 1: (None, None)},
            camera_status={0: "stored_new_camera", 1: "wall_pair_fallback"},
            repaired={0: dummy_rep, 1: dummy_rep},
            repaired_status="0:disk_frozen_M+fg_id_mismatch_a=0.125,1:disk_frozen_M",
        )

        out = run_station7_limits_checks(
            b["src"],
            b["time_out"],
            b["things_out"],
            b["thing_motion"],
            b["bg_out"],
            b["draw_out"],
            sw_rep,
            CPU,
            motion_in=motion_in,
        )

        self.assertIn("repaired_status", out.diagnostics, "H-11: repaired_status missing from FinalOutput.diagnostics!")
        self.assertEqual(out.diagnostics["repaired_status"], motion_in.repaired_status)
        self.assertIn("fg_id_mismatch_a=0.125", out.diagnostics["repaired_status"])
        self.assertIn("camera_status", out.diagnostics, "H-11: camera_status missing from FinalOutput.diagnostics!")
        self.assertEqual(out.diagnostics["camera_status"], motion_in.camera_status)
        if "motion" in out.diagnostics and isinstance(out.diagnostics["motion"], dict):
            if "repaired_status" in out.diagnostics["motion"]:
                self.assertEqual(out.diagnostics["motion"]["repaired_status"], motion_in.repaired_status)
            if "camera_status" in out.diagnostics["motion"]:
                self.assertEqual(out.diagnostics["motion"]["camera_status"], motion_in.camera_status)

        # Negative control: clean raw motion_in propagates its distinct clean status (proves non-hardcoded!)
        motion_clean = contracts.MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs={},
            trust_pairs={},
            walls={0: (None, None), 1: (None, None)},
            camera_status={0: "stored_cam", 1: "stored_cam"},
            repaired=None,
            repaired_status="raw_only",
        )
        out_clean = run_station7_limits_checks(
            b["src"],
            b["time_out"],
            b["things_out"],
            b["thing_motion"],
            b["bg_out"],
            b["draw_out"],
            sw,
            CPU,
            motion_in=motion_clean,
        )
        self.assertEqual(out_clean.diagnostics["repaired_status"], "raw_only")
        self.assertEqual(out_clean.diagnostics["camera_status"], {0: "stored_cam", 1: "stored_cam"})


# ==============================================================================
# Item 7: H-12 (Underscore-adjacent AST Lint + Prod Scan) — MUST FAIL RED
# ==============================================================================
class Test07_H12_UnderscoreAdjacentASTLint(unittest.TestCase):

    def test_h12_dj_base_lint_catches_underscore_adjacent_clips_and_places(self):
        """H-12: `TestZeroClipNamesAndSizesASTLint._scan_source` MUST catch all 5 underscore-adjacent
        clip/place violations while allowing benign non-matches."""
        mod = _load_module_readonly(
            "_rt_h12_test_dj_base_cpu",
            os.path.join(DJ_BASE_ROOT, "tests", "test_dj_base_cpu.py"),
        )
        linter = mod.TestZeroClipNamesAndSizesASTLint()

        offending = (
            'X = "clip_Jockey_1"\n'
            'Y = "ReadySetGo_362"\n'
            'P = "place_O15_x"\n'
            'Q = "B21_frame"\n'
            'Z = "my_park_joy_v2"\n'
        )
        viols = linter._scan_source(offending, "<underscore_bad>")
        self.assertGreaterEqual(
            len(viols),
            5,
            f"H-12: TestZeroClipNamesAndSizesASTLint missed underscore-adjacent violations! got={viols}",
        )
        # Verify each of the 5 individually so no single item can hide behind duplicate matches
        for line_i in offending.strip().splitlines():
            v_one = linter._scan_source(line_i + "\n", "<single_bad>")
            self.assertGreaterEqual(
                len(v_one),
                1,
                f"H-12: TestZeroClipNamesAndSizesASTLint missed {line_i!r}! got={v_one}",
            )

        # Negative control: benign identifiers & out-of-range tokens produce 0 violations
        benign = 'x = "B100"\ny = "O99"\nz = "object_id"\nw = "BO15A"\n'
        self.assertEqual(linter._scan_source(benign, "<benign>"), [])

    def test_h12_all_five_sibling_test_files_catch_underscore_adjacent_violations(self):
        """H-12: All 5 sibling `test_*_cpu.py` AST linters MUST catch underscore-adjacent clip/place IDs."""
        siblings = (
            ("test_fast_obj_switches_cpu.py", "TestMetadataAndASTLint"),
            ("test_focus_edge_switches_cpu.py", "TestZeroClipNamesSizesAndCacheHygiene"),
            ("test_lit_front_see_through_cpu.py", "TestCardSpecsAndASTLint"),
            ("test_lit_rim_thin_lock_cpu.py", "TestCardMetadataAndASTLint"),
            ("test_things_lite_cpu.py", "TestASTLintMetadataAndEndToEndPipelineContract"),
        )
        snippet_bad = 'X = "ReadySetGo_362"\nP = "place_O15_x"\n'
        snippet_ok = 'x = "B100"\ny = "O99"\nz = "object_id"\n'

        failures: List[str] = []
        for fname, cls_name in siblings:
            mod = _load_module_readonly(
                f"_rt_h12_{os.path.splitext(fname)[0]}",
                os.path.join(DJ_BASE_ROOT, "tests", fname),
            )
            linter = getattr(mod, cls_name)()
            viols = linter._scan_source(snippet_bad, f"<{fname}_bad>")
            if len(viols) < 2:
                failures.append(f"{fname}.{cls_name} caught only {len(viols)}/2 violations: {viols}")
            benign_v = linter._scan_source(snippet_ok, f"<{fname}_ok>")
            if benign_v:
                failures.append(f"{fname}.{cls_name} false-flagged benign snippet: {benign_v}")

        self.assertEqual(failures, [], "H-12 sibling AST lint failures:\n" + "\n".join(failures))

    def test_h12_all_production_files_clean_under_tightened_regex(self):
        """H-12: Scanning `ops.py`, `contracts.py`, `cache.py`, and ALL `stations/*.py` with the
        tightened `(?<![A-Za-z0-9])...(?![A-Za-z0-9])` regex MUST return 0 violations."""
        targets = [
            os.path.join(DJ_BASE_ROOT, "ops.py"),
            os.path.join(DJ_BASE_ROOT, "contracts.py"),
            os.path.join(DJ_BASE_ROOT, "cache.py"),
        ]
        st_dir = os.path.join(DJ_BASE_ROOT, "stations")
        for fn in sorted(os.listdir(st_dir)):
            if fn.endswith(".py"):
                targets.append(os.path.join(st_dir, fn))

        try:
            from ast_lint_helper import FORBIDDEN_CLIP_RES, FORBIDDEN_PLACE_RE, scan_algorithm_source
        except ImportError:
            _hp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ast_lint_helper.py")
            _sp = importlib.util.spec_from_file_location("ast_lint_helper", _hp)
            assert _sp is not None and _sp.loader is not None
            _mod = importlib.util.module_from_spec(_sp)
            _sp.loader.exec_module(_mod)
            FORBIDDEN_CLIP_RES = _mod.FORBIDDEN_CLIP_RES
            FORBIDDEN_PLACE_RE = _mod.FORBIDDEN_PLACE_RE
            scan_algorithm_source = _mod.scan_algorithm_source

        hits: List[str] = []
        for path in targets:
            rel = os.path.relpath(path, DJ_BASE_ROOT)
            with open(path, "r", encoding="utf-8") as fh:
                src = fh.read()
            if os.path.normpath(rel).startswith(os.path.join("stations", "")):
                hits.extend(scan_algorithm_source(src, rel))
            else:
                # Non-algorithm infra files (datasets, ext_modules, metrics, ops, run, etc.)
                # are checked for clip/place tokens only.
                for clip, clip_re in FORBIDDEN_CLIP_RES:
                    for m in clip_re.finditer(src):
                        ln = src.count("\n", 0, m.start()) + 1
                        hits.append(f"{rel}:{ln}: forbidden clip token {m.group(0)!r}")
                for m in FORBIDDEN_PLACE_RE.finditer(src):
                    ln = src.count("\n", 0, m.start()) + 1
                    hits.append(f"{rel}:{ln}: forbidden place token {m.group(0)!r}")

        self.assertEqual(hits, [], "H-12 production files contain forbidden clip/place tokens:\n" + "\n".join(hits))


# ==============================================================================
# Item 8: M-04 (`ops.py:667` `owner_rel` clamp) — MUST FAIL RED PRE-FIX
# ==============================================================================
class Test08_M04_OpsOwnerRelClamp(unittest.TestCase):
    def _make_owner_data(self, HC: int, WC: int) -> ops.OwnerData:
        n = 2
        a = torch.zeros((n, 2, HC, WC), dtype=torch.float32)
        a[0, 0] = 0.0
        a[1, 0] = 10.0
        D = torch.zeros((n, n, HC, WC), dtype=torch.float32)
        # Encode unique per-cell value in D[0, 1] so row-wrap vs border-clamp is strictly distinguishable!
        cell_vals = torch.arange(1, HC * WC + 1, dtype=torch.float32).reshape(HC, WC) * 0.1
        D[0, 1] = cell_vals
        D[1, 0] = -cell_vals
        q_map = torch.full((HC, WC), 0.75, dtype=torch.float32)
        wa = torch.zeros((2, HC, WC), dtype=torch.float32)
        return ops.OwnerData(n=n, a=a, D=D, q=q_map, wa=wa)

    def test_m04_owner_rel_clamps_non_mult4_and_oob_indices_with_mult4_parity(self):
        """M-04: `ops.owner_rel` on non-multiple-of-4 grid (H=18, W=22 -> HC=4, WC=5) and OOB `q`
        must clamp cleanly without `IndexError` or row wrap; exact mult-4 grid retains 0.0 ULP parity."""
        H, W = 18, 22
        grid = ops.get_grid(H, W, CPU)
        self.assertEqual((grid.HC, grid.WC), (4, 5))
        P = self._make_owner_data(grid.HC, grid.WC)

        q_all = torch.arange(H * W, dtype=torch.long)
        v1 = torch.zeros((2, H * W), dtype=torch.float32)
        v2 = torch.zeros((2, H * W), dtype=torch.float32)
        v2[0] = 10.0

        # Primary test 1: full non-mult-4 grid (reaches y=17 -> 17//4=4==HC and x=21 -> 21//4=5==WC)
        rel_all = ops.owner_rel(P, q_all, v1, v2, grid)
        self.assertEqual(tuple(rel_all.shape), (H * W,))
        self.assertTrue(bool(torch.isfinite(rel_all).all()))
        # Border pixel (y=0, x=21) MUST clamp to cell (0, 4) (D=0.5), NOT wrap into cell (1, 0) (D=0.6)!
        self.assertAlmostEqual(float(rel_all[0 * W + 21]), float(P.D[0, 1, 0, 4]), places=6)
        # Bottom-right corner (y=17, x=21) MUST clamp to cell (3, 4)!
        self.assertAlmostEqual(float(rel_all[17 * W + 21]), float(P.D[0, 1, 3, 4]), places=6)

        # Primary test 2: OOB indices [-3, 0, H*W + 50]
        q_oob = torch.tensor([-3, 0, H * W + 50], dtype=torch.long)
        v1_3 = torch.zeros((2, 3), dtype=torch.float32)
        v2_3 = torch.zeros((2, 3), dtype=torch.float32)
        v2_3[0] = 10.0
        rel_oob = ops.owner_rel(P, q_oob, v1_3, v2_3, grid)
        self.assertEqual(tuple(rel_oob.shape), (3,))
        self.assertTrue(bool(torch.isfinite(rel_oob).all()))
        self.assertAlmostEqual(float(rel_oob[0]), float(P.D[0, 1, 0, 0]), places=6)
        self.assertAlmostEqual(float(rel_oob[1]), float(P.D[0, 1, 0, 0]), places=6)
        self.assertAlmostEqual(float(rel_oob[2]), float(P.D[0, 1, 3, 4]), places=6)

        # Negative control / exact 0.0 ULP parity on multiple-of-4 grid (H=16, W=20 -> HC=4, WC=5)
        H4m, W4m = 16, 20
        grid_m = ops.get_grid(H4m, W4m, CPU)
        Pm = self._make_owner_data(grid_m.HC, grid_m.WC)
        q_m = torch.arange(H4m * W4m, dtype=torch.long)
        v1_m = torch.zeros((2, H4m * W4m), dtype=torch.float32)
        v2_m = torch.zeros((2, H4m * W4m), dtype=torch.float32)
        v2_m[0] = 10.0
        # Put a non-matching velocity on last 20 pixels to exercise P.q fallback branch too
        v2_m[0, -20:] = 25.0

        got_m = ops.owner_rel(Pm, q_m, v1_m, v2_m, grid_m)

        # Independent un-clamped reference formula for exact mult-4 indices
        c_ref = (q_m // W4m // 4) * grid_m.WC + (q_m % W4m) // 4
        M_ref = Pm.a.reshape(Pm.n, 2, -1)[:, :, c_ref]
        d1 = (M_ref - v1_m).norm(dim=1)
        d2 = (M_ref - v2_m).norm(dim=1)
        ni, mi = d1.argmin(0), d2.argmin(0)
        ok = (d1.gather(0, ni[None])[0] < 2.5 + 0.05 * v1_m.norm(dim=0)) & (
            d2.gather(0, mi[None])[0] < 2.5 + 0.05 * v2_m.norm(dim=0)
        ) & (ni != mi)
        ref_m = torch.where(ok, Pm.D.reshape(Pm.n * Pm.n, -1)[ni * Pm.n + mi, c_ref], torch.nan)
        wq = Pm.wa.reshape(2, -1)[:, c_ref]
        w1 = (v1_m - wq).norm(dim=0) < 3.0 + 0.05 * wq.norm(dim=0)
        w2 = (v2_m - wq).norm(dim=0) < 3.0 + 0.05 * wq.norm(dim=0)
        qq = Pm.q.reshape(-1)[c_ref]
        ref_m = torch.where(torch.isnan(ref_m) & (w1 ^ w2), torch.where(w2, qq, -qq), ref_m)

        self.assertTrue(torch.equal(torch.isnan(got_m), torch.isnan(ref_m)))
        fin_m = torch.isfinite(ref_m)
        self.assertTrue(torch.equal(got_m[fin_m], ref_m[fin_m]), "Mult-4 parity lost ULP!")


# ==============================================================================
# Item 9: M-05 (`ops.py:155-170` empty-mask `ops.fill` guards) — MUST FAIL RED
# ==============================================================================
class Test09_M05_OpsFillEmptyAndNaNGuards(unittest.TestCase):
    def test_m05_ops_fill_empty_mask_least_zero_and_masked_nan_isolation(self):
        """M-05: `ops.fill` must return finite zeros on all-zero `w` (even with NaN/Inf in `v` or
        `least=0.0`), isolate NaN/Inf where `w==0` with 0.0 max abs diff, and match finite parity 0.0 ULP."""
        H, W = 16, 20

        # 1. All-zero mask w with NaN and +/-Inf in v
        w_zero = torch.zeros((H, W), dtype=torch.float32)
        v_nan = torch.zeros((2, H, W), dtype=torch.float32)
        v_nan[0, 3, 5] = float("nan")
        v_nan[1, 7, 11] = float("inf")
        v_nan[0, 12, 15] = float("-inf")
        out_z1 = ops.fill(v_nan, w_zero, 1.0)
        self.assertTrue(bool(torch.isfinite(out_z1).all()), "M-05: all-zero mask with NaN/Inf leaked non-finite!")
        self.assertTrue(torch.equal(out_z1, torch.zeros_like(v_nan)))

        # 2. All-zero mask w with least=0.0 (no 0/0 = NaN!)
        v_fin = torch.full((2, H, W), 5.0, dtype=torch.float32)
        out_z2 = ops.fill(v_fin, w_zero, 0.0)
        self.assertTrue(bool(torch.isfinite(out_z2).all()), "M-05: all-zero mask with least=0.0 produced NaN!")
        self.assertTrue(torch.equal(out_z2, torch.zeros_like(v_fin)))

        # 3. Partial valid mask w where v has NaN/Inf strictly where w == 0
        yy, xx = torch.meshgrid(torch.arange(H, dtype=torch.float32), torch.arange(W, dtype=torch.float32), indexing="ij")
        v_clean = torch.stack([2.0 + 0.5 * xx, -1.0 + 0.25 * yy], dim=0)
        w_part = torch.zeros((H, W), dtype=torch.float32)
        w_part[4:12, 5:15] = 1.0
        v_poison = v_clean.clone()
        v_poison[0, 0, 0] = float("nan")
        v_poison[1, 15, 19] = float("inf")
        v_poison[0, 2, 10] = float("-inf")

        out_clean = ops.fill(v_clean, w_part, 1e-3)
        out_poison = ops.fill(v_poison, w_part, 1e-3)
        self.assertTrue(bool(torch.isfinite(out_poison).all()), "M-05: NaN/Inf where w==0 bled into fill output!")
        self.assertEqual(
            float((out_poison - out_clean).abs().max()),
            0.0,
            "M-05: Masked NaN/Inf perturbed valid fill result!",
        )

        # 4. Negative control / parity: normal finite v & positive w -> 0.0 ULP exact match vs clean reference pyramid
        w_pos = torch.where((xx + yy) > 8, torch.ones((H, W)), torch.full((H, W), 0.25))
        got_norm = ops.fill(v_clean, w_pos, 0.05)

        L_ref = [((v_clean * w_pos)[None], w_pos[None, None])]
        while min(L_ref[-1][1].shape[-2:]) > 4:
            L_ref.append(
                tuple(
                    Fn.avg_pool2d(Fn.pad(q, (0, q.shape[-1] % 2, 0, q.shape[-2] % 2)), 2) * 4
                    for q in L_ref[-1]
                )
            )
        f_ref = L_ref[-1][0] / L_ref[-1][1].clamp(min=1e-3)
        for a_r, n_r in L_ref[::-1][1:]:
            f_ref = Fn.interpolate(f_ref, size=n_r.shape[-2:], mode="bilinear", align_corners=False)
            f_ref = (a_r + f_ref * 0.05) / (n_r + 0.05)
        self.assertTrue(torch.equal(got_norm, f_ref[0]), "M-05: finite fill parity drifted from 0.0 ULP!")


# ==============================================================================
# Item 10: M-06 (`cache.py:213-364` opt2_bar scene-frame fingerprint) — MUST FAIL RED
# ==============================================================================
class _OwnedSyntheticSource(datasets.SyntheticSource):
    """SyntheticSource returning lightweight dummy owner maps on specified frames."""

    def __init__(self, frames_yu, owner_frames=(), source_id="syn_m06"):
        super().__init__(frames_yu, source_id=source_id)
        self._om_frames = set(owner_frames)
        self._dummy_om = {"s": 8.0, "n": 1}

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return self._dummy_om if (not opt4_active and i in self._om_frames) else None


class Test10_M06_CacheOpt2SceneFingerprint(unittest.TestCase):
    def _make_bar_scene_pair(self, n_frames: int, H: int = 24, W: int = 32, bar_h4: int = 8):
        frames_a: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for idx in range(n_frames):
            Y, UV = _make_textured_yu(H, W, base_y=440.0, amp_y=90.0, shift_x4=float(idx) * 2.0)
            Y[:bar_h4, :] = 64.0
            UV[:, : bar_h4 // 2, :] = 512.0
            frames_a.append((Y, UV))
        frames_b = [(Y.clone(), UV.clone()) for Y, UV in frames_a]
        # Mutate ONLY frame 0 top 8 rows from black bar (64) to bright (800)
        frames_b[0][0][:bar_h4, :] = 800.0
        return frames_a, frames_b

    def test_m06_fingerprint_invalidates_stage7_only_when_opt2_scene_frame_changes(self):
        """M-06: With `opt2_black_bar=True`, changing frame 0 (outside `[pair_k-2..pair_k+2]`) MUST
        invalidate Stage 7 (`fps_a[7] != fps_b[7]`) while preserving Stages 1..6 (`fps_a[1..6] == fps_b[1..6]`).
        Negative controls: `opt2_black_bar=False` keeps `fps_a[7] == fps_b[7]`, AND real `opt2_bar.detect_scene_bar`
        proves frame 0 genuinely changes the detected `bar_box4`."""
        reg = load_registry()
        _, sw_l12 = reg.resolve_preset("L12")
        sw_opt2 = {**sw_l12, "opt2_black_bar": True}

        # Case A (exact 8-frame lo=0..hi=7, pair_k=5 with stored owner maps on [3..7] so Stage 3 doesn't transitively read frame 0)
        fa8, fb8 = self._make_bar_scene_pair(8, H=24, W=32, bar_h4=8)
        src_a = _OwnedSyntheticSource(fa8, owner_frames=(3, 4, 5, 6, 7), source_id="syn_m06_same")
        src_b = _OwnedSyntheticSource(fb8, owner_frames=(3, 4, 5, 6, 7), source_id="syn_m06_same")

        # Real seam proof that frame 0 actually changes Stage 7's opt2_bar result!
        opt2_mod = ext_modules.load_opt2()
        _, _, box_a = opt2_mod.detect_scene_bar(src_a, src_a.frame(5)[:2], {"opt2": 1, "opt2_scale": 1.0})
        _, _, box_b = opt2_mod.detect_scene_bar(src_b, src_b.frame(5)[:2], {"opt2": 1, "opt2_scale": 1.0})
        self.assertEqual(box_a[1], 8, f"Expected top 8-px bar on src_a, got {box_a}")
        self.assertEqual(box_b[1], 0, f"Expected NO top bar on src_b after bright frame 0, got {box_b}")

        # Primary assertion (FAILS RED pre-fix!):
        fps_a = dj_cache.fingerprint_source_inputs(src_a, 5, 1, sw_opt2)
        fps_b = dj_cache.fingerprint_source_inputs(src_b, 5, 1, sw_opt2)
        for st_i in range(1, 7):
            self.assertEqual(fps_a[st_i], fps_b[st_i], f"M-06: Stage {st_i} must stay identical!")
        self.assertNotEqual(
            fps_a[7],
            fps_b[7],
            "M-06: Stage 7 fingerprint failed to invalidate when opt2 scene frame 0 changed!",
        )

        # Negative control: with opt2_black_bar=False (L12), Stage 7 MUST NOT spuriously invalidate!
        fps_a_off = dj_cache.fingerprint_source_inputs(src_a, 5, 1, sw_l12)
        fps_b_off = dj_cache.fingerprint_source_inputs(src_b, 5, 1, sw_l12)
        for st_i in range(1, 8):
            self.assertEqual(fps_a_off[st_i], fps_b_off[st_i], f"L12 Stage {st_i} spuriously changed!")

        # Case B: Plain SyntheticSource (no stored owner maps) with 10 frames (lo=0..hi=9, pair_k=7 -> frame 0 outside [2..9])
        fa10, fb10 = self._make_bar_scene_pair(10, H=24, W=32, bar_h4=8)
        plain_a = datasets.SyntheticSource(fa10, source_id="syn_m06_plain")
        plain_b = datasets.SyntheticSource(fb10, source_id="syn_m06_plain")
        pf_a = dj_cache.fingerprint_source_inputs(plain_a, 7, 1, sw_opt2)
        pf_b = dj_cache.fingerprint_source_inputs(plain_b, 7, 1, sw_opt2)
        for st_i in range(1, 7):
            self.assertEqual(pf_a[st_i], pf_b[st_i])
        self.assertNotEqual(pf_a[7], pf_b[7], "M-06: Plain SyntheticSource Stage 7 failed to invalidate!")
        pf_a_off = dj_cache.fingerprint_source_inputs(plain_a, 7, 1, sw_l12)
        pf_b_off = dj_cache.fingerprint_source_inputs(plain_b, 7, 1, sw_l12)
        self.assertEqual(pf_a_off[7], pf_b_off[7])


# ==============================================================================
# Item 11: M-07 / M-08 (`ext_modules.py` sys.modules cleanup) — MUST FAIL RED
# ==============================================================================
class Test11_M07_M08_ExtModulesCleanupOnFailure(unittest.TestCase):
    def test_m07_load_file_module_cleans_sys_modules_on_exec_failure(self):
        """M-07: `_load_file_module` must pop partial module from `sys.modules` when `exec_module` fails."""
        key_bad = "_rt_test_m07_fail"
        key_ok = "_rt_test_m07_ok"
        with tempfile.TemporaryDirectory() as tmpdir:
            bad_py = os.path.join(tmpdir, "bad_m07.py")
            ok_py = os.path.join(tmpdir, "ok_m07.py")
            with open(bad_py, "w", encoding="utf-8") as fh:
                fh.write('X = 1\nraise RuntimeError("injected_m07_boom")\n')
            with open(ok_py, "w", encoding="utf-8") as fh:
                fh.write("X = 42\n")

            try:
                sys.modules.pop(key_bad, None)
                ext_modules._LOADED.pop(key_bad, None)
                with self.assertRaisesRegex(RuntimeError, "injected_m07_boom"):
                    ext_modules._load_file_module(key_bad, bad_py)

                self.assertFalse(
                    key_bad in sys.modules,
                    f"M-07: Partial module {key_bad!r} leaked into sys.modules after exec_module failure!",
                )
                self.assertFalse(key_bad in ext_modules._LOADED)

                # Positive control: valid module loads and registers cleanly
                mod_ok = ext_modules._load_file_module(key_ok, ok_py)
                self.assertEqual(mod_ok.X, 42)
                self.assertIn(key_ok, sys.modules)
                self.assertIn(key_ok, ext_modules._LOADED)
            finally:
                sys.modules.pop(key_bad, None)
                ext_modules._LOADED.pop(key_bad, None)
                sys.modules.pop(key_ok, None)
                ext_modules._LOADED.pop(key_ok, None)

    def test_m08_load_frozen_plain_bundle_cleans_all_submodules_on_wall_failure(self):
        """M-08: `_load_frozen_plain_bundle(24, 32, cpu)` must clean ALL `dj_fp_24_32_cpu_*`
        entries from `sys.modules` (and not populate `_FP_BUNDLE_CACHE`) if `wall.py` fails."""
        H, W = 24, 32
        cache_key = (H, W, "cpu")
        tag_prefix = f"dj_fp_{H}_{W}_cpu_"
        orig_dir = ext_modules.FROZEN_PLAIN_DIR
        saved_bundle = ext_modules._FP_BUNDLE_CACHE.pop(cache_key, None)
        saved_mods = {k: sys.modules.pop(k) for k in list(sys.modules) if k.startswith(tag_prefix)}

        with tempfile.TemporaryDirectory() as tmpdir:
            for fn in ("field.py", "cam.py", "plain.py"):
                shutil.copy2(os.path.join(orig_dir, fn), os.path.join(tmpdir, fn))
            with open(os.path.join(tmpdir, "wall.py"), "w", encoding="utf-8") as fh:
                fh.write('PARTIAL_WALL = 1\nraise RuntimeError("injected_m08_boom")\n')

            try:
                ext_modules.FROZEN_PLAIN_DIR = tmpdir
                with self.assertRaisesRegex(RuntimeError, "injected_m08_boom"):
                    ext_modules._load_frozen_plain_bundle(H, W, CPU)

                leaked = [k for k in sys.modules if k.startswith(tag_prefix)]
                self.assertEqual(
                    leaked,
                    [],
                    f"M-08: Partial frozen_plain submodules leaked into sys.modules: {leaked}",
                )
                self.assertNotIn(cache_key, ext_modules._FP_BUNDLE_CACHE)
            finally:
                ext_modules.FROZEN_PLAIN_DIR = orig_dir
                ext_modules._FP_BUNDLE_CACHE.pop(cache_key, None)
                for k in list(sys.modules):
                    if k.startswith(tag_prefix):
                        sys.modules.pop(k, None)
                if saved_bundle is not None:
                    ext_modules._FP_BUNDLE_CACHE[cache_key] = saved_bundle
                sys.modules.update(saved_mods)


# ==============================================================================
# Item 12: M-11 (`ext_modules.py` & `cache.py` canonical opt6b path) — MUST FAIL RED
# ==============================================================================
class Test12_M11_Opt6bRefereeCanonicalPath(unittest.TestCase):
    def _populate_min_code_root(self, dst_root: str) -> None:
        os.makedirs(os.path.join(dst_root, "stations"), exist_ok=True)
        rels = list(dj_cache.SHARED_CODE_FILES)
        for st_files in dj_cache.STATION_CODE_FILES.values():
            rels.extend(st_files)
        rels.extend([
            os.path.join("stations", "opt6b_hook.py"),
            os.path.join("stations", "opt6b_referee.py"),
        ])
        for rel in set(rels):
            src = os.path.join(DJ_BASE_ROOT, rel)
            dst = os.path.join(dst_root, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(src, dst)

    def test_m11_ext_modules_and_stage_cache_point_to_stations_opt6b_referee(self):
        """M-11: `opt6b_module_path()` and `load_opt6b()` MUST point to `stations/opt6b_referee.py`
        (NEVER `setL_v5c/opt6b_pieces.py`), and `StageCache(code_root=tmp_code)` hashes
        `tmp_code/stations/opt6b_referee.py` (failing loudly if deleted, while NOT needing `opt6b_pieces.py`)."""
        expected_path = os.path.normcase(os.path.abspath(OPT6B_REFEREE_PATH))
        actual_path = os.path.normcase(os.path.abspath(ext_modules.opt6b_module_path()))
        self.assertEqual(
            actual_path,
            expected_path,
            f"M-11: opt6b_module_path() points to {ext_modules.opt6b_module_path()!r} instead of stations/opt6b_referee.py!",
        )

        mod_6b = ext_modules.load_opt6b(24, 32, CPU)
        mod_file = os.path.normcase(os.path.abspath(getattr(mod_6b, "__file__", "")))
        self.assertEqual(
            mod_file,
            expected_path,
            f"M-11: load_opt6b().__file__ points to {getattr(mod_6b, '__file__', None)!r} instead of stations/opt6b_referee.py!",
        )

        reg = load_registry()
        _, sw_l12 = reg.resolve_preset("L12")
        sw_6b = {**sw_l12, "opt6b_piece_checks": True}

        with tempfile.TemporaryDirectory() as tmp_code, tempfile.TemporaryDirectory() as tmp_setl:
            self._populate_min_code_root(tmp_code)
            # Negative control against hidden dependency on setL_v5c/opt6b_pieces.py:
            # Copy ONLY opt1_checks.py into tmp_setl (NO opt6b_pieces.py!).
            shutil.copy2(
                os.path.join(ext_modules.SETL_V5C_DIR, "opt1_checks.py"),
                os.path.join(tmp_setl, "opt1_checks.py"),
            )
            orig_setl = ext_modules.SETL_V5C_DIR
            try:
                ext_modules.SETL_V5C_DIR = tmp_setl
                sc = dj_cache.StageCache(reg, cache_dir=None, enable_disk=False, code_root=tmp_code)
                h1 = sc.code_hash_up_to_station(3, sw_6b)

                # Mutating tmp_code/stations/opt6b_referee.py changes the hash
                ref_copy = os.path.join(tmp_code, "stations", "opt6b_referee.py")
                with open(ref_copy, "a", encoding="utf-8") as fh:
                    fh.write("\n# m11_probe_change\n")
                h2 = sc.code_hash_up_to_station(3, sw_6b)
                self.assertNotEqual(h1, h2, "M-11: StageCache did not hash stations/opt6b_referee.py!")

                # Deleting tmp_code/stations/opt6b_referee.py raises FileNotFoundError even if setL_v5c/opt6b_pieces.py exists
                ext_modules.SETL_V5C_DIR = orig_setl
                os.remove(ref_copy)
                with self.assertRaises(FileNotFoundError):
                    sc.code_hash_up_to_station(3, sw_6b)
            finally:
                ext_modules.SETL_V5C_DIR = orig_setl


# ==============================================================================
# Item 13: M-17 (`stations/station3_things_order.py:282-292` empty bb) — MUST FAIL RED
# ==============================================================================
class _StoredOwnerSource(datasets.SyntheticSource):
    """SyntheticSource with explicit per-frame stored owner maps for Station 3 testing."""

    def __init__(self, frames_yu, owner_maps, camera_pairs=None, source_id="syn_m17"):
        super().__init__(frames_yu, camera_pairs=camera_pairs, source_id=source_id)
        self._owner_maps = owner_maps

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0):
        return None if opt4_active else self._owner_maps.get(i)


class Test13_M17_Station3EmptyBbGuard(unittest.TestCase):
    def _build_m17_owner_map(self, H: int, W: int, *, trigger_empty_bb: bool) -> Dict[str, Any]:
        """Build a valid stored owner map hitting `m.mean() > 0.6` and `len(L_m) == 2`.

        When `trigger_empty_bb=True`:
          - Region 0 (right 10 cell cols = 120 cells, larger -> fitted FIRST as L_m[0] = (0, 0)):
            Alternates `va = (+10, 0)` on `y % 4 in (0, 1)` and `va = (-10, 0)` on `y % 4 in (2, 3)`
            with `trust = 2.0 > calm_tr = 1.0`, so `owner_join` keeps them separate (`20 > tol = 6.3`)
            while 4x4 cell average `c4(va) == (0, 0)` fits clean stiff model `f1 = (0, 0)`!
            Then `||f1 - va|| == 10.0 >= 4.0` everywhere -> `int(bb.sum()) == 0`!
          - Region 1 (left 6 cell cols = 72 cells -> fitted SECOND as L_m[1] = (+20, 0)):
            Constant `va = (+20, 0)`, `trust = 2.0`, so `||f1 - va|| == 20.0 >= 4.0`.
          - Initial wall `wa = (0, 50)` differs from every pixel (`d >= 50 > T`), so `m.mean() == 1.0 > 0.6`!
        When `trigger_empty_bb=False` (positive control):
          - Region 0 has coherent constant `va = (0, 0)` -> `int(bb.sum()) > 0` and normal `stiff_solve` succeeds.
        """
        HC, WC = H // 4, W // 4
        split_x = (WC * 3 // 8) * 4  # 6 cell cols left (72 cells), 10 cell cols right (120 cells)
        yy, xx = torch.meshgrid(torch.arange(H), torch.arange(W), indexing="ij")

        va = torch.zeros((2, H, W), dtype=torch.float32)
        left = xx < split_x
        right = ~left
        va[0, left] = 20.0
        if trigger_empty_bb:
            va[0, right & ((yy % 4) < 2)] = 10.0
            va[0, right & ((yy % 4) >= 2)] = -10.0
        else:
            va[0, right] = 0.0
        vb = -va.clone()

        trust = torch.full((H, W), 2.0, dtype=torch.float32)
        ej = torch.full((H, W), 1.0, dtype=torch.float32)
        ek = torch.full((H, W), 1.0, dtype=torch.float32)
        S4 = ops.u2(torch.arange(H * W, dtype=torch.long).reshape(H, W))

        a_c = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
        a_c[0, 0] = 0.0
        a_c[1, 0] = 20.0
        b_c = -a_c.clone()
        D_c = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
        q_c = torch.ones((HC, WC), dtype=torch.float32)
        wa_c = torch.zeros((2, HC, WC), dtype=torch.float32)
        wa_c[1] = 50.0  # Far from both (0, 0) and (20, 0) -> m.mean() = 1.0 > 0.6
        wb_c = -wa_c.clone()

        return dict(
            va=va.half(),
            vb=vb.half(),
            trust=trust.half(),
            S4=S4.int(),
            D=D_c.half(),
            a=a_c,
            b=b_c,
            n=2,
            bad4=None,
            ej=ej.half(),
            ek=ek.half(),
            s=8.0,
            q=q_c,
            wa=wa_c,
            wb=wb_c,
        )

    def _run_m17_case(self, *, trigger_empty_bb: bool):
        H, W = 48, 64
        HC, WC = H // 4, W // 4
        frames = [_make_textured_yu(H, W, base_y=360.0 + 10.0 * t, shift_x4=0.0) for t in range(4)]

        # Target frame k=1 gets the M-17 owner map; neighbours get benign static maps
        om_target = self._build_m17_owner_map(H, W, trigger_empty_bb=trigger_empty_bb)
        om_benign = self._build_m17_owner_map(H, W, trigger_empty_bb=False)
        om_benign["va"] = torch.zeros((2, H, W), dtype=torch.float16)
        om_benign["vb"] = torch.zeros((2, H, W), dtype=torch.float16)
        om_benign["wa"] = torch.zeros((2, HC, WC), dtype=torch.float32)
        om_benign["wb"] = torch.zeros((2, HC, WC), dtype=torch.float32)

        owner_maps = {0: om_benign, 1: om_target, 2: om_benign, 3: om_benign}

        # Supply wall motion (0, 50) for frame 1 via camera_pair so Station 2 passes it cleanly
        cam_high = torch.zeros((2, HC, WC), dtype=torch.float32)
        cam_high[1] = 50.0
        cam_zero = torch.zeros((2, HC, WC), dtype=torch.float32)
        cam_pairs = {
            0: (cam_zero, -cam_high),
            1: (cam_high, cam_zero),
            2: (cam_zero, cam_zero),
        }
        src = _StoredOwnerSource(frames, owner_maps, camera_pairs=cam_pairs, source_id=f"m17_{trigger_empty_bb}")

        reg = load_registry()
        _, sw = reg.resolve_preset("L12")
        time_out, eff_src = run_station1_time(src, 1, 0.4, sw)
        motion_in = run_station2_motion_in(eff_src, time_out, sw, CPU)

        # Explicitly verify branch preconditions (m.mean() > 0.6, len(L_m) == 2, int(bb.sum()) == 0 vs > 0)
        grid = ops.get_grid(H, W, CPU)
        P_chk = ops.owner_from_stored(om_target, CPU)
        va_chk, _ = ops.owner_join(P_chk, grid)
        wa_chk = Fn.interpolate(cam_high[None], scale_factor=4, mode="bilinear", align_corners=False)[0]
        wb_chk = -wa_chk
        d_chk = torch.minimum((P_chk.va - wa_chk).norm(dim=0), (P_chk.vb - wb_chk).norm(dim=0))
        T_chk = ops.PLAIN_D0["tol"] + 0.03 * wa_chk.norm(dim=0)
        m_chk = ((d_chk > T_chk) & (ops.u4(P_chk.q) > 0)).float()
        self.assertGreater(float(m_chk.mean()), ops.PLAIN_D0["most"], "Precondition failed: m.mean() <= 0.6!")
        c4 = lambda q: Fn.avg_pool2d(q[None], 4)[0]
        tr_chk = P_chk.trust.float()
        e_chk = torch.nan_to_num(torch.fmin(P_chk.ej.float(), P_chk.ek.float()), nan=0.0) / float(P_chk.s)
        w_m = c4(((tr_chk > 0.7) * (e_chk < 1.5)).float()[None])[0]
        L_m = ops.stiff_models(c4(va_chk), w_m * (w_m > 0.7) * (c4((d_chk > T_chk).float()[None])[0] > 0.5), H, W, 2, 3.0)
        self.assertEqual(len(L_m), 2, f"Precondition failed: expected len(L_m)==2, got {len(L_m)}")
        f1, f2 = [ops.stiff_at(c, grid.X, grid.Y, H, W) for c in L_m]
        r1, r2 = (f1 - va_chk).norm(dim=0), (f2 - va_chk).norm(dim=0)
        q0 = torch.arange(H * W)
        D_ = torch.nan_to_num(ops.owner_rel(P_chk, q0, f1.reshape(2, -1), f2.reshape(2, -1), grid), nan=0.0).reshape(H, W)
        D_val = float((D_ * (ops.mx((r1 < 3) & (r1 < r2), 8) & ops.mx((r2 < 3) & (r2 < r1), 8))).sum())
        n_bg = 1 if D_val > 0 else 0
        bb_chk = (((f1, f2)[n_bg] - va_chk).norm(dim=0) < 4) & (tr_chk > 0.5)
        if trigger_empty_bb:
            self.assertEqual(int(bb_chk.sum()), 0, f"Precondition failed: bb was NOT empty (sum={int(bb_chk.sum())})!")
        else:
            self.assertGreater(int(bb_chk.sum()), 100, "Positive control precondition failed: bb was too small!")

        return run_station3_things_order(eff_src, time_out, motion_in, sw, CPU)

    def test_m17_round0_cut_empty_bb_avoids_linalg_error_and_logs_fallback(self):
        """M-17: Empty `bb` inside `_round0_cut` (`len(L_m)==2`) MUST NOT raise `LinAlgError`,
        must produce finite `wa, wb` with `wb == -wa`, and must record fallback visibly in `P_cut.low`.
        Positive control with non-empty `bb` executes normal `stiff_solve` cleanly."""
        # Positive control first: non-empty bb succeeds cleanly on unmodified AND fixed code
        out_pos = self._run_m17_case(trigger_empty_bb=False)
        cut_pos = out_pos.cuts_final[1]
        self.assertTrue(bool(torch.isfinite(cut_pos.wa).all()))
        self.assertTrue(bool(torch.isfinite(cut_pos.wb).all()))
        self.assertIn("background = other motion", cut_pos.low)
        self.assertNotIn("empty_bb", cut_pos.low.lower())

        # Primary M-17 test: empty bb (FAILS RED pre-fix with torch._C._LinAlgError!)
        out_empty = self._run_m17_case(trigger_empty_bb=True)
        cut_empty = out_empty.cuts_final[1]
        self.assertTrue(bool(torch.isfinite(cut_empty.wa).all()), "M-17: wa has non-finite values!")
        self.assertTrue(bool(torch.isfinite(cut_empty.wb).all()), "M-17: wb has non-finite values!")
        self.assertTrue(
            torch.allclose(cut_empty.wb, -cut_empty.wa, atol=1e-5),
            "M-17: empty bb fallback must set wb = -wa!",
        )
        low_l = cut_empty.low.lower()
        self.assertTrue(
            any(tok in low_l for tok in ("empty_bb", "empty bb", "fallback", "no_bb", "wb=-wa", "wb = -wa")),
            f"M-17: empty bb fallback not recorded visibly in P_cut.low: {cut_empty.low!r}",
        )


# ==============================================================================
# Item 14: M-21 (`fg_id_mismatch_<side>` in Station 2 & Pipeline) — MUST FAIL RED
# ==============================================================================
class _RepairedTestSource(datasets.SyntheticSource):
    """Compact SyntheticSource carrying stored thing labels & repaired pair dicts."""

    def __init__(self, frames_yu, raw_pairs, cam_pairs, thing_labels, repaired_pairs, source_id="syn_m21"):
        super().__init__(frames_yu, raw_pairs=raw_pairs, camera_pairs=cam_pairs, source_id=source_id)
        self._tl = thing_labels
        self._rep = repaired_pairs

    def stored_thing_labels(self, i: int):
        t = self._tl.get(i)
        return None if t is None else t.clone()

    def stored_repaired_motion(self, k: int):
        return self._rep.get(k)


class Test14_M21_FgIdMismatchEndToEnd(unittest.TestCase):
    def _build_repaired_source(self, *, mismatch_a_id: bool) -> _RepairedTestSource:
        H, W = 24, 32
        HC, WC = H // 4, W // 4
        vx_fg = 2.0

        frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
        thing_labels: Dict[int, torch.Tensor] = {}
        bg_Y, bg_UV = _make_textured_yu(H, W, base_y=210.0, amp_y=45.0)
        for t in range(4):
            x0 = 8 + int(round(t * vx_fg))
            fg_m = torch.zeros((H, W), dtype=torch.bool)
            fg_m[6:18, x0 : x0 + 10] = True
            fg_Y, fg_UV = _make_textured_yu(
                H, W, base_y=760.0, amp_y=55.0, base_u=380.0, base_v=660.0, shift_x4=2.0 * vx_fg * t
            )
            Y = torch.where(ops.u2(fg_m), fg_Y, bg_Y)
            UV = torch.where(fg_m[None], fg_UV, bg_UV)
            frames.append((Y, UV))
            thing_labels[t] = torch.where(fg_m, torch.ones((H, W), dtype=torch.long), torch.zeros((H, W), dtype=torch.long))

        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        cam_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        rep_pairs: Dict[int, Dict[str, Any]] = {}
        for k in range(3):
            cf = Fn.avg_pool2d((thing_labels[k] == 1).float()[None, None], 4)[0, 0] > 0.25
            cg = Fn.avg_pool2d((thing_labels[k + 1] == 1).float()[None, None], 4)[0, 0] > 0.25
            F = torch.zeros((3, HC, WC), dtype=torch.float32)
            G = torch.zeros((3, HC, WC), dtype=torch.float32)
            F[0, cf] = vx_fg
            G[0, cg] = -vx_fg
            F[2] = 2.0
            G[2] = 2.0
            raw_pairs[k] = (F, G)
            cam_pairs[k] = (torch.zeros((2, HC, WC)), torch.zeros((2, HC, WC)))

            a_v = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
            a_v[1, 0] = vx_fg
            b_v = torch.zeros((2, 2, HC, WC), dtype=torch.float32)
            b_v[1, 0] = -vx_fg

            a_thing = torch.zeros((2, HC, WC), dtype=torch.long)
            a_thing[1] = 2 if mismatch_a_id else 1  # Mismatched ID=2 vs true thing_labels=1!
            b_thing = torch.zeros((2, HC, WC), dtype=torch.long)
            b_thing[1] = 1

            mark_ok = torch.ones((2, HC, WC), dtype=torch.long)
            rep_pairs[k] = {
                "a_v": a_v,
                "a_thing": a_thing,
                "a_mark": mark_ok,
                "b_v": b_v,
                "b_thing": b_thing,
                "b_mark": mark_ok,
            }

        return _RepairedTestSource(
            frames, raw_pairs, cam_pairs, thing_labels, rep_pairs, source_id=f"m21_mis_{mismatch_a_id}"
        )

    def test_m21_fg_id_mismatch_loud_in_station2_and_pipeline_final_diagnostics(self):
        """M-21: Mismatched `a_thing=2` vs `thing_labels=1` MUST emit `fg_id_mismatch_a=0.000` in
        `motion_in.repaired_status` AND surface end-to-end in `FinalOutput.diagnostics['repaired_status']`.
        Matching negative control (`a_thing=1`) emits NO mismatch tag."""
        reg = load_registry()
        _, sw = reg.resolve_preset("L12")
        sw_rep = {**sw, "motion_source": "repaired"}

        src_bad = self._build_repaired_source(mismatch_a_id=True)
        src_good = self._build_repaired_source(mismatch_a_id=False)

        # 1. Station 2 direct verification (both mismatch and matching negative control)
        t_bad, eff_bad = run_station1_time(src_bad, 1, 0.4, sw_rep)
        m_bad = run_station2_motion_in(eff_bad, t_bad, sw_rep, CPU)
        self.assertIn("fg_id_mismatch_a=0.000", m_bad.repaired_status)

        t_good, eff_good = run_station1_time(src_good, 1, 0.4, sw_rep)
        m_good = run_station2_motion_in(eff_good, t_good, sw_rep, CPU)
        self.assertNotIn("fg_id_mismatch_", m_good.repaired_status)

        # 2. Full DejudderPipeline end-to-end (FAILS RED pre-fix via H-11!)
        pipe = DejudderPipeline(registry=reg, cache=None, device=CPU)
        fin_bad = pipe.run(src_bad, 1, 0.4, preset="L12", overrides={"motion_source": "repaired"})
        self.assertIn(
            "repaired_status",
            fin_bad.diagnostics,
            "M-21/H-11: repaired_status missing from pipeline FinalOutput.diagnostics!",
        )
        self.assertIn("fg_id_mismatch_a=0.000", fin_bad.diagnostics["repaired_status"])

        fin_good = pipe.run(src_good, 1, 0.4, preset="L12", overrides={"motion_source": "repaired"})
        self.assertIn("repaired_status", fin_good.diagnostics)
        self.assertNotIn("fg_id_mismatch_", fin_good.diagnostics["repaired_status"])


# ==============================================================================
# Item 15: M-22 (`stations/opt5_rim.py` `share=1, grow=0`) — PASSING PROOF + NEG CONTROL
# ==============================================================================
class Test15_M22_Opt5Share1Grow0Subcases(unittest.TestCase):
    def test_m22_opt5_rim_share1_grow0_dark_skirt_thin_strand_and_unknown_bg_with_prefix_neg_control(self):
        """M-22: Verify `stations/opt5_rim.py` with `share=1, grow=0` (and compare `grow=1` and `share=0, grow=0`)
        on: (a) dark body + mis-cut bright-rail rim skirt (0.0 overshoot in Luma & Chroma; pre-fix `setL_v5c/opt5_rim.py`
        reproduces huge overshoot on exact same input!), (b) standalone high-contrast 2-half-px thin strand (retained),
        and (c) `kn=False` unknown old background (finite, no explosion)."""
        opt5_fixed = ext_modules.load_opt5()
        opt5_prefix = _load_module_readonly("_rt_m22_prefix_opt5_rim", PREFIX_OPT5_PATH)

        # --- Subcase (a): Dark body with mis-cut bright-rail rim skirt (P == W_old on skirt, bg_new darker) ---
        def _make_skirt_case(share: int, grow: int) -> Tuple[Dict[str, Any], torch.Tensor]:
            d = _make_opt5_synthetic_patch(
                H_h=32,
                W_h=48,
                bg_old_y=880.0,
                bg_old_uv=(512.0, 512.0),
                bg_new_y=468.0,
                bg_new_uv=(512.0, 512.0),
                fg_y=280.0,
                fg_uv=(480.0, 520.0),
                mv_x=30.0,
                sc=10.0,
                share=share,
                grow=grow,
            )
            # True dark body: half-res rows [16..28), cols [10..38) -> 4K rows [32..56), cols [20..76)
            body_h = torch.zeros((32, 48), dtype=torch.bool)
            body_h[16:28, 10:38] = True
            # 1-half-px (2 4K-px) mis-cut bright-rail rim skirt protruding above body on bright old bg (880):
            # row 12 lies within shutter reach (`r_reach_h = 8`) of ins2_h (rows 18..26), >3 half-px outside ins2_h!
            skirt_h = torch.zeros((32, 48), dtype=torch.bool)
            skirt_h[12, 12:36] = True
            d["fg_h"] = body_h | skirt_h
            d["fg4"] = ops.u2(d["fg_h"])
            body4 = ops.u2(body_h)
            # Paint ONLY the true body dark; leave the mis-cut skirt at bright old background W_old = 880!
            d["F_y"][body4] = d["fg_y"]
            d["F_uv"][0, body_h] = d["fg_uv"][0]
            d["F_uv"][1, body_h] = d["fg_uv"][1]
            return d, ops.u2(skirt_h)

        d_s1g0, skirt4 = _make_skirt_case(share=1, grow=0)
        y_fix, c_fix, on_fix, aa_fix, al2_fix = _invoke_opt5(opt5_fixed, d_s1g0)
        for t_out in (y_fix, c_fix, aa_fix, al2_fix):
            self.assertTrue(bool(torch.isfinite(t_out).all()))

        # Convex local envelope between dark thing (280, (480, 520)) and new bg (468, (512, 512)):
        env_y_lo, env_y_hi = 280.0, 468.0
        env_u_lo, env_u_hi = 480.0, 512.0
        env_v_lo, env_v_hi = 512.0, 520.0
        self.assertLessEqual(
            float(y_fix[skirt4].max()),
            env_y_hi + 1e-3,
            f"M-22 share=1,grow=0 luma overshoot on bright skirt: max={float(y_fix[skirt4].max()):.2f} > {env_y_hi}",
        )
        self.assertGreaterEqual(float(y_fix[skirt4].min()), env_y_lo - 1e-3)
        self.assertGreaterEqual(float(c_fix[0].min()), env_u_lo - 1e-3)
        self.assertLessEqual(float(c_fix[0].max()), env_u_hi + 1e-3)
        self.assertGreaterEqual(float(c_fix[1].min()), env_v_lo - 1e-3)
        self.assertLessEqual(float(c_fix[1].max()), env_v_hi + 1e-3)

        # Same-input NEGATIVE CONTROL: pre-fix setL_v5c/opt5_rim.py on the EXACT same `share=1, grow=0` input!
        y_pre, _, _, _, _ = _invoke_opt5(opt5_prefix, d_s1g0)
        overshoot_pre = float(y_pre[skirt4].max()) - env_y_hi
        self.assertGreater(
            overshoot_pre,
            100.0,
            f"Negative control weak: pre-fix setL_v5c/opt5_rim.py overshoot was only {overshoot_pre:.2f} codes!",
        )

        # Comparison against `share=1, grow=1` and `share=0, grow=0`
        for sh_v, gr_v in ((1, 1), (0, 0)):
            d_cmp, sk_cmp = _make_skirt_case(share=sh_v, grow=gr_v)
            y_cmp, c_cmp, _, aa_cmp, al2_cmp = _invoke_opt5(opt5_fixed, d_cmp)
            for t_out in (y_cmp, c_cmp, aa_cmp, al2_cmp):
                self.assertTrue(bool(torch.isfinite(t_out).all()))
            self.assertLessEqual(float(y_cmp[sk_cmp].max()), env_y_hi + 1e-3)
            self.assertGreaterEqual(float(y_cmp[sk_cmp].min()), env_y_lo - 1e-3)

        # --- Subcase (b): Genuine standalone high-contrast thin strand (2 half-px wide, |P - W_old| >> thr_lo) ---
        d_thin = _make_opt5_synthetic_patch(
            H_h=28,
            W_h=44,
            bg_old_y=840.0,
            bg_new_y=700.0,
            fg_y=200.0,
            fg_uv=(450.0, 560.0),
            mv_x=20.0,
            sc=10.0,
            share=1,
            grow=0,
        )
        # Standalone 2-half-px vertical strand (x_h in [21..23), y_h in [4..24)) -> zero 5x5 deep interior!
        d_thin["fg_h"][4:24, 21:23] = True
        d_thin["fg4"] = ops.u2(d_thin["fg_h"])
        d_thin["F_y"][d_thin["fg4"]] = d_thin["fg_y"]
        d_thin["F_uv"][0, d_thin["fg_h"]] = d_thin["fg_uv"][0]
        d_thin["F_uv"][1, d_thin["fg_h"]] = d_thin["fg_uv"][1]

        y_thin, c_thin, on_thin, aa_thin, al2_thin = _invoke_opt5(opt5_fixed, d_thin)
        for t_out in (y_thin, c_thin, aa_thin, al2_thin):
            self.assertTrue(bool(torch.isfinite(t_out).all()))
        core4 = d_thin["fg4"].clone()
        core4[:12, :] = False
        core4[-12:, :] = False
        self.assertTrue(bool(on_thin[core4].all()), "M-22: standalone high-contrast thin strand was dropped!")
        self.assertGreater(float(aa_thin[core4].mean()), 0.50, "M-22: thin strand alpha collapsed!")
        self.assertLess(
            float(y_thin[core4].mean()),
            450.0,
            f"M-22: dark thin strand (200) washed out toward bg_new (700): mean={float(y_thin[core4].mean()):.1f}",
        )

        # --- Subcase (c): `kn=False` unknown old background region with `share=1, grow=0` ---
        d_unk, _ = _make_skirt_case(share=1, grow=0)
        d_unk["kn"][:, :] = False
        y_u, c_u, on_u, aa_u, al2_u = _invoke_opt5(opt5_fixed, d_unk)
        for t_out in (y_u, c_u, aa_u, al2_u):
            self.assertTrue(bool(torch.isfinite(t_out).all()), "M-22: kn=False produced non-finite output!")
        self.assertTrue(torch.equal(on_u, d_unk["fg4"]), "M-22: with kn=False, share=1 must fall back to g4 cleanly!")


# ==============================================================================
# Item 16: L-04 / L-06 / L-07 (`opt6b_referee.py` & `tol_bt`) + L-15 / L-19 (`datasets.py`)
# ==============================================================================
class Test16_L04_L06_L07_L15_L19_RefereeNaN_TolBt_Datasets(unittest.TestCase):
    def test_l04a_opt6b_referee_eval_side_visibility_nan_isolation(self):
        """L-04a: Localized single-pixel NaN in `V_sub` / `I_nb` inside `_eval_side_visibility_and_phot_box`
        must mark the NaN pixel `vis=False` while keeping 100% of surrounding valid pixels (>=95% of box)
        finite in `e_phot` (pre-fix smears NaN across a 15x15+ block via `tol_bt`!)."""
        ref_mod = _load_module_readonly("_rt_l04_opt6b_referee", OPT6B_REFEREE_PATH)

        H, W = 40, 40
        by0, by1, bx0, bx1 = 4, 36, 4, 36
        Y_f, UV_f = _make_textured_yu(H, W, base_y=420.0, amp_y=80.0)
        I_h = ops.half_frame(Y_f, UV_f)
        I_nb = I_h.clone()
        # Localized single-pixel NaN in neighbour frame (lands at box coord (16, 16)) AND in V_sub at (8, 8)
        I_nb[:, by0 + 16, bx0 + 16] = float("nan")

        yy, xx = torch.meshgrid(
            torch.arange(by0, by1, dtype=torch.float32) + 0.5,
            torch.arange(bx0, bx1, dtype=torch.float32) + 0.5,
            indexing="ij",
        )
        C_i = types.SimpleNamespace(I=I_h, sc=8.0, fg=torch.zeros((H, W), dtype=torch.bool))
        C_nb = types.SimpleNamespace(
            fg=torch.zeros((H, W), dtype=torch.bool),
            bar=torch.zeros((H, W), dtype=torch.bool),
        )
        V_sub = torch.zeros((2, by1 - by0, bx1 - bx0), dtype=torch.float32)
        V_sub[0, 8, 8] = float("nan")
        V_full = torch.zeros((2, H, W), dtype=torch.float32)

        e_phot, vis, ins, occ = ref_mod._eval_side_visibility_and_phot_box(
            False, V_sub, V_full, C_i, C_nb, I_nb, None, None, by0, by1, bx0, bx1, xx, yy
        )
        self.assertFalse(bool(vis[8, 8]), "L-04a: NaN V_sub pixel must have vis=False!")
        self.assertFalse(bool(vis[16, 16]), "L-04a: NaN sampled pixel must have vis=False!")
        valid_others = torch.ones((by1 - by0, bx1 - bx0), dtype=torch.bool)
        valid_others[8, 8] = False
        valid_others[16, 16] = False
        finite_frac = float(torch.isfinite(e_phot[valid_others]).float().mean())
        self.assertGreaterEqual(
            finite_frac,
            0.95,
            f"L-04a: Single NaN smeared across box via tol_bt! finite_frac={finite_frac:.3f} (expected >= 0.95)",
        )
        self.assertTrue(
            bool(torch.isfinite(e_phot[valid_others]).all()),
            f"L-04a: Expected 100% of surrounding valid pixels finite, got {finite_frac:.4f}",
        )

    def test_l04b_opt6b_referee_derive_local_thing_spread_nan_isolation(self):
        """L-04b: Single NaN pixel in `P.va` on a non-rigidly bending thing must NOT return NaN or
        silently collapse `r_search` down to `_LB_HALF = 1.5` via `max(1.5, NaN)`."""
        ref_mod = _load_module_readonly("_rt_l04_opt6b_referee", OPT6B_REFEREE_PATH)

        H2, W2 = 24, 32
        yy, xx = torch.meshgrid(
            torch.arange(H2, dtype=torch.float32),
            torch.arange(W2, dtype=torch.float32),
            indexing="ij",
        )
        # Non-rigidly bending foreground thing: P.va varies smoothly from 2.0 to 16.0 around ma=9.0
        # so clean spread is strongly > _LB_HALF (r_clean >= 3.5), while scene ba = -10.0 (far Voronoi basin).
        P_va_clean = torch.zeros((2, H2, W2), dtype=torch.float32)
        P_va_clean[0] = 2.0 + 14.0 * ((xx - 8.0) / 16.0).clamp(0.0, 1.0)
        P_vb_clean = -P_va_clean.clone()
        ma_fit = torch.zeros((2, H2, W2), dtype=torch.float32)
        ma_fit[0] = 9.0
        mb_fit = -ma_fit.clone()

        P_va_nan = P_va_clean.clone()
        P_va_nan[0, 12, 16] = float("nan")

        pm_sub = torch.zeros((H2, W2), dtype=torch.bool)
        pm_sub[8:16, 10:22] = True
        thing_sub = torch.zeros((H2, W2), dtype=torch.bool)
        thing_sub[6:18, 8:24] = True
        ba_sub = torch.zeros((2, H2, W2), dtype=torch.float32)
        ba_sub[0] = -10.0
        bb_sub = -ba_sub.clone()

        def _make_corig(p_va, p_vb):
            return types.SimpleNamespace(
                P=types.SimpleNamespace(va=p_va, vb=p_vb),
                ma=ma_fit,
                mb=mb_fit,
                fg=thing_sub.clone(),
            )

        r_clean = ref_mod._derive_local_thing_spread(
            True, pm_sub, thing_sub, _make_corig(P_va_clean, P_vb_clean), ba_sub, bb_sub, 0, H2, 0, W2, 1.0
        )
        self.assertTrue(math.isfinite(r_clean))
        self.assertGreater(r_clean, 3.5, f"Fixture must have genuine bending spread > 3.5, got {r_clean:.3f}")

        # Single NaN in P.va AND single NaN in P.vb: pre-fix quantile returns NaN and collapses r_nan to 1.5!
        P_vb_nan = P_vb_clean.clone()
        P_vb_nan[0, 12, 16] = float("nan")
        r_nan = ref_mod._derive_local_thing_spread(
            True, pm_sub, thing_sub, _make_corig(P_va_nan, P_vb_nan), ba_sub, bb_sub, 0, H2, 0, W2, 1.0
        )
        self.assertTrue(math.isfinite(r_nan), f"L-04b: _derive_local_thing_spread returned non-finite {r_nan!r}!")
        self.assertAlmostEqual(
            r_nan,
            r_clean,
            delta=0.35,
            msg=f"L-04b: Single NaN collapsed r_search from {r_clean:.3f} to {r_nan:.3f}!",
        )

    def test_l04c_opt6b_referee_local_fill_nan_and_zero_mask_guards(self):
        """L-04c: `_local_fill` must isolate NaN/Inf where `w_sub == 0` and return finite zeros on all-zero `w_sub`."""
        ref_mod = _load_module_readonly("_rt_l04_opt6b_referee", OPT6B_REFEREE_PATH)

        v_c = torch.full((2, 16, 16), 3.5, dtype=torch.float32)
        w_p = torch.zeros((16, 16), dtype=torch.float32)
        w_p[4:12, 4:12] = 1.0
        v_p = v_c.clone()
        v_p[0, 1, 1] = float("nan")
        v_p[1, 14, 14] = float("inf")
        w_z = torch.zeros((16, 16), dtype=torch.float32)

        lf_clean = ref_mod._local_fill(v_c, w_p, least=1e-2)
        lf_poison = ref_mod._local_fill(v_p, w_p, least=1e-2)
        self.assertTrue(bool(torch.isfinite(lf_poison).all()), "L-04c: _local_fill leaked NaN from w==0!")
        self.assertLess(float((lf_poison - lf_clean).abs().max()), 1e-5)

        lf_zero = ref_mod._local_fill(v_p, w_z, least=0.0)
        self.assertTrue(bool(torch.isfinite(lf_zero).all()), "L-04c: _local_fill all-zero w_sub produced NaN!")
        self.assertEqual(float(lf_zero.abs().max()), 0.0)

    def test_l04d_opt6b_referee_blur_sub_nan_and_zero_mask_guards(self):
        """L-04d: `_blur_sub` must isolate NaN/Inf where `w_sub == 0` and stay finite on all-zero `w_sub`."""
        ref_mod = _load_module_readonly("_rt_l04_opt6b_referee", OPT6B_REFEREE_PATH)

        v_c = torch.full((2, 16, 16), 3.5, dtype=torch.float32)
        w_p = torch.zeros((16, 16), dtype=torch.float32)
        w_p[4:12, 4:12] = 1.0
        v_p = v_c.clone()
        v_p[0, 1, 1] = float("nan")
        v_p[1, 14, 14] = float("inf")
        w_z = torch.zeros((16, 16), dtype=torch.float32)

        bl_clean = ref_mod._blur_sub(v_c, w_p, sig=1.5)
        bl_poison = ref_mod._blur_sub(v_p, w_p, sig=1.5)
        self.assertTrue(
            bool(torch.isfinite(bl_poison[:, w_p > 0]).all()),
            "L-04d: _blur_sub leaked NaN from w==0 into valid w>0 region!",
        )
        self.assertLess(float((bl_poison[:, w_p > 0] - bl_clean[:, w_p > 0]).abs().max()), 1e-5)

        bl_zero = ref_mod._blur_sub(v_p, w_z, sig=1.5)
        self.assertTrue(bool(torch.isfinite(bl_zero).all()), "L-04d: _blur_sub all-zero w_sub produced NaN!")

    def test_l06_l07_isolated_opt1_tol_bt_contract_and_nan_smear_negative_control(self):
        """L-06 / L-07: Isolated contract test of `ext_modules.load_opt1().tol_bt`:
          - constant brightness offset <= 12 codes -> residual <= 1e-3
          - subpixel shift (0.5 half-px = 1 full-res 4K px) along a step -> residual <= 1e-3
            (and 1.0 half-px shift -> exact 0.15 << 3.0)
          - large unshifted structural mismatch (+120 codes) -> residual > 3.0
          - negative control: passing unsanitized NaN in O_img directly smears NaN over >= 150 valid pixels."""
        opt1 = ext_modules.load_opt1()
        H, W = 32, 32
        sc = 10.0
        valid = torch.ones((H, W), dtype=torch.bool)

        # Symmetric 4-px bright bar (x in [14, 18)): edges at x=13 and x=17 sit inside EVERY 15x15
        # window centered at x in [10..20], so signed local bias d0 == 0.0 identically across x in [10..20],
        # isolating pure Birchfield-Tomasi subpixel step tolerance across both step edges [12..19]!
        J = torch.full((3, H, W), 250.0, dtype=torch.float32)
        J[1:, :, :] = 512.0
        J[0, :, 14:18] = 650.0

        # 1. Constant brightness offset <= 12 codes -> residual <= 1e-3
        O_off = J.clone()
        O_off[0] = O_off[0] + 10.0
        e_off = opt1.tol_bt(O_off, J, valid, sc)
        self.assertTrue(bool(torch.isfinite(e_off).all()))
        self.assertLessEqual(float(e_off[4:-4, 4:-4].max()), 1e-3)

        # 2. Subpixel shift along the step (0.5 half-px == 1 full-res 4K px) -> residual <= 1e-3
        #    Slice x in [12..19) spans both step edges (13/14 and 17/18) plus 1 px outside each side,
        #    and every pixel in its 5x5 neighborhood ([10..20]) has balanced 15x15 bias d0 == 0.0.
        O_sub = 0.5 * (J + opt1.shift(J, 0, 1))
        e_sub = opt1.tol_bt(O_sub, J, valid, sc)
        self.assertTrue(bool(torch.isfinite(e_sub).all()))
        self.assertLessEqual(
            float(e_sub[4:-4, 12:19].max()),
            1e-3,
            f"Subpixel shift along step gave residual {float(e_sub[4:-4, 12:19].max()):.4f} > 1e-3!",
        )
        # 1.0 half-px shift is also cleanly tolerated via N4 (+0.15 floor << 3.0)
        O_1px = opt1.shift(J, 0, 1)
        e_1px = opt1.tol_bt(O_1px, J, valid, sc)
        self.assertLessEqual(float(e_1px[4:-4, 12:19].max()), 0.20)

        # 3. Large unshifted structural mismatch (+120 codes) -> residual > 3.0
        O_bad = J.clone()
        O_bad[0] = O_bad[0] + 120.0
        e_bad = opt1.tol_bt(O_bad, J, valid, sc)
        self.assertGreater(float(e_bad[4:-4, 4:-4].min()), 3.0)

        # 4. Same-input negative control: unsanitized NaN in O_img smears NaN across >= 150 valid neighbors!
        O_nan = J.clone()
        O_nan[0, 16, 16] = float("nan")
        valid_mask = valid.clone()
        valid_mask[16, 16] = False
        e_nan = opt1.tol_bt(O_nan, J, valid_mask, sc)
        nan_neighbors = int((~torch.isfinite(e_nan) & valid_mask).sum())
        self.assertGreaterEqual(
            nan_neighbors,
            150,
            f"Negative control weak: unsanitized NaN smeared to only {nan_neighbors} neighbors in OPT1.tol_bt!",
        )

    def _find_unmanaged_open_calls(self, src: str, filename: str) -> List[int]:
        tree = ast.parse(src, filename=filename)
        managed_calls = set()
        for node in ast.walk(tree):
            if isinstance(node, (ast.With, ast.AsyncWith)):
                for item in node.items:
                    if isinstance(item.context_expr, ast.Call):
                        managed_calls.add(id(item.context_expr))
        bad_lines: List[int] = []
        for node in ast.walk(tree):
            if isinstance(node, ast.Call):
                is_open = (isinstance(node.func, ast.Name) and node.func.id == "open") or (
                    isinstance(node.func, ast.Attribute)
                    and node.func.attr == "open"
                    and isinstance(node.func.value, ast.Name)
                    and node.func.value.id in ("io", "builtins")
                )
                if is_open and id(node) not in managed_calls:
                    bad_lines.append(getattr(node, "lineno", 0))
        return sorted(bad_lines)

    def test_l15_datasets_py_has_zero_open_calls_outside_with_blocks(self):
        """L-15: `datasets.py` MUST have ZERO `open(...)` calls outside `with` context managers."""
        # Negative control: checker catches bare open() in json.load & comprehensions, accepts `with open()`
        bad_sample = (
            'import json\n'
            'a = [l for l in open("x.txt")]\n'
            'b = json.load(open("y.json"))\n'
            'with open("z.json") as fh:\n'
            '    c = json.load(fh)\n'
        )
        self.assertEqual(self._find_unmanaged_open_calls(bad_sample, "<neg>"), [2, 3])

        ds_path = os.path.join(DJ_BASE_ROOT, "datasets.py")
        with open(ds_path, "r", encoding="utf-8") as fh:
            ds_src = fh.read()
        bad_lines = self._find_unmanaged_open_calls(ds_src, "datasets.py")
        self.assertEqual(
            bad_lines,
            [],
            f"L-15: datasets.py has unmanaged open() call(s) outside `with` at line(s): {bad_lines}",
        )

    def test_l19a_datasets_read_4k_planes_short_reads_raise_eof_error(self):
        """L-19a: Truncated `.y4m` / `.yuv` reads in `datasets._read_4k_planes` MUST raise `EOFError`
        loudly (NOT numpy `ValueError` from reshape)."""
        with tempfile.TemporaryDirectory() as tmpdir:
            trunc_y4m = os.path.join(tmpdir, "trunc.y4m")
            with open(trunc_y4m, "wb") as fh:
                fh.write(b"YUV4MPEG2 W3840\nFRAME\n" + b"\x80" * 64)
            with self.assertRaises(EOFError):
                datasets._read_4k_planes({"path": trunc_y4m, "y4m": True, "header": 16}, 0, CPU)

            for n_bytes, fn in ((64, "trunc_even.yuv"), (63, "trunc_odd.yuv")):
                trunc_yuv = os.path.join(tmpdir, fn)
                with open(trunc_yuv, "wb") as fh:
                    fh.write(b"\x00" * n_bytes)
                with self.assertRaises(EOFError):
                    datasets._read_4k_planes({"path": trunc_yuv, "y4m": False}, 0, CPU)

    def test_l19b_datasets_film_place_stored_short_reads_raise_eof_error(self):
        """L-19b: Truncated / past-EOF `.yuv` reads in `FilmPlaceSource._stored` MUST raise `EOFError`
        (while a complete 1-frame file succeeds cleanly as positive control)."""
        with tempfile.TemporaryDirectory() as tmpdir:
            fp_trunc = os.path.join(tmpdir, "fp_trunc.yuv")
            with open(fp_trunc, "wb") as fh:
                fh.write(b"\x40\x00" * 50)  # 100 bytes < 16*16*3 = 768 bytes

            fp = datasets.FilmPlaceSource.__new__(datasets.FilmPlaceSource)
            fp.w, fp.h, fp.bits, fp.file_path, fp.device = 16, 16, 10, fp_trunc, CPU
            with self.assertRaises(EOFError):
                fp._stored(0)

            # Positive control: complete 1-frame 16x16 10-bit .yuv (768 bytes) succeeds at idx=0, raises EOFError at idx=1!
            fp_ok = os.path.join(tmpdir, "fp_ok.yuv")
            n_samp = 16 * 16 * 3 // 2
            buf_ok = np.full(n_samp, 512, dtype=np.uint16)
            buf_ok[: 16 * 16] = 300
            buf_ok.tofile(fp_ok)
            fp.file_path = fp_ok

            Y_ok, U_ok = fp._stored(0)
            self.assertEqual(tuple(Y_ok.shape), (2160, 3840))
            self.assertEqual(tuple(U_ok.shape), (2, 1080, 1920))
            self.assertTrue(bool(torch.isfinite(Y_ok).all()))
            self.assertTrue(bool(torch.isfinite(U_ok).all()))
            with self.assertRaises(EOFError):
                fp._stored(1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
