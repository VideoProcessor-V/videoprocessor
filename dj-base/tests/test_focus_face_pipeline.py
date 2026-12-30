"""Cross-Model Independent Red Team pure-CPU test suite for 4-Funnel Blind Audit Fixes.

Strictly covers the locked public contract (`audit_4funnel_fix_contract.md`) for:
  - H-09: `results/focus_group/run_focus_group_eval.py:run_l12_ground_truth_hook`
  - H-10: `resolve_t2_mask_path` & `load_t2_fg_mask` (both `run_focus_group_eval.py` & `entry39_verify_all.py`)
  - H-12: Zero hardcoded reference resolution (`67.5`, `1080`, `1920`, `2160`, `3840`, `1.12`) + dyadic `_block_size_for` + 2D grid/explicit `block_px`
  - M-02: Standalone `_run_standalone_blur_width` canonical range buckets, zero dark-frame stretch, hot-pixel immunity, `intensity_range`
  - M-10: Visible GrabCut failure & area-rejection diagnostics in `_derive_fg_bg_masks_for_dof_place`
  - M-20: Exact cell-by-cell equivalence of vectorized `_compute_cells_from_edges` vs independent naive reference + `sparse_implementation_note` + device-view caching consistency
  - L-01: `entry39_verify_all.compute_sparse_active_tile_mask` & active-tile sparse recall denominator

100% PURE CPU ONLY (`CUDA_VISIBLE_DEVICES="-1"`, `ME_DEV="cpu"`, zero 4K disk dependencies).
"""
from __future__ import annotations

import os

# Enforce pure CPU strictly before any torch or harness import.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
os.environ["ME_DEV"] = "cpu"
os.environ["CAM"] = "0"

import ast
import contextlib
import dataclasses
import gc
import inspect
import io
import json
import math
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple
from unittest import mock
import warnings

import cv2
import numpy as np

_TESTS_DIR = Path(__file__).resolve().parent
_DJ_ROOT = _TESTS_DIR.parent
_RESULTS_FG_DIR = _DJ_ROOT / "results" / "focus_group"
_INPUTS_DIR = _DJ_ROOT / "inputs"
_STATIONS_DIR = _DJ_ROOT / "stations"

for _p in (str(_DJ_ROOT), str(_RESULTS_FG_DIR), str(_INPUTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

# Load pure-CPU harness modules BEFORE importing torch so `entry39_verify_all` and `blur_width_sheet`'s
# `assert "torch" not in sys.modules` invariant holds cleanly during standalone runs.
import focus_face_sheet as ffs  # noqa: E402
import run_focus_group_eval as rfg  # noqa: E402

_ENTRY39_MOD: Optional[Any] = None
_BWS_MOD: Optional[Any] = None
if "torch" not in sys.modules:
    import blur_width_sheet as _bws_imported  # noqa: E402
    import entry39_verify_all as _e39_imported  # noqa: E402

    _BWS_MOD = _bws_imported
    _ENTRY39_MOD = _e39_imported

# Now import torch & pipeline modules strictly in pure-CPU mode.
import torch  # noqa: E402
import torch.nn.functional as Fn  # noqa: E402

torch.cuda.is_available = lambda: False
torch.cuda.empty_cache = lambda: None
torch.set_grad_enabled(False)

import datasets  # noqa: E402
import metrics  # noqa: E402
import ops  # noqa: E402
from stations import blur_width as bw  # noqa: E402
from stations import fast_obj_switches as fos  # noqa: E402
from stations import focus_edge_switches as fes  # noqa: E402
from stations.pipeline import DejudderPipeline  # noqa: E402


# ---------------------------------------------------------------------------
# Pure-NumPy / Pure-CPU Independent Synthetic Helpers
# ---------------------------------------------------------------------------


def _erf_vec(x: np.ndarray) -> np.ndarray:
    """Vectorized error function (Abramowitz & Stegun 7.1.26, max err < 1.5e-7)."""
    x64 = np.asarray(x, dtype=np.float64)
    sign = np.sign(x64)
    ax = np.abs(x64)
    t = 1.0 / (1.0 + 0.3275911 * ax)
    poly = (
        ((((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592)
        * t
    )
    y = 1.0 - poly * np.exp(-ax * ax)
    return (sign * y).astype(np.float64)


def _make_marshall_occlusion_10bit(
    h: int = 160,
    w: int = 224,
    *,
    sigma_a: float = 1.0,
    sigma_b: float = 4.5,
    a_in_front: bool = True,
    sigma_grain: float = 1.5,
    seed: int = 4201,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Build a physical Marshall (1996) occlusion frame on canonical 10-bit [0, 1023] scale."""
    _yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    x_seam = w * 0.5
    mask_a = xx < x_seam
    mask_b = ~mask_a

    def _tex(sig: float, lo: float, hi: float, phase: float = 16.0) -> np.ndarray:
        sq = np.where((((xx + phase) % 64.0) < 32.0), hi, lo)
        k = max(3, int(2 * math.ceil(3.5 * sig) + 1))
        return cv2.GaussianBlur(sq.astype(np.float32), (k, k), sig, borderType=cv2.BORDER_REPLICATE)

    ta = _tex(sigma_a, 240.0, 460.0)
    tb = _tex(sigma_b, 540.0, 780.0)
    sig_front = sigma_a if a_in_front else sigma_b
    alpha = 0.5 * (1.0 + _erf_vec((x_seam - xx) / (math.sqrt(2.0) * sig_front)))
    clean = alpha * ta + (1.0 - alpha) * tb
    if sigma_grain > 0.0:
        rng = np.random.default_rng(seed)
        clean = clean + rng.normal(0.0, sigma_grain, size=(h, w))
    y10 = np.clip(clean, 0.0, 1023.0).astype(np.float32)
    return y10, mask_a, mask_b


def _make_vertical_edge_strip(h: int, w: int, sigma: float = 2.0) -> np.ndarray:
    """Fast vertical Gaussian step edge strip for block-size and sparse tests."""
    xs = np.arange(w, dtype=np.float64)
    u = (xs - (w - 1) * 0.5) / (math.sqrt(2.0) * float(sigma))
    prof = (320.0 + 260.0 * 0.5 * (1.0 + _erf_vec(u))).astype(np.float32)
    return np.broadcast_to(prof[None, :], (h, w)).copy()


def _iter_non_docstring_nodes(tree: ast.AST) -> List[ast.AST]:
    """Return AST nodes excluding module/class/function docstrings."""
    doc_expr_ids = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            if (
                node.body
                and isinstance(node.body[0], ast.Expr)
                and isinstance(node.body[0].value, ast.Constant)
                and isinstance(node.body[0].value.value, str)
            ):
                doc_expr_ids.add(id(node.body[0]))
                doc_expr_ids.add(id(node.body[0].value))
    return [n for n in ast.walk(tree) if id(n) not in doc_expr_ids]


class _BaseSyntheticFrameSource:
    """Lightweight pure-CPU synthetic FrameSource satisfying `contracts.FrameSource` (zero disk I/O)."""

    def __init__(
        self,
        *,
        h_half: int = 32,
        w_half: int = 48,
        bg_vx: float = 2.0,
        fg_vx: float = 6.0,
        n_frames: int = 4,
        spacing: int = 5,
        source_id: str = "syn_l12_src",
    ) -> None:
        self.lo = 0
        self.hi = n_frames - 1
        self.source_id = source_id
        self.hdr = False
        self.crop = None
        self.spacing = int(spacing)
        self._h_half = int(h_half)
        self._w_half = int(w_half)
        self._h4 = 2 * self._h_half
        self._w4 = 2 * self._w_half
        self._bg_vx = float(bg_vx)
        self._fg_vx = float(fg_vx)

        hc, wc = self._h_half // 4, self._w_half // 4
        yy, xx = torch.meshgrid(
            torch.arange(self._h4, dtype=torch.float32),
            torch.arange(self._w4, dtype=torch.float32),
            indexing="ij",
        )
        self._yy = yy
        self._xx = xx
        self._cx0 = self._w4 * 0.35
        self._cy0 = self._h4 * 0.50
        self._rx = self._w4 * 0.16
        self._ry = self._h4 * 0.24

        self._frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
        fg_masks_h: List[torch.Tensor] = []
        for idx in range(n_frames):
            y4, uv_h, lbl4 = self._render_at_time(float(idx))
            self._frames[idx] = (y4, uv_h, ops.half_frame(y4, uv_h))
            fg_masks_h.append((lbl4 == 1)[::2, ::2])

        self._raw: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        self._cam: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        self._stored_owners: Dict[int, Dict[str, Any]] = {}
        s4_id = ops.u2(torch.arange(self._h_half * self._w_half, dtype=torch.long).reshape(self._h_half, self._w_half))
        a_cand = torch.zeros(2, 2, hc, wc, dtype=torch.float32)
        b_cand = torch.zeros(2, 2, hc, wc, dtype=torch.float32)
        a_cand[0, 0] = self._bg_vx
        a_cand[1, 0] = self._fg_vx
        b_cand[0, 0] = -self._bg_vx
        b_cand[1, 0] = -self._fg_vx
        d_order = torch.zeros(2, 2, hc, wc, dtype=torch.float32)
        d_order[1, 0] = 1.0  # Foreground thing 1 in front of background thing 0
        d_order[0, 1] = -1.0
        for idx in range(n_frames):
            fg_h = fg_masks_h[idx]
            va = torch.zeros(2, self._h_half, self._w_half, dtype=torch.float32)
            vb = torch.zeros(2, self._h_half, self._w_half, dtype=torch.float32)
            va[0] = torch.where(fg_h, self._fg_vx, self._bg_vx)
            vb[0] = torch.where(fg_h, -self._fg_vx, -self._bg_vx)
            self._stored_owners[idx] = {
                "va": va,
                "vb": vb,
                "trust": torch.full((self._h_half, self._w_half), 5.0, dtype=torch.float32),
                "S4": s4_id,
                "D": d_order,
                "a": a_cand,
                "b": b_cand,
                "n": 2,
                "ej": torch.ones(self._h_half, self._w_half, dtype=torch.float32),
                "ek": torch.ones(self._h_half, self._w_half, dtype=torch.float32),
                "s": 8.0,
                "q": None,
                "wa": a_cand[0].clone(),
                "wb": b_cand[0].clone(),
                "bad4": None,
            }
        for k in range(n_frames - 1):
            fg_c_a = Fn.avg_pool2d(fg_masks_h[k][None, None].float(), 4)[0, 0] > 0.5
            fg_c_b = Fn.avg_pool2d(fg_masks_h[k + 1][None, None].float(), 4)[0, 0] > 0.5
            f_t = torch.zeros(3, hc, wc, dtype=torch.float32)
            g_t = torch.zeros(3, hc, wc, dtype=torch.float32)
            f_t[0] = torch.where(fg_c_a, self._fg_vx, self._bg_vx)
            g_t[0] = torch.where(fg_c_b, -self._fg_vx, -self._bg_vx)
            f_t[2] = 2.0
            g_t[2] = 2.0
            self._raw[k] = (f_t, g_t)

            cam_f = torch.zeros(2, hc, wc, dtype=torch.float32)
            cam_b = torch.zeros(2, hc, wc, dtype=torch.float32)
            cam_f[0] = self._bg_vx
            cam_b[0] = -self._bg_vx
            self._cam[k] = (cam_f, cam_b)

    def _render_at_time(self, t: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        xx, yy = self._xx, self._yy
        bx = xx - 2.0 * self._bg_vx * t
        fx = xx - 2.0 * self._fg_vx * t
        bg_y = (260.0 + 70.0 * torch.sin(bx * 0.23) + 55.0 * torch.cos(yy * 0.19) + 30.0 * torch.sin((bx + yy) * 0.31)).clamp(80.0, 920.0)
        bg_u = 460.0 + 35.0 * torch.cos(bx * 0.17)
        bg_v = 540.0 + 35.0 * torch.sin(yy * 0.21)
        bg_uv4 = torch.stack([bg_u, bg_v], dim=0)

        fg_y = (740.0 + 80.0 * torch.cos(fx * 0.41) * torch.sin(yy * 0.37) + 40.0 * torch.sin((fx - yy) * 0.29)).clamp(80.0, 920.0)
        fg_u = 620.0 + 25.0 * torch.sin(fx * 0.25)
        fg_v = 410.0 + 25.0 * torch.cos(yy * 0.25)
        fg_uv4 = torch.stack([fg_u, fg_v], dim=0)

        cx = self._cx0 + 2.0 * self._fg_vx * t
        fg_m4 = ((xx - cx).abs() <= self._rx) & ((yy - self._cy0).abs() <= self._ry)
        y4 = torch.where(fg_m4, fg_y, bg_y)
        uv4 = torch.where(fg_m4[None], fg_uv4, bg_uv4)
        uv_h = Fn.avg_pool2d(uv4[None], 2)[0]
        labels = torch.where(fg_m4, torch.ones_like(y4), torch.zeros_like(y4))
        return y4, uv_h, labels

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._frames[int(i)]

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        return self._raw.get(int(k))

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        return None

    def camera_pair(
        self, k: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        pair = self._cam.get(int(k))
        if pair is None:
            return None
        return pair[0].to(device), pair[1].to(device)

    def stored_owner_map(self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0) -> Optional[Dict[str, Any]]:
        if opt4_active:
            return None
        return self._stored_owners.get(int(i))

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        return None

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return None


class _SyntheticMadeFigureSource(_BaseSyntheticFrameSource):
    """Synthetic `made_figures` FrameSource returning 3-tuple `(truth_y, truth_u, truth_labels)` from `truth(k, s)`."""

    def __init__(self) -> None:
        super().__init__(source_id="syn_made_fig_src")
        self.truth_calls: List[Tuple[int, float]] = []

    def truth(self, k: int, s: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        if not isinstance(s, float):
            raise TypeError(f"made_figures.truth(k, s) expects float s, got {type(s).__name__}")
        self.truth_calls.append((int(k), float(s)))
        return self._render_at_time(float(k) + float(s))


class _SyntheticRaceSource(_BaseSyntheticFrameSource):
    """Synthetic `races` FrameSource returning 2-tuple `(truth_y, truth_u)` from `truth(k, j)`."""

    def __init__(self, spacing: int = 5) -> None:
        super().__init__(spacing=spacing, source_id="syn_race_src")
        self.truth_calls: List[Tuple[int, int]] = []

    def truth(self, k: int, j: int) -> Tuple[torch.Tensor, torch.Tensor]:
        if isinstance(j, bool) or not isinstance(j, int):
            raise TypeError(f"races.truth(k, j) expects int j, got {j!r} ({type(j).__name__})")
        self.truth_calls.append((int(k), int(j)))
        y4, uv_h, _lbl = self._render_at_time(float(k) + float(j) / float(self.spacing))
        return y4, uv_h


def _naive_weighted_quantile(values: np.ndarray, weights: np.ndarray, q: float) -> float:
    """Independent naive weighted quantile matching exact midpoint CDF definition."""
    if values.size == 0:
        return float("nan")
    order = np.argsort(values, kind="mergesort")
    v = values[order].astype(np.float64)
    w = weights[order].astype(np.float64)
    cw = np.cumsum(w)
    total = float(cw[-1])
    if not math.isfinite(total) or total <= 0.0:
        return float("nan")
    cdf = (cw - 0.5 * w) / total
    return float(np.interp(q, cdf, v))


def _naive_cells_from_edges_reference(
    edge_width: np.ndarray,
    edge_conf: np.ndarray,
    edge_mask: np.ndarray,
    cell_px: int,
    frame_sharpest_width_px: float,
    min_conf: float,
    *,
    luma_finite: Optional[np.ndarray] = None,
    piece_labels: Optional[np.ndarray] = None,
    cell_allowed: Optional[np.ndarray] = None,
    valid_area_mask: Optional[np.ndarray] = None,
    apply_center_cap: bool = True,
) -> Dict[str, np.ndarray]:
    """Completely independent pure-Python reference loop for 3x3 cell weighted median & spread."""
    norm_q75_z = 0.6744897501960817
    h, w = edge_mask.shape
    ch = (h + cell_px - 1) // cell_px
    cw = (w + cell_px - 1) // cell_px
    min_edges = min(4, max(1, cell_px))

    cell_width = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_rel = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_exc = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_spread = np.full((ch, cw), np.nan, dtype=np.float32)
    cell_conf = np.zeros((ch, cw), dtype=np.float32)
    cell_valid = np.zeros((ch, cw), dtype=bool)
    cell_edge_count = np.zeros((ch, cw), dtype=np.int32)

    em = edge_mask & np.isfinite(edge_width) & np.isfinite(edge_conf) & (edge_conf > 0.0)
    if not np.any(em):
        return {
            "width_px": cell_width,
            "relative_width": cell_rel,
            "excess_width_px": cell_exc,
            "spread_px": cell_spread,
            "confidence": cell_conf,
            "valid": cell_valid,
            "edge_count": cell_edge_count,
        }

    # Pre-bucket edges by cell (cy, cx)
    buckets: Dict[Tuple[int, int], Tuple[np.ndarray, np.ndarray, Optional[np.ndarray]]] = {}
    for cy in range(ch):
        y0, y1 = cy * cell_px, min(h, (cy + 1) * cell_px)
        for cx in range(cw):
            x0, x1 = cx * cell_px, min(w, (cx + 1) * cell_px)
            sub_m = em[y0:y1, x0:x1]
            if np.any(sub_m):
                ws = edge_width[y0:y1, x0:x1][sub_m].astype(np.float64)
                cs = edge_conf[y0:y1, x0:x1][sub_m].astype(np.float64)
                ps = piece_labels[y0:y1, x0:x1][sub_m] if piece_labels is not None else None
                buckets[(cy, cx)] = (ws, cs, ps)

    offsets = [(dy, dx, math.exp(-(dy * dy + dx * dx))) for dy in (-1, 0, 1) for dx in (-1, 0, 1)]

    for cy in range(ch):
        y0, y1 = cy * cell_px, min(h, (cy + 1) * cell_px)
        for cx in range(cw):
            x0, x1 = cx * cell_px, min(w, (cx + 1) * cell_px)
            if cell_allowed is not None and not bool(cell_allowed[cy, cx]):
                continue
            if luma_finite is not None and not bool(np.any(luma_finite[y0:y1, x0:x1])):
                continue
            if valid_area_mask is not None and not bool(np.any(valid_area_mask[y0:y1, x0:x1])):
                continue

            target_pid: Optional[int] = None
            if piece_labels is not None:
                sub_pl = piece_labels[y0:y1, x0:x1]
                if luma_finite is not None:
                    sub_fin = luma_finite[y0:y1, x0:x1]
                    if np.any(sub_fin):
                        sub_pl = sub_pl[sub_fin]
                vals_p, cnts_p = np.unique(sub_pl, return_counts=True)
                target_pid = int(vals_p[int(np.argmax(cnts_p))])

            w_chunks: List[np.ndarray] = []
            c_chunks: List[np.ndarray] = []
            s_chunks: List[float] = []
            n_center = 0
            total_cnt = 0

            for dy, dx, sw in offsets:
                ny, nx = cy + dy, cx + dx
                if ny < 0 or ny >= ch or nx < 0 or nx >= cw:
                    continue
                if (ny, nx) not in buckets:
                    continue
                b_w, b_c, b_p = buckets[(ny, nx)]
                if target_pid is not None:
                    assert b_p is not None
                    pm = b_p == target_pid
                    if not np.any(pm):
                        continue
                    b_w = b_w[pm]
                    b_c = b_c[pm]
                if dy == 0 and dx == 0:
                    n_center = int(b_w.size)
                total_cnt += int(b_w.size)
                w_chunks.append(b_w)
                c_chunks.append(b_c)
                s_chunks.append(sw)

            if total_cnt < min_edges:
                continue

            if len(w_chunks) == 1:
                vals = w_chunks[0]
                confs = c_chunks[0]
                wts = confs
                c_cell = float(np.mean(confs))
            else:
                vals = np.concatenate(w_chunks)
                confs = np.concatenate(c_chunks)
                if apply_center_cap and n_center > 0:
                    eff_sws = [sw * min(1.0, float(n_center) / float(wc.size)) for wc, sw in zip(w_chunks, s_chunks)]
                else:
                    eff_sws = s_chunks
                sw_arr = np.concatenate([np.full(wc.size, esw, dtype=np.float64) for wc, esw in zip(w_chunks, eff_sws)])
                wts = sw_arr * confs
                c_cell = float(np.sum(wts) / max(float(np.sum(sw_arr)), 1e-12))

            if not math.isfinite(c_cell) or c_cell < min_conf:
                continue

            w_med = _naive_weighted_quantile(vals, wts, 0.50)
            mad_raw = _naive_weighted_quantile(np.abs(vals - w_med), wts, 0.50)
            q25 = _naive_weighted_quantile(vals, wts, 0.25)
            q75 = _naive_weighted_quantile(vals, wts, 0.75)
            mad_sig = mad_raw / norm_q75_z
            iqr_sig = 0.5 * max(q75 - q25, 0.0) / norm_q75_z
            sp_val = max(mad_sig, iqr_sig)
            if not math.isfinite(w_med) or not math.isfinite(sp_val):
                continue

            cell_valid[cy, cx] = True
            cell_width[cy, cx] = np.float32(w_med)
            cell_spread[cy, cx] = np.float32(sp_val)
            cell_conf[cy, cx] = np.float32(min(max(c_cell, 0.0), 1.0))
            cell_edge_count[cy, cx] = np.int32(vals.size)

    if math.isfinite(frame_sharpest_width_px) and np.any(cell_valid):
        denom = max(frame_sharpest_width_px, 0.5)
        cw_v = cell_width[cell_valid]
        cell_rel[cell_valid] = (cw_v / denom).astype(np.float32)
        cell_exc[cell_valid] = np.sqrt(
            np.maximum(cw_v * cw_v - frame_sharpest_width_px * frame_sharpest_width_px, 0.0)
        ).astype(np.float32)

    return {
        "width_px": cell_width,
        "relative_width": cell_rel,
        "excess_width_px": cell_exc,
        "spread_px": cell_spread,
        "confidence": cell_conf,
        "valid": cell_valid,
        "edge_count": cell_edge_count,
    }


def _run_entry39_in_clean_cpu_subproc(code: str) -> Dict[str, Any]:
    """Run a pure-CPU check against `entry39_verify_all` in a fresh zero-torch subprocess
    when `torch` was already loaded earlier in a shared unittest discovery process."""
    env = dict(os.environ)
    env["CUDA_VISIBLE_DEVICES"] = "-1"
    env["ME_DEV"] = "cpu"
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    wrapper = (
        f"import json, sys\n"
        f"sys.path.insert(0, {str(_RESULTS_FG_DIR)!r})\n"
        f"sys.path.insert(0, {str(_INPUTS_DIR)!r})\n"
        f"import entry39_verify_all as e39\n"
        f"{code}\n"
    )
    proc = subprocess.run(
        [sys.executable, "-I", "-B", "-c", wrapper],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"Pure-CPU entry39_verify_all subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    lines = [ln for ln in proc.stdout.strip().splitlines() if ln.strip()]
    return json.loads(lines[-1])


# ---------------------------------------------------------------------------
# Comprehensive 4-Funnel Blind Audit Red-Team Test Suite (Pure CPU Only)
# ---------------------------------------------------------------------------


class TestFocusFacePipelineAuditFixes(unittest.TestCase):
    """Adversarial real-seam pure-CPU tests covering H-09, H-10, H-12, M-02, M-10, M-20, L-01."""

    # ------------------------------------------------------------------
    # H-09: run_l12_ground_truth_hook real-seam CPU test + AST contract
    # ------------------------------------------------------------------

    def test_h09_run_l12_ground_truth_hook_real_seam_cpu(self) -> None:
        """H-09: `run_l12_ground_truth_hook` handles made_figures (j=None) & races (dual-ref) cleanly on CPU."""
        # 1. Public signature contract check
        sig = inspect.signature(rfg.run_l12_ground_truth_hook)
        for param_name in ("manifest_override", "cases_override", "source_builder"):
            self.assertIn(
                param_name,
                sig.parameters,
                f"run_l12_ground_truth_hook missing required keyword parameter {param_name!r}",
            )

        # 2. Static AST check on run_l12_ground_truth_hook source
        rfg_src = (_RESULTS_FG_DIR / "run_focus_group_eval.py").read_text(encoding="utf-8")
        tree = ast.parse(rfg_src)
        fn_node: Optional[ast.FunctionDef] = None
        for node in ast.walk(tree):
            if isinstance(node, ast.FunctionDef) and node.name == "run_l12_ground_truth_hook":
                fn_node = node
                break
        self.assertIsNotNone(fn_node, "run_l12_ground_truth_hook function not found in run_focus_group_eval.py")
        assert fn_node is not None

        called_resolve = False
        called_dual_ref = False
        called_made_fig = False
        used_out_O = False
        used_out_C = False
        for node in _iter_non_docstring_nodes(fn_node):
            if isinstance(node, ast.Call):
                fn_name = (
                    node.func.attr
                    if isinstance(node.func, ast.Attribute)
                    else (node.func.id if isinstance(node.func, ast.Name) else "")
                )
                if fn_name == "resolve_test_cases":
                    called_resolve = True
                    self.assertGreaterEqual(len(node.args), 2, "resolve_test_cases must receive (mode, manifest)")
                    first_arg = node.args[0]
                    self.assertFalse(
                        isinstance(first_arg, ast.Name) and first_arg.id == "manifest",
                        "resolve_test_cases called with swapped (manifest, mode) order instead of (mode, manifest)!",
                    )
                elif fn_name == "score_picture_dual_ref":
                    called_dual_ref = True
                elif fn_name == "score_made_figure":
                    called_made_fig = True
            elif isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name) and node.value.id == "out":
                self.assertNotIn(
                    node.attr,
                    ("Y", "UV"),
                    f"run_l12_ground_truth_hook accesses stale out.{node.attr} instead of out.O / out.C!",
                )
                if node.attr == "O":
                    used_out_O = True
                elif node.attr == "C":
                    used_out_C = True
            elif isinstance(node, ast.Subscript) and isinstance(node.slice, ast.Constant):
                self.assertNotEqual(
                    node.slice.value,
                    "source_factory",
                    "run_l12_ground_truth_hook still accesses nonexistent c['source_factory']!",
                )

        self.assertTrue(called_resolve, "run_l12_ground_truth_hook must call datasets.resolve_test_cases(mode, manifest)")
        self.assertTrue(called_dual_ref, "run_l12_ground_truth_hook must call metrics.score_picture_dual_ref")
        self.assertTrue(called_made_fig, "run_l12_ground_truth_hook must call metrics.score_made_figure")
        self.assertTrue(used_out_O and used_out_C, "run_l12_ground_truth_hook must read out.O and out.C")

        # 3. Real-seam pure-CPU execution with lightweight synthetic FrameSource objects (zero 4K disk I/O)
        fig_src = _SyntheticMadeFigureSource()
        race_src = _SyntheticRaceSource(spacing=5)
        builder_calls: List[str] = []

        def _source_builder(
            case: Dict[str, Any],
            manifest: Dict[str, Any],
            dev: Any,
            pool: Dict[str, Any],
        ) -> Any:
            self.assertIsInstance(pool, dict)
            builder_calls.append(str(case["case_id"]))
            if case["group"] == "made_figures":
                pool.setdefault("fig", fig_src)
                return pool["fig"]
            pool.setdefault("race", race_src)
            return pool["race"]

        # Exact schema produced by datasets.resolve_test_cases (note: NO outer 'id' key, ONLY 'case_id'!)
        syn_cases: List[Dict[str, Any]] = [
            {
                "group": "made_figures",
                "case_id": "syn_made_fig",
                "spec": {"id": "syn_fig", "s": 0.4},
                "pair_k": 1,
                "j": None,
                "s": 0.4,
                "film_hz": 24000.0 / 1001.0,
                "note": "synthetic made_figures real-seam check",
            },
            {
                "group": "races",
                "case_id": "syn_race_dual_ref",
                "spec": {"id": "syn_race", "spacing": 5, "film_hz": 24.0, "crop": None},
                "pair_k": 1,
                "j": 2,
                "s": 0.4,
                "film_hz": 24.0,
                "note": "synthetic race dual-ref s=0.4 check",
            },
            {
                "group": "races",
                "case_id": "syn_race_dual_ref_s06",
                "spec": {"id": "syn_race", "spacing": 5, "film_hz": 24.0, "crop": None},
                "pair_k": 1,
                "j": 3,
                "s": 0.6,
                "film_hz": 24.0,
                "note": "synthetic race dual-ref mirrored s=0.6 check (nearest != hold_k)",
            },
        ]

        res = rfg.run_l12_ground_truth_hook(
            device_str="cpu",
            mode="smoke",
            manifest_override={},
            cases_override=syn_cases,
            source_builder=_source_builder,
        )
        self.assertIsInstance(res, dict)
        self.assertEqual(res["device"], "cpu")
        self.assertEqual(res["mode"], "smoke")
        rows = res["l12_ground_truth_rows"]
        self.assertEqual(len(rows), 3)
        by_cid = {r["case_id"]: r for r in rows}
        self.assertEqual(set(by_cid.keys()), {"syn_made_fig", "syn_race_dual_ref", "syn_race_dual_ref_s06"})
        self.assertEqual(builder_calls, ["syn_made_fig", "syn_race_dual_ref", "syn_race_dual_ref_s06"])

        # Case 1: made_figures (j=None -> score_made_figure)
        r_fig = by_cid["syn_made_fig"]
        self.assertEqual(r_fig["group"], "made_figures")
        self.assertEqual(r_fig["preset"], "L12")
        for fig_key in (
            "wrong_px",
            "clearly_wrong_px",
            "clearly_bg_px",
            "clearly_body_px",
            "clearly_extra_px",
            "colour_wrong_px",
            "colour_clearly_wrong_px",
        ):
            self.assertIn(fig_key, r_fig, f"made_figures row missing score_made_figure key {fig_key!r}")
        self.assertIsInstance(r_fig["wrong_px"], int)
        self.assertIsInstance(r_fig["clearly_wrong_px"], int)
        self.assertGreaterEqual(r_fig["wrong_px"], 0)
        self.assertGreaterEqual(r_fig["clearly_wrong_px"], 0)
        self.assertEqual(fig_src.truth_calls, [(1, 0.4)])

        # Case 2: races (j=2, s=0.4 -> score_picture_dual_ref)
        r_race = by_cid["syn_race_dual_ref"]
        self.assertEqual(r_race["group"], "races")
        self.assertEqual(r_race["preset"], "L12")
        for req_key in (
            "removed_pct",
            "damaged_pct",
            "hold_k_removed_pct",
            "hold_k_damaged_pct",
            "hold_k_small_pct",
            "hold_k_held_pct",
            "hold_k_colour_removed_pct",
            "hold_k_colour_damaged_pct",
        ):
            self.assertIn(req_key, r_race, f"Race row missing dual-ref key {req_key!r}")
            self.assertTrue(math.isfinite(float(r_race[req_key])))

        # Case 3: races (j=3, s=0.6 -> mirrored s > 0.5 MUST produce distinct nearest vs hold_k scores!)
        r_race6 = by_cid["syn_race_dual_ref_s06"]
        self.assertIn("removed_pct", r_race6)
        self.assertIn("hold_k_removed_pct", r_race6)
        self.assertNotAlmostEqual(
            float(r_race6["removed_pct"]),
            float(r_race6["hold_k_removed_pct"]),
            places=2,
            msg="At s=0.6 on moving scene, score_picture_dual_ref must compute distinct nearest vs hold_k removed_pct!",
        )

        # 4. Real runtime manifest_override test with cases_override=None (exercises resolve_test_cases(mode, manifest)!)
        syn_manifest = {
            "full": {
                "races": [
                    {
                        "id": "SynRace",
                        "spacing": 5,
                        "film_hz": 24.0,
                        "crop": None,
                        "pairs": [1],
                        "shifts_j": [2],
                    }
                ],
                "film_places": [],
                "made_figures": [],
            },
            "quick": {
                "cases": [
                    {"group": "races", "id": "SynRace", "pair_k": 1, "j": 2},
                ]
            },
        }
        # Mandatory in-test negative control (Rule 3): pre-fix swapped (manifest, mode) order genuinely crashes!
        with self.assertRaises(TypeError):
            datasets.resolve_test_cases(syn_manifest, "quick")  # type: ignore[arg-type]

        res_manifest = rfg.run_l12_ground_truth_hook(
            device_str="cpu",
            mode="smoke",
            manifest_override=syn_manifest,
            cases_override=None,
            source_builder=_source_builder,
        )
        cids_manifest = {r["case_id"] for r in res_manifest["l12_ground_truth_rows"]}
        self.assertEqual(cids_manifest, {"SynRace_k1_j2"})

    # ------------------------------------------------------------------
    # H-10: T2_v5 exact frame resolution + non-silent missing fallback
    # ------------------------------------------------------------------

    def test_h10_t2_mask_frame_resolution_and_non_silent_fallback(self) -> None:
        """H-10: Exact film-frame `k` resolution & fail-closed / loud fallback in BOTH eval harnesses."""
        place = {"id": "Jockey_247", "start_frame": 247, "spacing": 5}
        h, w = 32, 48
        # Half-res asymmetric T2_v5 mask (deliberately NOT centered so it differs from a center-half fallback box!)
        t2_half = np.zeros((h // 2, w // 2), dtype=np.int32)
        t2_half[1:6, 2:10] = 7
        expected_k0_mask = np.repeat(np.repeat(t2_half > 0, 2, axis=0), 2, axis=1)

        with tempfile.TemporaryDirectory() as tmpdir:
            # Populate ONLY k=0 inside tmpdir
            k0_name = "T2_v5_Jockey_247_0_3.0_0.04_3.0_0.03_24_1.5.pt"
            k0_path = os.path.join(tmpdir, k0_name)
            torch.save(torch.from_numpy(t2_half), k0_path)

            def _verify_module(mod: Any, mod_label: str) -> None:
                self.assertTrue(
                    hasattr(mod, "resolve_t2_mask_path"),
                    f"{mod_label} missing resolve_t2_mask_path",
                )
                self.assertTrue(
                    hasattr(mod, "load_t2_fg_mask"),
                    f"{mod_label} missing load_t2_fg_mask",
                )

                # 1. Exact frame-offset -> film-frame k mapping
                p0, k0 = mod.resolve_t2_mask_path(place, 247, t2_dir=tmpdir)
                self.assertEqual(k0, 0, f"{mod_label}: frame 247 must map to k=0")
                self.assertEqual(os.path.basename(p0), k0_name)

                p1, k1 = mod.resolve_t2_mask_path(place, 252, t2_dir=tmpdir)
                self.assertEqual(k1, 1, f"{mod_label}: frame 252 must map to k=1")
                self.assertEqual(
                    os.path.basename(p1),
                    "T2_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt",
                    f"{mod_label}: frame 252 must resolve _1_, NOT _0_!",
                )
                self.assertNotIn("_0_", os.path.basename(p1))

                pm1, km1 = mod.resolve_t2_mask_path(place, 242, t2_dir=tmpdir)
                self.assertEqual(km1, -1, f"{mod_label}: frame 242 must map to k=-1")
                self.assertEqual(
                    os.path.basename(pm1),
                    "T2_v5_Jockey_247_-1_3.0_0.04_3.0_0.03_24_1.5.pt",
                )

                # Misaligned frame_idx must raise ValueError (fail closed!)
                with self.assertRaises(ValueError, msg=f"{mod_label}: misaligned frame 249 must raise ValueError"):
                    mod.resolve_t2_mask_path(place, 249, t2_dir=tmpdir)

                # Place without start_frame/spacing uses k = int(frame_idx) directly
                p_direct, k_direct = mod.resolve_t2_mask_path({"id": "CustomClip"}, 3, t2_dir=tmpdir)
                self.assertEqual(k_direct, 3)
                self.assertEqual(
                    os.path.basename(p_direct),
                    "T2_v5_CustomClip_3_3.0_0.04_3.0_0.03_24_1.5.pt",
                )

                # 2. Existing k=0 loads exact upsampled bool mask with mask_fallback=False, reason=None
                m0, tag0, fb0, rsn0 = mod.load_t2_fg_mask(
                    place, 247, h, w, t2_dir=tmpdir, allow_fallback=False
                )
                self.assertEqual(m0.shape, (h, w))
                self.assertEqual(m0.dtype, np.bool_)
                np.testing.assert_array_equal(m0, expected_k0_mask)
                self.assertIs(fb0, False, f"{mod_label}: present mask must report mask_fallback=False")
                self.assertIsNone(rsn0, f"{mod_label}: present mask must report mask_fallback_reason=None")
                self.assertIn("k0", tag0)

                # 3. Missing k=1 with allow_fallback=False MUST raise FileNotFoundError (fail closed!)
                with self.assertRaises(
                    FileNotFoundError,
                    msg=f"{mod_label}: missing k=1 with allow_fallback=False must raise FileNotFoundError!",
                ) as ctx_fnf:
                    mod.load_t2_fg_mask(place, 252, h, w, t2_dir=tmpdir, allow_fallback=False)
                err_msg = str(ctx_fnf.exception)
                self.assertIn("Jockey_247", err_msg)

                # 4. Missing k=1 with allow_fallback=True MUST emit UserWarning + visible fallback metadata
                stderr_buf = io.StringIO()
                with warnings.catch_warnings(record=True) as caught, contextlib.redirect_stderr(stderr_buf):
                    warnings.simplefilter("always")
                    m_fb, tag_fb, is_fb, rsn_fb = mod.load_t2_fg_mask(
                        place, 252, h, w, t2_dir=tmpdir, allow_fallback=True
                    )
                user_warns = [w_item for w_item in caught if issubclass(w_item.category, UserWarning)]
                self.assertGreaterEqual(
                    len(user_warns),
                    1,
                    f"{mod_label}: allow_fallback=True on missing k=1 must emit a UserWarning!",
                )
                self.assertEqual(m_fb.shape, (h, w))
                self.assertEqual(m_fb.dtype, np.bool_)
                self.assertIs(is_fb, True, f"{mod_label}: fallback must return mask_fallback=True")
                self.assertIsInstance(rsn_fb, str)
                assert rsn_fb is not None
                self.assertGreater(len(rsn_fb.strip()), 0)
                self.assertIn("missing_t2_v5_mask", rsn_fb)
                self.assertIsInstance(tag_fb, str)
                # Negative control: fallback must NOT silently substitute the wrong frame's k=0 mask!
                self.assertFalse(
                    bool(np.array_equal(m_fb, expected_k0_mask)),
                    f"{mod_label}: fallback silently returned wrong-frame k=0 mask instead of fallback mask!",
                )

            # Verify run_focus_group_eval in-process
            _verify_module(rfg, "run_focus_group_eval")

            # Verify entry39_verify_all (in-process when loaded pre-torch, else clean zero-torch subprocess)
            if _ENTRY39_MOD is not None:
                _verify_module(_ENTRY39_MOD, "entry39_verify_all")
            else:
                sub_res = _run_entry39_in_clean_cpu_subproc(
                    f"""
import contextlib, io, os, warnings
import numpy as np
place = {place!r}
tmpdir = {tmpdir!r}
h, w = {h}, {w}
p0, k0 = e39.resolve_t2_mask_path(place, 247, t2_dir=tmpdir)
p1, k1 = e39.resolve_t2_mask_path(place, 252, t2_dir=tmpdir)
pm1, km1 = e39.resolve_t2_mask_path(place, 242, t2_dir=tmpdir)
misaligned_ok = False
try:
    e39.resolve_t2_mask_path(place, 249, t2_dir=tmpdir)
except ValueError:
    misaligned_ok = True
m0, tag0, fb0, rsn0 = e39.load_t2_fg_mask(place, 247, h, w, t2_dir=tmpdir, allow_fallback=False)
fnf_ok = False
try:
    e39.load_t2_fg_mask(place, 252, h, w, t2_dir=tmpdir, allow_fallback=False)
except FileNotFoundError:
    fnf_ok = True
buf = io.StringIO()
with warnings.catch_warnings(record=True) as caught, contextlib.redirect_stderr(buf):
    warnings.simplefilter("always")
    m_fb, tag_fb, is_fb, rsn_fb = e39.load_t2_fg_mask(place, 252, h, w, t2_dir=tmpdir, allow_fallback=True)
n_uw = sum(1 for x in caught if issubclass(x.category, UserWarning))
print(json.dumps({{
    "k0": k0, "b0": os.path.basename(p0),
    "k1": k1, "b1": os.path.basename(p1),
    "km1": km1, "bm1": os.path.basename(pm1),
    "misaligned_ok": misaligned_ok,
    "m0_shape": list(m0.shape), "m0_sum": int(m0.sum()), "fb0": fb0, "rsn0": rsn0, "tag0": tag0,
    "fnf_ok": fnf_ok, "n_uw": n_uw, "is_fb": is_fb, "rsn_fb": rsn_fb,
    "fb_eq_k0": bool(np.array_equal(m_fb, m0)),
}}))
"""
                )
                self.assertEqual(sub_res["k0"], 0)
                self.assertEqual(sub_res["b0"], k0_name)
                self.assertEqual(sub_res["k1"], 1)
                self.assertEqual(sub_res["b1"], "T2_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt")
                self.assertEqual(sub_res["km1"], -1)
                self.assertEqual(sub_res["bm1"], "T2_v5_Jockey_247_-1_3.0_0.04_3.0_0.03_24_1.5.pt")
                self.assertTrue(sub_res["misaligned_ok"])
                self.assertEqual(sub_res["m0_shape"], [h, w])
                self.assertEqual(sub_res["m0_sum"], int(expected_k0_mask.sum()))
                self.assertIs(sub_res["fb0"], False)
                self.assertIsNone(sub_res["rsn0"])
                self.assertTrue(sub_res["fnf_ok"])
                self.assertGreaterEqual(sub_res["n_uw"], 1)
                self.assertIs(sub_res["is_fb"], True)
                self.assertIn("missing_t2_v5_mask", str(sub_res["rsn_fb"]))
                self.assertFalse(sub_res["fb_eq_k0"])

        # 5. Static AST check: hardcoded `_0_3.0_0.04_3.0_0.03_24_1.5.pt` must be gone from both harnesses!
        for fname in ("run_focus_group_eval.py", "entry39_verify_all.py"):
            src = (_RESULTS_FG_DIR / fname).read_text(encoding="utf-8")
            tree = ast.parse(src)
            for node in _iter_non_docstring_nodes(tree):
                if isinstance(node, ast.Constant) and isinstance(node.value, str):
                    self.assertNotIn(
                        "_0_3.0_0.04_3.0_0.03_24_1.5.pt",
                        node.value,
                        f"{fname}:{getattr(node, 'lineno', '?')} still hardcodes T2_v5 _0_ filename!",
                    )

    # ------------------------------------------------------------------
    # H-12: Zero hardcoded reference resolutions + derived block sizes
    # ------------------------------------------------------------------

    def test_h12_zero_hardcoded_ref_resolution_and_derived_block_sizes(self) -> None:
        """H-12 & L-2: Ban all hardcoded resolution constants & raw 1.12 in BOTH stations AST + verify dyadic & grid block_px."""
        forbidden_numbers = {67.5, 1080, 1920, 2160, 3840, 1088, 270, 480, 960, 540, 135, 240, 1.12}

        for mod_name in ("blur_width.py", "focus_edge_switches.py"):
            path = _STATIONS_DIR / mod_name
            tree = ast.parse(path.read_text(encoding="utf-8"))
            hits: List[Tuple[int, Any]] = []
            for node in _iter_non_docstring_nodes(tree):
                if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)) and not isinstance(node.value, bool):
                    val = float(node.value)
                    if any(math.isclose(val, bad, rel_tol=0.0, abs_tol=1e-9) for bad in forbidden_numbers):
                        hits.append((getattr(node, "lineno", -1), node.value))
                elif isinstance(node, ast.Name) and node.id == "_VPV_REF_VERTICAL_BLOCKS":
                    hits.append((getattr(node, "lineno", -1), node.id))
            self.assertEqual(
                hits,
                [],
                f"H-12 violation: forbidden hardcoded resolution/un-derived constants in {mod_name}: {hits}",
            )

        self.assertFalse(
            hasattr(bw, "_VPV_REF_VERTICAL_BLOCKS"),
            "stations.blur_width must remove _VPV_REF_VERTICAL_BLOCKS (67.5 = 1080/16)",
        )

        # Verify pure dyadic cell-budget progression across all required heights & exact crossover boundaries
        expected_progression = [
            (224, 8),
            (724, 8),
            (725, 16),
            (772, 16),
            (800, 16),
            (1080, 16),
            (1440, 16),
            (1448, 16),
            (1449, 32),
            (2160, 32),
            (2896, 32),
            (2897, 64),
            (4320, 64),
        ]
        for h_val, exp_b in expected_progression:
            self.assertEqual(
                bw._block_size_for(h_val),
                exp_b,
                f"_block_size_for({h_val}) expected {exp_b}, got {bw._block_size_for(h_val)}",
            )

        # Verify 2D grain_var_N grid inference & explicit block_px override on thin vertical strips (fast CPU!)
        img_1080 = _make_vertical_edge_strip(1080, 64, sigma=2.0)
        n_1080_b16 = np.full(((1080 + 15) // 16, (64 + 15) // 16), 4.0, dtype=np.float32)  # (68, 4)
        n_1080_b32 = np.full(((1080 + 31) // 32, (64 + 31) // 32), 4.0, dtype=np.float32)  # (34, 2)
        res_1080_b16 = bw.compute_blur_width(img_1080, grain_var_N=n_1080_b16)
        self.assertEqual(res_1080_b16.block_px, 16)
        res_1080_b32 = bw.compute_blur_width(img_1080, grain_var_N=n_1080_b32)
        self.assertEqual(
            res_1080_b32.block_px,
            32,
            "compute_blur_width must infer block_px=32 from a 32-px 2D grain_var_N grid on h=1080!",
        )

        img_2160 = _make_vertical_edge_strip(2160, 64, sigma=2.0)
        n_2160_b32 = np.full(((2160 + 31) // 32, (64 + 31) // 32), 4.0, dtype=np.float32)  # (68, 2)
        n_2160_b16 = np.full(((2160 + 15) // 16, (64 + 15) // 16), 4.0, dtype=np.float32)  # (135, 4)
        res_2160_b32 = bw.compute_blur_width(img_2160, grain_var_N=n_2160_b32)
        self.assertEqual(res_2160_b32.block_px, 32)
        res_2160_b16 = bw.compute_blur_width(img_2160, grain_var_N=n_2160_b16)
        self.assertEqual(
            res_2160_b16.block_px,
            16,
            "compute_blur_width must infer block_px=16 from a 16-px 2D grain_var_N grid on h=2160!",
        )

        # Explicit block_px=16 override on h=2160 (where default dyadic formula gives 32)
        res_2160_override = bw.compute_blur_width(img_2160, sigma_noise=2.0, block_px=16)
        self.assertEqual(res_2160_override.block_px, 16)

        om_2160 = np.zeros((2160, 64), dtype=bool)
        om_2160[100:200, 30:34] = True
        res_sp_override = bw.compute_blur_width_sparse(
            img_2160, outline_mask=om_2160, sigma_noise=2.0, block_px=16
        )
        self.assertEqual(res_sp_override.block_px, 16)

    # ------------------------------------------------------------------
    # M-02: Standalone dark-frame no-stretch + hot-pixel immunity
    # ------------------------------------------------------------------

    def test_m02_standalone_dark_frame_no_stretch_and_hot_pixel_immunity(self) -> None:
        """M-02: Canonical standalone range buckets stop 25,000x dark stretch & resist single hot-pixel outliers."""
        h, w = 160, 224
        y10_clean, mask_a_np, mask_b_np = _make_marshall_occlusion_10bit(
            h, w, sigma_a=1.0, sigma_b=4.5, a_in_front=True, sigma_grain=1.5, seed=5501
        )
        ma_t = torch.from_numpy(mask_a_np)
        mb_t = torch.from_numpy(mask_b_np)

        # --- Test A1: Pure-grain dark low-contrast float frame y in [16.0, 16.04] ---
        rng = np.random.default_rng(7701)
        y_dark_grain_np = np.clip(16.02 + rng.normal(0.0, 0.008, size=(h, w)), 16.0, 16.04).astype(np.float32)
        y_dark_grain = torch.from_numpy(y_dark_grain_np)
        out_dark_grain = fes.run_edge_blur_order(
            y_dark_grain,
            ma_t,
            focus_map=None,
            sigma_grain=2.0,
            region_b_mask=mb_t,
            quantization_step=0.0,
        )
        self.assertEqual(out_dark_grain.vote_share, 0.0, "Pure-grain dark frame must emit 0 false votes")
        self.assertIn("standalone_intensity_scale", out_dark_grain.diagnostics)
        self.assertIn("standalone_range_bucket", out_dark_grain.diagnostics)
        self.assertLessEqual(
            float(out_dark_grain.diagnostics["standalone_intensity_scale"]),
            5.0,
            f"Dark frame was dynamically stretched! scale={out_dark_grain.diagnostics['standalone_intensity_scale']}",
        )
        self.assertEqual(out_dark_grain.diagnostics["standalone_range_bucket"], "float_8bit_0_255")

        # --- Test A2: Sub-LSB dark Marshall smudge in [16.0, 16.04] + MANDATORY NEGATIVE CONTROL (Rule 3) ---
        # Noiseless tiny 0.04-code dark smudge (far below 8-code step floor) with sigma_grain=0.0:
        # Pre-fix dynamic min-max stretch blows 0.04 codes up by 25,575x -> 100% fake full-contrast votes;
        # Fixed canonical bucket scales by ~4.01x -> 0.16 codes -> strictly 0 false votes!
        y10_noiseless, _, _ = _make_marshall_occlusion_10bit(
            h, w, sigma_a=1.0, sigma_b=4.5, a_in_front=True, sigma_grain=0.0, seed=5502
        )
        y_norm01 = (y10_noiseless - float(y10_noiseless.min())) / max(
            float(y10_noiseless.max() - y10_noiseless.min()), 1e-6
        )
        y_sub_lsb = torch.from_numpy((16.0 + 0.04 * y_norm01).astype(np.float32))
        out_sub_lsb = fes.run_edge_blur_order(
            y_sub_lsb,
            ma_t,
            focus_map=None,
            sigma_grain=0.0,
            region_b_mask=mb_t,
            quantization_step=0.0,
        )
        self.assertEqual(
            out_sub_lsb.vote_share,
            0.0,
            f"Sub-LSB 0.04-code dark smudge falsely voted ({out_sub_lsb.vote_share:.3f})!",
        )
        self.assertLessEqual(float(out_sub_lsb.diagnostics["standalone_intensity_scale"]), 5.0)
        self.assertEqual(out_sub_lsb.diagnostics["standalone_range_bucket"], "float_8bit_0_255")

        # Negative control on exact same y_sub_lsb: applying the old dynamic min-max stretch WOULD falsely fire!
        y_old_stretched = (y_sub_lsb - y_sub_lsb.min()) / (y_sub_lsb.max() - y_sub_lsb.min()) * 1023.0
        out_neg_stretch = fes.run_edge_blur_order(
            y_old_stretched,
            ma_t,
            focus_map=None,
            sigma_grain=0.0,
            region_b_mask=mb_t,
            quantization_step=0.0,
        )
        self.assertGreater(
            out_neg_stretch.vote_share,
            0.3,
            "Negative control failed: old dynamic min-max stretch did not trigger false votes on sub-LSB dark frame!",
        )

        # --- Test B: Single hot-pixel outlier (10000.0) on [0, 1] clean Marshall occlusion ---
        y_01_clean = torch.from_numpy((y10_clean / 1023.0).astype(np.float32))
        y_01_hot = y_01_clean.clone()
        y_01_hot[4, 4] = 10000.0  # Single hot pixel far from seam x=112
        out_hot = fes.run_edge_blur_order(
            y_01_hot,
            ma_t,
            focus_map=None,
            sigma_grain=1.5 / 1023.0,
            region_b_mask=mb_t,
            quantization_step=0.0,
        )
        self.assertEqual(out_hot.diagnostics["standalone_range_bucket"], "float_unit_0_1")
        self.assertAlmostEqual(float(out_hot.diagnostics["standalone_intensity_scale"]), 1023.0, delta=1e-3)
        self.assertGreater(out_hot.vote_share, 0.2, f"Hot pixel collapsed vote_share to {out_hot.vote_share}")
        nz_hot = out_hot.order_vote[out_hot.order_vote != 0]
        right_hot = float((nz_hot == 1).float().mean().item())
        self.assertGreaterEqual(right_hot, 0.85, f"Hot pixel corrupted right-sign rate to {right_hot:.3f}")

        # Negative control (Rule 3): naive max-based scaling (intensity_range=10000.0) compresses signal & collapses votes!
        out_hot_naive_max = fes.run_edge_blur_order(
            y_01_hot,
            ma_t,
            focus_map=None,
            sigma_grain=1.5 / 1023.0,
            region_b_mask=mb_t,
            quantization_step=0.0,
            intensity_range=10000.0,
        )
        self.assertEqual(
            out_hot_naive_max.vote_share,
            0.0,
            "Negative control failed: naive max-based 10000.0 scaling did not collapse votes on hot-pixel frame!",
        )

        # --- Test C: Explicit intensity_range override + invalid value rejection ---
        y_dark_30 = torch.from_numpy((30.0 * y_norm01).astype(np.float32))
        out_explicit = fes.run_edge_blur_order(
            y_dark_30,
            ma_t,
            focus_map=None,
            sigma_grain=1.0,
            region_b_mask=mb_t,
            intensity_range=1023.0,
        )
        self.assertAlmostEqual(float(out_explicit.diagnostics["standalone_intensity_scale"]), 1.0, delta=1e-6)
        self.assertEqual(out_explicit.diagnostics["standalone_range_bucket"], "explicit_intensity_range")

        for bad_range in (0.0, -1.0, float("nan"), float("inf"), float("-inf")):
            with self.assertRaises(ValueError, msg=f"intensity_range={bad_range!r} must raise ValueError"):
                fes.run_edge_blur_order(
                    y_01_clean,
                    ma_t,
                    focus_map=None,
                    sigma_grain=1.5 / 1023.0,
                    region_b_mask=mb_t,
                    intensity_range=bad_range,
                )

        # --- Test D: Canonical [0, 1] / [0, 255] / [0, 1023] exact scale invariance preserved ---
        y_1023 = torch.from_numpy(y10_clean)
        y_255 = y_01_clean * 255.0
        o1 = fes.run_edge_blur_order(y_01_clean, ma_t, None, sigma_grain=1.5 / 1023.0, region_b_mask=mb_t)
        o255 = fes.run_edge_blur_order(y_255, ma_t, None, sigma_grain=1.5 * 255.0 / 1023.0, region_b_mask=mb_t)
        o1023 = fes.run_edge_blur_order(y_1023, ma_t, None, sigma_grain=1.5, region_b_mask=mb_t)

        self.assertEqual(o1.diagnostics["standalone_range_bucket"], "float_unit_0_1")
        self.assertEqual(o255.diagnostics["standalone_range_bucket"], "float_8bit_0_255")
        self.assertEqual(o1023.diagnostics["standalone_range_bucket"], "float_10bit_0_1023")
        self.assertGreater(o1.vote_share, 0.2)
        self.assertTrue(torch.equal(o1.order_vote, o1023.order_vote))
        self.assertTrue(torch.equal(o255.order_vote, o1023.order_vote))
        self.assertTrue(torch.allclose(o1.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True))
        self.assertTrue(torch.allclose(o255.sigma_edge, o1023.sigma_edge, atol=1e-3, equal_nan=True))

    # ------------------------------------------------------------------
    # M-10: GrabCut failure & area rejection visible (never silent pass)
    # ------------------------------------------------------------------

    def test_m10_grabcut_failure_visible_not_silently_swallowed(self) -> None:
        """M-10: cv2.grabCut error and area-bounds rejection must be visibly reported, never silently swallowed."""
        h, w = 160, 240
        place = {
            "place_id": "syn_room_m10",
            "category": "sharp_over_blurred_room",
            "sharp_roi_norm": [0.25, 0.20, 0.75, 0.80],
        }
        y10 = np.full((h, w), 360.0, dtype=np.float32)
        y10[32:128, 60:180] = 680.0
        bgr = cv2.cvtColor(np.clip(np.rint(y10 / 4.0), 0, 255).astype(np.uint8), cv2.COLOR_GRAY2BGR)

        expected_box = np.zeros((h, w), dtype=bool)
        expected_box[32:128, 60:180] = True

        # 1. Simulated cv2.error inside cv2.grabCut
        stderr_buf = io.StringIO()
        with mock.patch.object(cv2, "grabCut", side_effect=cv2.error("simulated grabcut failure")) as mock_gc:
            with contextlib.redirect_stderr(stderr_buf):
                ret = rfg._derive_fg_bg_masks_for_dof_place(place, y10, bgr, face_boxes=[])

        mock_gc.assert_called_once()
        self.assertGreaterEqual(len(ret), 4)
        mask_a, mask_b, exp_sign, mask_source = ret[0], ret[1], ret[2], ret[3]
        self.assertEqual(mask_a.shape, (h, w))
        self.assertEqual(mask_a.dtype, np.bool_)
        np.testing.assert_array_equal(mask_a, expected_box)
        np.testing.assert_array_equal(mask_b, ~mask_a)
        self.assertEqual(exp_sign, +1)
        self.assertIn(
            "grabcut_failed",
            mask_source,
            f"GrabCut cv2.error was silently swallowed in mask_source={mask_source!r}!",
        )
        stderr_txt = stderr_buf.getvalue()
        self.assertGreater(len(stderr_txt.strip()), 0, "GrabCut cv2.error emitted no warning to stderr!")
        self.assertIn("simulated grabcut failure", stderr_txt)
        if len(ret) >= 6:
            self.assertIs(ret[4], True)
            self.assertIn("grabcut_failed", str(ret[5]))

        # 2. Area-bounds rejection (GrabCut outputs all background -> fg_frac == 0.0 < 0.04)
        def _all_bg_grabcut(img, mask, rect, bgdModel, fgdModel, iterCount, mode=cv2.GC_INIT_WITH_RECT):
            mask[:, :] = cv2.GC_BGD
            return mask, bgdModel, fgdModel

        with mock.patch.object(cv2, "grabCut", side_effect=_all_bg_grabcut) as mock_gc_rej:
            ret_rej = rfg._derive_fg_bg_masks_for_dof_place(place, y10, bgr, face_boxes=[])

        mock_gc_rej.assert_called_once()
        mask_a_r, mask_b_r, _exp_r, mask_source_r = ret_rej[0], ret_rej[1], ret_rej[2], ret_rej[3]
        np.testing.assert_array_equal(mask_a_r, expected_box)
        np.testing.assert_array_equal(mask_b_r, ~mask_a_r)
        self.assertIn(
            "grabcut_rejected_frac_",
            mask_source_r,
            f"GrabCut area-bounds rejection was silently dropped in mask_source={mask_source_r!r}!",
        )

    # ------------------------------------------------------------------
    # M-20: Vectorized _compute_cells_from_edges equivalence + sparse doc
    # ------------------------------------------------------------------

    def test_m20_vectorized_cells_16px_exact_equivalence_and_sparse_doc(self) -> None:
        """M-20: Vectorized `_compute_cells_from_edges` matches independent naive reference cell-for-cell + sparse note."""
        rng = np.random.default_rng(202612)
        min_conf = bw.FOCUS_MIN_CONFIDENCE
        cell_px = bw.TD_CELL_PX

        for shape_idx, (h, w) in enumerate(((135, 135), (192, 256))):
            ch = (h + cell_px - 1) // cell_px
            cw = (w + cell_px - 1) // cell_px

            edge_mask = np.zeros((h, w), dtype=bool)
            edge_width = np.full((h, w), np.nan, dtype=np.float32)
            edge_conf = np.zeros((h, w), dtype=np.float32)

            def _seed_cell(
                cy: int,
                cx: int,
                n_pts: int,
                w_lo: float,
                w_hi: float,
                c_lo: float = 0.5,
                c_hi: float = 0.95,
                bimodal: bool = False,
            ) -> None:
                y0, y1 = cy * cell_px, min(h, (cy + 1) * cell_px)
                x0, x1 = cx * cell_px, min(w, (cx + 1) * cell_px)
                area = (y1 - y0) * (x1 - x0)
                k = min(n_pts, area)
                flat_idx = rng.choice(area, size=k, replace=False)
                ys = y0 + flat_idx // (x1 - x0)
                xs = x0 + flat_idx % (x1 - x0)
                edge_mask[ys, xs] = True
                if bimodal and k >= 4:
                    half = k // 2
                    ws = np.concatenate(
                        [
                            rng.uniform(w_lo, w_lo + 0.15, size=half),
                            rng.uniform(w_hi - 0.15, w_hi, size=k - half),
                        ]
                    )
                else:
                    ws = rng.uniform(w_lo, w_hi, size=k)
                edge_width[ys, xs] = ws.astype(np.float32)
                edge_conf[ys, xs] = rng.uniform(c_lo, c_hi, size=k).astype(np.float32)

            # 1) Dense sharp cell (cy=2, cx=2) adjacent to sparse blurred center cell (cy=2, cx=3):
            #    directly stresses the `n_center` neighbor spatial-weight cap!
            _seed_cell(2, 2, n_pts=40, w_lo=0.8, w_hi=1.1, c_lo=0.85, c_hi=0.95)
            _seed_cell(2, 3, n_pts=3, w_lo=5.4, w_hi=5.7, c_lo=0.80, c_hi=0.90)

            # 2) Empty center cell (cy=5, cx=2) with neighbors totaling >= 4 edges (n_center == 0 path)
            _seed_cell(5, 1, n_pts=5, w_lo=2.0, w_hi=2.5)
            _seed_cell(4, 2, n_pts=6, w_lo=2.3, w_hi=2.9)

            # 3) Isolated single-chunk cell (len(chunks) == 1): valid (n=6) vs below min_edges (n=3)
            _seed_cell(0, 6, n_pts=6, w_lo=3.0, w_hi=3.0)  # zero spread constant-width cell
            _seed_cell(0, 0, n_pts=3, w_lo=1.5, w_hi=2.0)  # below min_edges=4 -> must stay unknown

            # 4) Bimodal cell exercising half-IQR > MAD spread branch
            _seed_cell(4, 5, n_pts=14, w_lo=1.0, w_hi=6.0, bimodal=True)

            # 5) Low-confidence cell (c_cell < min_conf -> must stay unknown)
            _seed_cell(6, 6, n_pts=10, w_lo=2.0, w_hi=2.4, c_lo=0.05, c_hi=0.20)

            # 6) Partial-edge bottom-right border cells (critical on 135x135 where last row/col is 7 px wide!)
            _seed_cell(ch - 1, cw - 1, n_pts=5, w_lo=4.0, w_hi=4.8)
            _seed_cell(ch - 1, cw - 2, n_pts=6, w_lo=3.8, w_hi=4.4)
            _seed_cell(ch - 2, cw - 1, n_pts=6, w_lo=4.2, w_hi=4.9)

            # 7) Non-finite luma cell & cell_allowed mask
            luma_finite = np.ones((h, w), dtype=bool)
            luma_finite[cell_px * 3 : cell_px * 4, cell_px * 4 : cell_px * 5] = False
            _seed_cell(3, 4, n_pts=8, w_lo=2.0, w_hi=2.5)  # inside non-finite luma cell -> must stay unknown

            cell_allowed = np.ones((ch, cw), dtype=bool)
            cell_allowed[7, 0] = False
            _seed_cell(7, 0, n_pts=8, w_lo=1.2, w_hi=1.6)

            # Piece labels spanning 3 pieces (including mixed cells & partial border)
            yy, xx = np.mgrid[0:h, 0:w]
            piece_labels = np.where(xx < w // 3, 1, np.where(yy < h // 2, 2, 3)).astype(np.int32)
            # Put a diagonal mixed boundary through cell (2, 3) to test target-piece filtering!
            piece_labels[32:48, 48:58] = 1
            piece_labels[32:48, 58:64] = 2

            sharpest_px = 0.95

            # Mandatory in-test negative control (Rule 3): prove `n_center` cap actually shifts cell (2, 3)!
            ref_capped = _naive_cells_from_edges_reference(
                edge_width, edge_conf, edge_mask, cell_px, sharpest_px, min_conf,
                luma_finite=luma_finite, piece_labels=None, cell_allowed=cell_allowed, apply_center_cap=True,
            )
            ref_uncapped = _naive_cells_from_edges_reference(
                edge_width, edge_conf, edge_mask, cell_px, sharpest_px, min_conf,
                luma_finite=luma_finite, piece_labels=None, cell_allowed=cell_allowed, apply_center_cap=False,
            )
            self.assertTrue(bool(ref_capped["valid"][2, 3]) and bool(ref_uncapped["valid"][2, 3]))
            self.assertGreater(
                float(ref_capped["width_px"][2, 3] - ref_uncapped["width_px"][2, 3]),
                1.0,
                "Negative control failed: n_center cap must meaningfully protect sparse blurred center (2,3)!",
            )

            # Exact cell-by-cell comparison in BOTH unlabeled AND labeled modes
            for mode_lbl, pl_arg in (("unlabeled", None), ("labeled", piece_labels)):
                got = bw._compute_cells_from_edges(
                    edge_width,
                    edge_conf,
                    edge_mask,
                    cell_px,
                    sharpest_px,
                    min_conf,
                    luma_finite=luma_finite,
                    piece_labels=pl_arg,
                    cell_allowed=cell_allowed,
                )
                ref = _naive_cells_from_edges_reference(
                    edge_width,
                    edge_conf,
                    edge_mask,
                    cell_px,
                    sharpest_px,
                    min_conf,
                    luma_finite=luma_finite,
                    piece_labels=pl_arg,
                    cell_allowed=cell_allowed,
                )
                ctx = f"shape={(h, w)}, mode={mode_lbl}"
                self.assertEqual(got.cell_px, cell_px)
                np.testing.assert_array_equal(got.valid, ref["valid"], err_msg=f"valid mismatch ({ctx})")
                np.testing.assert_array_equal(got.edge_count, ref["edge_count"], err_msg=f"edge_count mismatch ({ctx})")
                for fld in ("width_px", "spread_px", "confidence", "relative_width", "excess_width_px"):
                    np.testing.assert_allclose(
                        getattr(got, fld),
                        ref[fld],
                        rtol=0.0,
                        atol=1e-5,
                        equal_nan=True,
                        err_msg=f"{fld} mismatch ({ctx})",
                    )
                # Ensure test exercised non-trivial valid & unknown cells
                self.assertGreater(int(got.valid.sum()), 5, f"Too few valid cells ({ctx})")
                self.assertGreater(int((~got.valid).sum()), 5, f"Too few unknown cells ({ctx})")
                self.assertFalse(bool(got.valid[3, 4]), f"Non-finite luma cell (3,4) must stay unknown ({ctx})")
                self.assertFalse(bool(got.valid[7, 0]), f"Disallowed cell (7,0) must stay unknown ({ctx})")

        # Verify `compute_blur_width_sparse` docstring + diagnostics["sparse_implementation_note"]
        img_sp = _make_vertical_edge_strip(128, 192, sigma=2.0)
        om_sp = np.zeros((128, 192), dtype=bool)
        om_sp[32:96, 94:98] = True
        res_sp = bw.compute_blur_width_sparse(img_sp, outline_mask=om_sp, sigma_noise=1.5)
        self.assertIn(
            "sparse_implementation_note",
            res_sp.diagnostics,
            "compute_blur_width_sparse missing diagnostics['sparse_implementation_note']!",
        )
        note = res_sp.diagnostics["sparse_implementation_note"]
        self.assertIsInstance(note, str)
        self.assertGreater(len(note.strip()), 20)
        note_lc = note.lower()
        self.assertTrue(
            ("cpu" in note_lc) and (("full-frame" in note_lc) or ("full frame" in note_lc)),
            f"sparse_implementation_note must describe CPU full-frame reference: {note!r}",
        )
        self.assertTrue(
            (("gpu" in note_lc) or ("hlsl" in note_lc)) and (("tile" in note_lc) or ("indirect" in note_lc)),
            f"sparse_implementation_note must distinguish GPU tile-local/indirect-dispatch design: {note!r}",
        )
        sp_doc_lc = (bw.compute_blur_width_sparse.__doc__ or "").lower()
        self.assertTrue(
            ("cpu" in sp_doc_lc) and (("gpu" in sp_doc_lc) or ("hlsl" in sp_doc_lc)),
            "compute_blur_width_sparse docstring must document CPU full-frame vs GPU tile-local split",
        )

        # Verify M-20 consumer cache / vectorized tile median determinism across repeated calls on one BlurWidthResult
        y10_m, ma_m, mb_m = _make_marshall_occlusion_10bit(160, 224, sigma_a=1.0, sigma_b=4.5, a_in_front=True)
        bw_shared = bw.compute_blur_width(y10_m, sigma_noise=1.5, piece_labels=np.where(ma_m, 1, 2).astype(np.int32))
        y_t = torch.from_numpy(y10_m)
        ma_t = torch.from_numpy(ma_m)
        mb_t = torch.from_numpy(mb_m)
        ebo1 = fes.run_edge_blur_order(y_t, ma_t, focus_map=bw_shared, sigma_grain=1.5, region_b_mask=mb_t)
        ebo2 = fes.run_edge_blur_order(y_t, ma_t, focus_map=bw_shared, sigma_grain=1.5, region_b_mask=mb_t)
        self.assertGreater(ebo1.vote_share, 0.2)
        self.assertTrue(torch.equal(ebo1.order_vote, ebo2.order_vote))
        self.assertTrue(torch.allclose(ebo1.order_confidence, ebo2.order_confidence, equal_nan=True))
        self.assertTrue(torch.allclose(ebo1.sigma_edge, ebo2.sigma_edge, equal_nan=True))
        fs1 = fes.run_focus_split(bw_shared, owner_labels=torch.where(ma_t, 1, 2))
        rim1 = fes.export_front_optical_rim_width(bw_shared, front_mask=ma_t, out_hw=(160, 224))
        self.assertTrue(torch.isfinite(fs1.split_vote).all())
        self.assertTrue(torch.isfinite(rim1).all())

    # ------------------------------------------------------------------
    # L-01: Active-tile sparse recall denominator includes missed full edges
    # ------------------------------------------------------------------

    def test_l01_sparse_recall_denominator_includes_missed_full_edges(self) -> None:
        """L-01: `compute_sparse_active_tile_mask` & denominator count ALL full edges inside active tiles."""
        # 1. Non-multiple geometry (135 x 193) with interior + partial bottom-right active tiles
        h, w, tile_px = 135, 193, 16
        outline_mask = np.zeros((h, w), dtype=bool)
        outline_mask[20, 35] = True  # tile (ty=1, tx=2) -> [16:32, 32:48]
        outline_mask[134, 192] = True  # partial tile (ty=8, tx=12) -> [128:135, 192:193]

        expected_active = np.zeros((h, w), dtype=bool)
        expected_active[16:32, 32:48] = True
        expected_active[128:135, 192:193] = True

        if _ENTRY39_MOD is not None:
            self.assertTrue(
                hasattr(_ENTRY39_MOD, "compute_sparse_active_tile_mask"),
                "entry39_verify_all missing compute_sparse_active_tile_mask(outline_mask, tile_px=16)!",
            )
            active_mask = _ENTRY39_MOD.compute_sparse_active_tile_mask(outline_mask, tile_px=tile_px)
        else:
            sub_res = _run_entry39_in_clean_cpu_subproc(
                f"""
import numpy as np
om = np.zeros(({h}, {w}), dtype=bool)
om[20, 35] = True
om[134, 192] = True
am = e39.compute_sparse_active_tile_mask(om, tile_px={tile_px})
print(json.dumps({{
    "shape": list(am.shape),
    "dtype": str(am.dtype),
    "sum": int(am.sum()),
    "tile1_all": bool(am[16:32, 32:48].all()),
    "partial_all": bool(am[128:135, 192:193].all()),
    "outside_any": bool(am[0:16, :].any() or am[32:128, :].any()),
}}))
"""
            )
            self.assertEqual(sub_res["shape"], [h, w])
            self.assertEqual(sub_res["dtype"], "bool")
            self.assertEqual(sub_res["sum"], int(expected_active.sum()))
            self.assertTrue(sub_res["tile1_all"])
            self.assertTrue(sub_res["partial_all"])
            self.assertFalse(sub_res["outside_any"])
            active_mask = expected_active

        self.assertEqual(active_mask.shape, (h, w))
        self.assertEqual(active_mask.dtype, np.bool_)
        np.testing.assert_array_equal(active_mask, expected_active)

        # 2. Verify active-tile mask matches `blur_width.compute_blur_width_sparse` active-tile pixels on real image
        img = _make_vertical_edge_strip(h, w, sigma=2.0)
        om_edge = np.zeros((h, w), dtype=bool)
        om_edge[32:104, 95:98] = True  # Vertical edge at x=96 inside active 16x16 tiles
        if _ENTRY39_MOD is not None:
            active_edge_tiles = _ENTRY39_MOD.compute_sparse_active_tile_mask(om_edge, tile_px=16)
        else:
            # Recompute identically using verified helper semantics
            active_edge_tiles = np.zeros((h, w), dtype=bool)
            for ty in range((h + 15) // 16):
                y0, y1 = ty * 16, min(h, (ty + 1) * 16)
                for tx in range((w + 15) // 16):
                    x0, x1 = tx * 16, min(w, (tx + 1) * 16)
                    if np.any(om_edge[y0:y1, x0:x1]):
                        active_edge_tiles[y0:y1, x0:x1] = True

        res_full = bw.compute_blur_width(img, sigma_noise=1.5)
        res_sp = bw.compute_blur_width_sparse(img, outline_mask=om_edge, sigma_noise=1.5)
        self.assertFalse(
            bool(np.any(res_sp.edges.edge_mask & (~active_edge_tiles))),
            "Sparse valid edges appeared outside compute_sparse_active_tile_mask!",
        )
        self.assertFalse(
            bool(np.any(res_sp.edges.candidate_edge_mask & (~active_edge_tiles))),
            "Sparse candidate edges appeared outside compute_sparse_active_tile_mask!",
        )
        self.assertGreater(int((res_full.edges.edge_mask & active_edge_tiles).sum()), 20)

        # 3. Direct recall-denominator test & MANDATORY NEGATIVE CONTROL (Rule 3):
        # Construct an active-tile scenario where `res_full` detects 20 valid edges inside active 16x16 tiles,
        # while `rs` detects only 10 of them and completely misses the other 10 (neither edge_mask nor candidate_edge_mask),
        # plus 40 full edges strictly outside active tiles (which must NOT enter the denominator).
        full_edges = np.zeros((h, w), dtype=bool)
        sp_edges = np.zeros((h, w), dtype=bool)
        sp_cand = np.zeros((h, w), dtype=bool)

        # 10 overlapping valid edges inside active tile [16:32, 32:48]
        full_edges[18:28, 36] = True
        sp_edges[18:28, 36] = True
        sp_cand[18:28, 36] = True
        # 10 missed full valid edges ALSO inside the exact same active tile [16:32, 32:48]
        full_edges[18:28, 42] = True
        # 40 full edges strictly outside active tiles
        full_edges[40:80, 100] = True

        both_e = full_edges & sp_edges
        denom_fixed = int((full_edges & active_mask).sum())
        recall_fixed = float(both_e.sum()) / float(max(1, denom_fixed))

        # Old buggy denominator masks full edges by `(sp_edges | sp_cand)`, dropping all 10 missed edges!
        denom_buggy = int((full_edges & (sp_edges | sp_cand)).sum())
        recall_buggy = float(both_e.sum()) / float(max(1, denom_buggy))

        self.assertEqual(denom_fixed, 20)
        self.assertAlmostEqual(recall_fixed, 0.50, places=4)
        self.assertEqual(
            denom_buggy,
            10,
            "Negative control failed: buggy denominator must drop missed full edges inside active tiles!",
        )
        self.assertAlmostEqual(
            recall_buggy,
            1.00,
            places=4,
            msg="Negative control failed: buggy denominator must inflate 50% recall to 100%!",
        )
        self.assertGreater(denom_fixed, denom_buggy)
        self.assertLess(recall_fixed, recall_buggy)

        # 4. Static AST check on `entry39_verify_all.py:run_part3_sparse_cost`:
        # Must call `compute_sparse_active_tile_mask`, report `sparse_recall_vs_full_in_active_tiles`,
        # and NOT use `candidate_edge_mask` inside `run_part3_sparse_cost` for `full_valid_edges_in_active_tiles`!
        e39_src = (_RESULTS_FG_DIR / "entry39_verify_all.py").read_text(encoding="utf-8")
        tree_e39 = ast.parse(e39_src)
        part3_node: Optional[ast.FunctionDef] = None
        for node in ast.walk(tree_e39):
            if isinstance(node, ast.FunctionDef) and node.name == "run_part3_sparse_cost":
                part3_node = node
                break
        self.assertIsNotNone(part3_node, "run_part3_sparse_cost not found in entry39_verify_all.py")
        assert part3_node is not None

        calls_active_helper = False
        has_recall_key = False
        uses_candidate_in_part3 = False
        for node in _iter_non_docstring_nodes(part3_node):
            if isinstance(node, ast.Call):
                fn_name = (
                    node.func.id
                    if isinstance(node.func, ast.Name)
                    else (node.func.attr if isinstance(node.func, ast.Attribute) else "")
                )
                if fn_name == "compute_sparse_active_tile_mask":
                    calls_active_helper = True
            elif isinstance(node, ast.Constant) and node.value == "sparse_recall_vs_full_in_active_tiles":
                has_recall_key = True
            elif isinstance(node, ast.Attribute) and node.attr == "candidate_edge_mask":
                uses_candidate_in_part3 = True

        self.assertTrue(
            calls_active_helper,
            "run_part3_sparse_cost must use compute_sparse_active_tile_mask(om_mask, tile_px=16)!",
        )
        self.assertTrue(
            has_recall_key,
            "run_part3_sparse_cost must emit 'sparse_recall_vs_full_in_active_tiles'!",
        )
        self.assertFalse(
            uses_candidate_in_part3,
            "run_part3_sparse_cost must NOT mask full edges by rs.edges.candidate_edge_mask!",
        )

    # ------------------------------------------------------------------
    # Pre-GPU Regression Audit Fixes: H1, H2, H3, M1, M2, M3, M4, L3, L4
    # ------------------------------------------------------------------

    def test_h1_vram_hygiene_and_cleanup_contract(self) -> None:
        """H1: Per-case VRAM cleanup clears `bw_res._torch_view_cache`, calls `gc.collect` & `cuda.empty_cache`,
        and `main()` streams/releases each case before `run_l12_ground_truth_hook`."""
        y10, mask_a, mask_b = _make_marshall_occlusion_10bit(
            160, 224, sigma_a=1.0, sigma_b=4.5, a_in_front=True, sigma_grain=1.5, seed=9101
        )
        bgr = cv2.cvtColor(np.clip(np.rint(y10 / 4.0), 0, 255).astype(np.uint8), cv2.COLOR_GRAY2BGR)
        case = {
            "case_id": "syn_h1_vram",
            "scene_kind": "synthetic_marshall_2x2",
            "y10": y10,
            "bgr": bgr,
            "sigma_noise": 1.5,
            "mask_a": mask_a,
            "mask_b": mask_b,
            "motion_xy": None,
            "motion_trust": None,
            "expected_front_sign": +1,
            "face_bin": None,
        }

        captured_bw: List[Any] = []
        orig_compute = bw.compute_blur_width

        def _capture_bw(*args: Any, **kwargs: Any) -> Any:
            res = orig_compute(*args, **kwargs)
            captured_bw.append(res)
            return res

        # 1. Verify CPU path clears bw_res._torch_view_cache and calls gc.collect()
        with mock.patch.object(bw, "compute_blur_width", side_effect=_capture_bw), mock.patch.object(
            gc, "collect", wraps=gc.collect
        ) as mock_gc:
            row, ov_np, sw_np = rfg.evaluate_single_case(
                case,
                bw_mod=bw,
                fes_mod=fes,
                fos_mod=fos,
                device=torch.device("cpu"),
                torch_mod=torch,
            )
        self.assertEqual(len(captured_bw), 1)
        self.assertEqual(
            getattr(captured_bw[0], "_torch_view_cache", None),
            {},
            "evaluate_single_case must clear bw_res._torch_view_cache in finally!",
        )
        self.assertGreaterEqual(mock_gc.call_count, 1, "evaluate_single_case must call gc.collect() in finally!")
        self.assertEqual(row["case_id"], "syn_h1_vram")
        self.assertEqual(ov_np.shape, (160, 224))
        self.assertEqual(sw_np.shape, (160, 224))

        # 2. Verify CUDA-typed device branch invokes torch_mod.cuda.empty_cache() (100% pure CPU proxy, zero CUDA!)
        class _FakeCudaDevice:
            type = "cuda"

        class _CpuTensorProxy:
            def __init__(self, t: torch.Tensor) -> None:
                self._t = t

            def to(self, _dev: Any) -> torch.Tensor:
                return self._t

        empty_cache_calls: List[int] = []

        class _FakeCudaMod:
            @staticmethod
            def empty_cache() -> None:
                empty_cache_calls.append(1)

        class _FakeTorchMod:
            cuda = _FakeCudaMod()

            @staticmethod
            def from_numpy(arr: np.ndarray) -> _CpuTensorProxy:
                return _CpuTensorProxy(torch.from_numpy(arr))

        row_c, _, _ = rfg.evaluate_single_case(
            case,
            bw_mod=bw,
            fes_mod=fes,
            fos_mod=fos,
            device=_FakeCudaDevice(),
            torch_mod=_FakeTorchMod(),
        )
        self.assertEqual(len(empty_cache_calls), 1, "evaluate_single_case must invoke torch.cuda.empty_cache() for cuda device!")
        self.assertEqual(row_c["case_id"], "syn_h1_vram")

        # 3. Verify static AST structure in main(): streaming case.clear() + empty_cache() before run_l12_ground_truth_hook
        rfg_src = (_RESULTS_FG_DIR / "run_focus_group_eval.py").read_text(encoding="utf-8")
        tree = ast.parse(rfg_src)
        main_node = next(n for n in ast.walk(tree) if isinstance(n, ast.FunctionDef) and n.name == "main")
        empty_cache_lines: List[int] = []
        l12_call_lines: List[int] = []
        case_clear_found = False
        for node in _iter_non_docstring_nodes(main_node):
            if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
                if node.func.attr == "empty_cache":
                    empty_cache_lines.append(getattr(node, "lineno", -1))
                elif node.func.attr == "clear" and isinstance(node.func.value, ast.Name) and node.func.value.id == "case":
                    case_clear_found = True
            elif isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "run_l12_ground_truth_hook":
                l12_call_lines.append(getattr(node, "lineno", -1))
        self.assertTrue(case_clear_found, "main() must explicitly release per-case 4K buffers via case.clear()")
        self.assertTrue(
            bool(empty_cache_lines) and bool(l12_call_lines) and min(empty_cache_lines) < min(l12_call_lines),
            "main() must call torch.cuda.empty_cache() BEFORE run_l12_ground_truth_hook!",
        )

    def test_h2_nan_motion_preserved_and_abstains_in_eval(self) -> None:
        """H2: `run_focus_group_eval` preserves `NaN` / low-trust motion (never coerces to 0.0) so 11b/11c abstain."""
        h, w = 160, 224
        # 1. Helper unit check: full-res AND coarse 16-px motion with NaN & low-trust blocks
        m_full = np.zeros((2, h, w), dtype=np.float32)
        m_full[0, :, :] = 4.0
        m_full[:, :, w // 2 - 8 : w // 2 + 8] = np.nan
        t_full = np.ones((h, w), dtype=np.float32)
        t_full[:32, :32] = 0.25  # low trust (< 0.5)
        out_full = rfg._prepare_motion_full_preserve_nan(m_full, t_full, h, w)
        self.assertEqual(out_full.shape, (2, h, w))
        self.assertTrue(np.isnan(out_full[:, :, w // 2]).all(), "NaN seam in full-res motion was coerced to finite!")
        self.assertTrue(np.isnan(out_full[:, :32, :32]).all(), "Low-trust (<0.5) block was NOT masked to NaN!")
        self.assertTrue(np.isfinite(out_full[:, 64:128, 16:48]).all(), "Valid neighbors were poisoned by NaN!")
        np.testing.assert_allclose(out_full[0, 64:128, 16:48], 4.0, atol=1e-5)

        gh, gw = (h + 15) // 16, (w + 15) // 16
        m_coarse = np.zeros((2, gh, gw), dtype=np.float32)
        m_coarse[0, :, :] = 3.0
        m_coarse[:, :, gw // 2] = np.nan
        t_coarse = np.ones((gh, gw), dtype=np.float32)
        t_coarse[0, 0] = 0.1
        out_coarse = rfg._prepare_motion_full_preserve_nan(m_coarse, t_coarse, h, w, block_px=16)
        self.assertEqual(out_coarse.shape, (2, h, w))
        c0 = (gw // 2) * 16
        self.assertTrue(
            np.isnan(out_coarse[:, :, c0 : min(w, c0 + 16)]).all(),
            "Coarse NaN cell was coerced to 0.0 during upsampling!",
        )
        self.assertTrue(np.isnan(out_coarse[:, :16, :16]).all(), "Coarse low-trust cell was NOT masked to NaN!")
        # Valid neighbor cell right next to the NaN column must stay cleanly at 3.0 (zero pull toward 0.0!)
        self.assertTrue(np.isfinite(out_coarse[0, 32:128, c0 - 16 : c0]).all())
        np.testing.assert_allclose(out_coarse[0, 32:128, c0 - 16 : c0], 3.0, atol=1e-5)

        # 2. Real-seam end-to-end test via evaluate_single_case with mandatory static negative control (Rule 3)
        y10, mask_a, mask_b = _make_marshall_occlusion_10bit(
            h, w, sigma_a=1.0, sigma_b=4.5, a_in_front=True, sigma_grain=1.5, seed=9202
        )
        bgr = cv2.cvtColor(np.clip(np.rint(y10 / 4.0), 0, 255).astype(np.uint8), cv2.COLOR_GRAY2BGR)
        base_case = {
            "case_id": "syn_h2",
            "scene_kind": "synthetic_marshall_2x2",
            "y10": y10,
            "bgr": bgr,
            "sigma_noise": 1.5,
            "mask_a": mask_a,
            "mask_b": mask_b,
            "expected_front_sign": +1,
            "face_bin": None,
        }

        # Negative control: static finite trusted motion (0.0, 0.0) votes actively & accurately!
        c_static = dict(base_case, motion_xy=np.zeros((2, gh, gw), dtype=np.float32), motion_trust=np.ones((gh, gw), dtype=np.float32))
        row_static, _, _ = rfg.evaluate_single_case(
            c_static, bw_mod=bw, fes_mod=fes, fos_mod=fos, device=torch.device("cpu"), torch_mod=torch
        )
        self.assertGreater(row_static["vote_rate_pct"], 25.0, "Static trusted control failed to vote!")
        self.assertGreaterEqual(float(row_static["right_rate_pct"]), 85.0)

        # Test A: NaN motion across the whole frame -> MUST abstain 100% (NEVER coerced to 0.0!)
        c_nan = dict(base_case, motion_xy=np.full((2, gh, gw), np.nan, dtype=np.float32), motion_trust=None)
        row_nan, ov_nan, _ = rfg.evaluate_single_case(
            c_nan, bw_mod=bw, fes_mod=fes, fos_mod=fos, device=torch.device("cpu"), torch_mod=torch
        )
        self.assertEqual(row_nan["voted_px"], 0, f"NaN motion was coerced to 0.0 and falsely voted ({row_nan['voted_px']} px)!")
        self.assertEqual(row_nan["sharp_pixel_pos_px"] + row_nan["sharp_pixel_neg_px"], 0)
        self.assertTrue(np.isfinite(ov_nan).all())

        # Test B: Finite 0.0 motion with untrusted motion_trust=0.1 -> MUST also abstain 100%!
        c_lowt = dict(
            base_case,
            motion_xy=np.zeros((2, gh, gw), dtype=np.float32),
            motion_trust=np.full((gh, gw), 0.1, dtype=np.float32),
        )
        row_lowt, _, _ = rfg.evaluate_single_case(
            c_lowt, bw_mod=bw, fes_mod=fes, fos_mod=fos, device=torch.device("cpu"), torch_mod=torch
        )
        self.assertEqual(
            row_lowt["voted_px"],
            0,
            f"Untrusted motion_trust=0.1 bypassed Gate 4 and falsely voted ({row_lowt['voted_px']} px)!",
        )

    def test_h3_sibling_sheet_scripts_zero_hardcoded_frame0_and_k_resolution(self) -> None:
        """H3: Sibling sweep bans hardcoded `_0.pt` & `_0_3.0_0.04...` in BOTH `blur_width_sheet.py` and `focus_face_sheet.py`."""
        # 1. Static AST ban in BOTH sibling sheet scripts (excluding docstrings)
        for fname in ("blur_width_sheet.py", "focus_face_sheet.py"):
            src = (_INPUTS_DIR / fname).read_text(encoding="utf-8")
            tree = ast.parse(src)
            for node in _iter_non_docstring_nodes(tree):
                if isinstance(node, ast.Constant) and isinstance(node.value, str):
                    self.assertNotIn(
                        "_0.pt",
                        node.value,
                        f"{fname}:{getattr(node, 'lineno', '?')} still hardcodes `_0.pt`!",
                    )
                    self.assertNotIn(
                        "_0_3.0_0.04_3.0_0.03_24_1.5.pt",
                        node.value,
                        f"{fname}:{getattr(node, 'lineno', '?')} still hardcodes T2_v5 `_0_` filename!",
                    )

        # 2. Functional exact film-frame k resolution in focus_face_sheet
        place = {"id": "Jockey_247", "start_frame": 247, "spacing": 5, "group": "races", "width": 64, "height": 48}
        self.assertEqual(ffs.resolve_race_film_k(place, 247), 0)
        self.assertEqual(ffs.resolve_race_film_k(place, 252), 1)
        self.assertEqual(ffs.resolve_race_film_k(place, 242), -1)
        with self.assertRaises(ValueError):
            ffs.resolve_race_film_k(place, 249)

        om1, k_om1 = ffs.resolve_owner_map_path(place, 252, owner_maps_dir="D:/dummy_om")
        self.assertEqual(k_om1, 1)
        self.assertEqual(os.path.basename(om1), "Jockey_247_1.pt")
        t2_1, k_t21 = ffs.resolve_t2_mask_path(place, 252, t2_dir="D:/dummy_t2")
        self.assertEqual(k_t21, 1)
        self.assertEqual(os.path.basename(t2_1), "T2_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt")

        # 3. Verify _compute_motion_blur_leakage_probe fails closed without frame_idx/place AND resolves k=1 (not k=0!)
        dummy_fm = {
            "in_focus": np.ones((3, 4), dtype=np.float32),
            "confidence": np.ones((3, 4), dtype=np.float32),
            "valid": np.ones((3, 4), dtype=bool),
            "gh": 3,
            "gw": 4,
            "block_px": 16,
        }
        with self.assertRaises(ValueError):
            ffs._compute_motion_blur_leakage_probe("Jockey_247", 64, 48, dummy_fm)

        with tempfile.TemporaryDirectory() as tmpdir:
            # Put ONLY k=1 T2_v5 file in tmpdir (NO k=0 file!)
            t2_half = np.zeros((24, 32), dtype=np.int32)
            t2_half[4:12, 4:16] = 1
            k1_t2_path = os.path.join(tmpdir, "T2_v5_Jockey_247_1_3.0_0.04_3.0_0.03_24_1.5.pt")
            torch.save(torch.from_numpy(t2_half), k1_t2_path)
            probe_k1 = ffs._compute_motion_blur_leakage_probe(
                "Jockey_247", 64, 48, dummy_fm, owner_maps_dir=tmpdir, repair_fld_dir=tmpdir, place=place, frame_idx=252
            )
            self.assertEqual(probe_k1["film_k"], 1)
            self.assertEqual(probe_k1["thing_labels_T2_v5"]["status"], "ok")
            self.assertEqual(os.path.basename(probe_k1["thing_labels_T2_v5"]["source"]), os.path.basename(k1_t2_path))
            # Negative control: requesting frame_idx=247 (k=0) MUST report missing k=0 (never load k=1!)
            probe_k0 = ffs._compute_motion_blur_leakage_probe(
                "Jockey_247", 64, 48, dummy_fm, owner_maps_dir=tmpdir, repair_fld_dir=tmpdir, place=place, frame_idx=247
            )
            self.assertEqual(probe_k0["film_k"], 0)
            self.assertIn("unavailable", probe_k0["thing_labels_T2_v5"]["status"])

            # 4. Verify blur_width_sheet.load_place_motion resolves k=1 (and rejects missing k=0!)
            om_k1_path = os.path.join(tmpdir, "Jockey_247_1.pt")
            va_k1 = torch.full((2, 24, 32), 5.0, dtype=torch.float32)
            vb_k1 = torch.full((2, 24, 32), -5.0, dtype=torch.float32)
            torch.save({"va": va_k1, "vb": vb_k1}, om_k1_path)

            if _BWS_MOD is not None:
                v_k1, _, info_k1 = _BWS_MOD.load_place_motion(place, 252, owner_maps_dir=tmpdir)
                self.assertEqual(info_k1["motion_k"], 1)
                self.assertEqual(os.path.basename(info_k1["motion_file"]), "Jockey_247_1.pt")
                np.testing.assert_allclose(v_k1, 2.0, atol=1e-5)
                with self.assertRaises(FileNotFoundError):
                    _BWS_MOD.load_place_motion(place, 247, owner_maps_dir=tmpdir)
            else:
                env = dict(os.environ)
                env["CUDA_VISIBLE_DEVICES"] = "-1"
                env["ME_DEV"] = "cpu"
                env["PYTHONDONTWRITEBYTECODE"] = "1"
                code = (
                    f"import json, os, sys; sys.path.insert(0, {str(_INPUTS_DIR)!r}); "
                    f"import blur_width_sheet as bws; "
                    f"place={place!r}; tmpdir={tmpdir!r}; "
                    f"v1, _, info1 = bws.load_place_motion(place, 252, owner_maps_dir=tmpdir); "
                    f"fnf=False\n"
                    f"try:\n"
                    f"    bws.load_place_motion(place, 247, owner_maps_dir=tmpdir)\n"
                    f"except FileNotFoundError:\n"
                    f"    fnf=True\n"
                    f"print(json.dumps({{'k': info1['motion_k'], 'f': os.path.basename(info1['motion_file']), 'vmean': float(v1.mean()), 'fnf': fnf}}))"
                )
                proc = subprocess.run([sys.executable, "-I", "-B", "-c", code], env=env, capture_output=True, text=True, check=True)
                res_bws = json.loads(proc.stdout.strip().splitlines()[-1])
                self.assertEqual(res_bws["k"], 1)
                self.assertEqual(res_bws["f"], "Jockey_247_1.pt")
                self.assertAlmostEqual(res_bws["vmean"], 2.0, places=4)
                self.assertTrue(res_bws["fnf"])

    def test_m1_piece_spread_missing_or_nan_fails_closed_inf(self) -> None:
        """M1: `_extract_piece_spread_px` returns `+inf` (never `0.0`) on missing/NaN/negative spread, failing closed."""
        class _StubPiece:
            def __init__(self, spread_px: Any) -> None:
                self.spread_px = spread_px

        self.assertTrue(math.isinf(fes._extract_piece_spread_px(None, 1)))
        self.assertTrue(math.isinf(fes._extract_piece_spread_px({}, 1)))
        self.assertTrue(math.isinf(fes._extract_piece_spread_px({1: _StubPiece(None)}, 1)))
        self.assertTrue(math.isinf(fes._extract_piece_spread_px({1: _StubPiece(float("nan"))}, 1)))
        self.assertTrue(math.isinf(fes._extract_piece_spread_px({1: _StubPiece(-0.25)}, 1)))
        self.assertTrue(math.isinf(fes._extract_piece_spread_px({1: _StubPiece(float("inf"))}, 1)))
        self.assertEqual(fes._extract_piece_spread_px({1: _StubPiece(0.0)}, 1), 0.0)
        self.assertEqual(fes._extract_piece_spread_px({1: _StubPiece(1.25)}, 1), 1.25)

        # Real-seam test: standalone 11b with mid-vs-heavy defocus (3.5 vs 7.0 px, where tx_sharp is False!)
        # If piece_stats[1].spread_px is corrupted to NaN, M1 fails closed to +inf -> abstains cleanly (0 votes, 0 NaN);
        # Negative control on the exact same input with valid finite piece_stats votes actively!
        y10, mask_a, mask_b = _make_marshall_occlusion_10bit(
            160, 224, sigma_a=3.5, sigma_b=7.0, a_in_front=True, sigma_grain=1.0, seed=9303
        )
        y_t = torch.from_numpy(y10)
        ma_t = torch.from_numpy(mask_a)
        mb_t = torch.from_numpy(mask_b)

        out_valid = fes.run_edge_blur_order(y_t, ma_t, focus_map=None, sigma_grain=1.0, region_b_mask=mb_t)
        self.assertGreater(out_valid.vote_share, 0.2, "Valid finite-spread negative control failed to vote!")

        orig_run_sa = fes._run_standalone_blur_width

        def _corrupt_spread_sa(*args: Any, **kwargs: Any) -> Any:
            bw_r, sc, bkt = orig_run_sa(*args, **kwargs)
            if bw_r.areas.piece_stats and 1 in bw_r.areas.piece_stats:
                bw_r.areas.piece_stats[1] = dataclasses.replace(
                    bw_r.areas.piece_stats[1], spread_px=float("nan")
                )
            return bw_r, sc, bkt

        with mock.patch.object(fes, "_run_standalone_blur_width", side_effect=_corrupt_spread_sa):
            out_nan_sp = fes.run_edge_blur_order(y_t, ma_t, focus_map=None, sigma_grain=1.0, region_b_mask=mb_t)
        self.assertEqual(
            out_nan_sp.vote_share,
            0.0,
            f"NaN piece spread failed OPEN instead of closed (vote_share={out_nan_sp.vote_share:.3f})!",
        )
        self.assertTrue(torch.isfinite(out_nan_sp.order_confidence).all())

        def _drop_piece_sa(*args: Any, **kwargs: Any) -> Any:
            bw_r, sc, bkt = orig_run_sa(*args, **kwargs)
            if bw_r.areas.piece_stats:
                bw_r.areas.piece_stats.pop(1, None)
            return bw_r, sc, bkt

        with mock.patch.object(fes, "_run_standalone_blur_width", side_effect=_drop_piece_sa):
            out_drop_sp = fes.run_edge_blur_order(y_t, ma_t, focus_map=None, sigma_grain=1.0, region_b_mask=mb_t)
        self.assertEqual(
            out_drop_sp.vote_share,
            0.0,
            f"Missing piece_stats entry failed OPEN instead of closed (vote_share={out_drop_sp.vote_share:.3f})!",
        )
        self.assertTrue(torch.isfinite(out_drop_sp.order_confidence).all())

    def test_m2_m3_m4_l3_l4_l12_files_skipped_cases_2d_grain_and_warnings(self) -> None:
        """M2/M3/M4/L3/L4: L12 companion files, non-silent video open failure, 2D spatial grain with NaN repair,
        aligned sparse prose, and UserWarning on GrabCut failure/rejection."""
        # M2: write_l12_comparison_artifacts writes .md, .csv, .json
        with tempfile.TemporaryDirectory() as tmpdir:
            l12_out = {
                "device": "cpu",
                "mode": "smoke",
                "l12_ground_truth_rows": [
                    {"case_id": "syn_race_k1_j2", "group": "races", "preset": "L12", "removed_pct": 12.3, "damaged_pct": 0.4},
                ],
            }
            summary = [{"scene_kind": "synthetic_marshall_2x2", "cases": 4, "vote_rate_pct": 95.0, "right_rate_pct": 100.0}]
            paths = rfg.write_l12_comparison_artifacts(tmpdir, "unit_pref", l12_out, [{"case_id": "c1"}], summary)
            for ext in ("md", "csv", "json"):
                self.assertTrue(os.path.isfile(paths[ext]), f"Missing L12 comparison .{ext} artifact")
                self.assertGreater(os.path.getsize(paths[ext]), 20)
            loaded_json = json.loads(Path(paths["json"]).read_text(encoding="utf-8"))
            self.assertEqual(len(loaded_json["l12_ground_truth_rows"]), 1)
            self.assertEqual(loaded_json["l12_ground_truth_rows"][0]["case_id"], "syn_race_k1_j2")
            self.assertIn("syn_race_k1_j2", Path(paths["csv"]).read_text(encoding="utf-8"))
            self.assertIn("syn_race_k1_j2", Path(paths["md"]).read_text(encoding="utf-8"))

        # M3: _read_video_frame_checked warns loudly & returns structured reason on missing video
        stderr_buf = io.StringIO()
        with warnings.catch_warnings(record=True) as caught_m3, contextlib.redirect_stderr(stderr_buf):
            warnings.simplefilter("always")
            bgr_miss, reason_miss = rfg._read_video_frame_checked(
                os.path.join(tempfile.gettempdir(), "definitely_nonexistent_video_99999.mp4"), 0, "MissingClip"
            )
        self.assertIsNone(bgr_miss)
        self.assertIsNotNone(reason_miss)
        self.assertIn("video_open_failed:", str(reason_miss))
        self.assertTrue(any(issubclass(w.category, UserWarning) for w in caught_m3))

        # M4: _prepare_sigma_grain_2d preserves 2D spatial variation AND repairs NaN/negative entries with warning
        h, w = 160, 224
        gh, gw = (h + 15) // 16, (w + 15) // 16
        gv = np.full((gh, gw), 1.0, dtype=np.float32)  # left half sigma=1.0
        gv[:, gw // 2 :] = 16.0  # right half sigma=4.0
        gv[0, 0] = np.nan
        gv[1, 1] = -5.0
        stderr_m4 = io.StringIO()
        with warnings.catch_warnings(record=True) as caught_m4, contextlib.redirect_stderr(stderr_m4):
            warnings.simplefilter("always")
            sg_2d = rfg._prepare_sigma_grain_2d(gv, h, w, block_px=16, case_id="syn_m4")
        self.assertEqual(sg_2d.shape, (h, w))
        self.assertTrue(np.isfinite(sg_2d).all() and bool((sg_2d >= 0.0).all()))
        self.assertTrue(any(issubclass(w.category, UserWarning) for w in caught_m4))
        self.assertAlmostEqual(float(sg_2d[80, 40]), 1.0, places=5)
        self.assertAlmostEqual(float(sg_2d[80, 180]), 4.0, places=5)

        # End-to-end M4 check: evaluate_single_case succeeds without crashing when grain_var_N has a NaN entry!
        y10, mask_a, mask_b = _make_marshall_occlusion_10bit(
            h, w, sigma_a=1.0, sigma_b=4.5, a_in_front=True, sigma_grain=1.5, seed=9404
        )
        bgr = cv2.cvtColor(np.clip(np.rint(y10 / 4.0), 0, 255).astype(np.uint8), cv2.COLOR_GRAY2BGR)
        gv_eval = np.full((gh, gw), 2.25, dtype=np.float32)
        gv_eval[0, 0] = np.nan
        with warnings.catch_warnings(record=True) as caught_eval, contextlib.redirect_stderr(io.StringIO()):
            warnings.simplefilter("always")
            row_m4, _, _ = rfg.evaluate_single_case(
                {
                    "case_id": "syn_m4_eval",
                    "scene_kind": "synthetic_marshall_2x2",
                    "y10": y10,
                    "bgr": bgr,
                    "grain_var_N": gv_eval,
                    "mask_a": mask_a,
                    "mask_b": mask_b,
                    "expected_front_sign": +1,
                    "face_bin": None,
                },
                bw_mod=bw,
                fes_mod=fes,
                fos_mod=fos,
                device=torch.device("cpu"),
                torch_mod=torch,
            )
        self.assertGreater(row_m4["vote_rate_pct"], 25.0)
        self.assertTrue(any(issubclass(w.category, UserWarning) for w in caught_eval))

        # L3: entry39_verify_all.py contains measured 4K p90 tails without brittle raw clip-name coupling
        e39_path = _RESULTS_FG_DIR / "entry39_verify_all.py"
        self.assertTrue(e39_path.is_file(), f"Missing {e39_path}")
        e39_txt = e39_path.read_text(encoding="utf-8")
        self.assertIn("1.129 px", e39_txt)
        self.assertIn("2.026 px", e39_txt)

        # L4: GrabCut cv2.error & area-rejection both emit UserWarning (alongside stderr)
        place_gc = {"place_id": "syn_l4", "category": "sharp_over_blurred_room", "sharp_roi_norm": [0.25, 0.20, 0.75, 0.80]}
        with mock.patch.object(cv2, "grabCut", side_effect=cv2.error("l4 err")), warnings.catch_warnings(
            record=True
        ) as c_gc_err, contextlib.redirect_stderr(io.StringIO()):
            warnings.simplefilter("always")
            rfg._derive_fg_bg_masks_for_dof_place(place_gc, y10, bgr, face_boxes=[])
        self.assertTrue(any(issubclass(w.category, UserWarning) for w in c_gc_err))

        def _all_bg(_img: Any, mask: np.ndarray, _rect: Any, bgd: Any, fgd: Any, _it: Any, _mode: Any = 0) -> Any:
            mask[:, :] = cv2.GC_BGD
            return mask, bgd, fgd

        with mock.patch.object(cv2, "grabCut", side_effect=_all_bg), warnings.catch_warnings(
            record=True
        ) as c_gc_rej, contextlib.redirect_stderr(io.StringIO()):
            warnings.simplefilter("always")
            rfg._derive_fg_bg_masks_for_dof_place(place_gc, y10, bgr, face_boxes=[])
        self.assertTrue(any(issubclass(w.category, UserWarning) for w in c_gc_rej))


if __name__ == "__main__":
    unittest.main(verbosity=2)
