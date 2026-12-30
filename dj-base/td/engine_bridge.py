"""engine_bridge.py: Read-only C++ bridge to unmodified D:\\codex\\vp-td-engine (commit 1d1b4463).

NEVER modifies or writes a single file inside `D:\\codex\\vp-td-engine`.
Compiles `td/cpp/td_engine_bridge.cpp` + `TdV2UnifiedEngine.cpp` + `cpu/TdV2RefWarpAndFilters.cpp`
+ `FrameRoleDetector.cpp` into a local temp build cache directory so:
  1. Pure-CPU tests verify `t3_weights.py` numerically against `vp-td-engine`'s OWN C++
     `SolveCappedWeights`, `SolveCappedWeightsFp32`, `DecideCellBand`, and `DecideHBand`.
  2. Preset `ENGINE` executes `TdV2::UnifiedEngine::Process` unchanged with unmodified
     `DonorPlan::BestCarriedNeighbours` (8 back, 6 ahead), `CarriedFrameTracker`, and
     optional `QualityPattern::FrameRoleDetector` classification on files/tensors.
"""
from __future__ import annotations

import hashlib
import math
import os
import re
import struct
import subprocess
import tempfile
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import numpy as np
import torch

from td.contracts_td import MissingSharedProductError, T1FramesOutput, TdFrameSource
from td.inputs_td import assert_not_single_frame_grain_split
from td.t3_weights import (
    AMOUNT_RULES,
    DonorEvidence,
    K_ENGINE_CELL_PX,
    UnifiedDecisionConfig,
)

VP_TD_ENGINE_ROOT = r"D:\codex\vp-td-engine"
VP_TD_ENGINE_COMMIT = "1d1b4463"
# Exact contract constants from TdV2DonorChooser.h & TdV2BestFrames.h (Rule 1: zero invented numbers).
K_ENGINE_DEFAULT_MAX_BACK: int = 8
K_ENGINE_DEFAULT_MAX_AHEAD: int = 6
K_CARRIED_MAX_AGE_FRAMES: int = 32
K_ROLE_DETECTOR_MAX_LEAD: int = 2
K_FULL_FRAME_COPY_FRAC: float = 15.0 / 16.0  # QualityPattern::kFullFrameCopyFrac
DONOR_PLAN_TO_INT: Dict[str, int] = {
    "neighbours": 0,
    "neighboursonly": 0,
    "best": 1,
    "bestonly": 1,
    "best+neighbours": 2,
    "bestandneighbours": 2,
    "carried": 3,
    "carriedonly": 3,
    "best+carried+neighbours": 4,
    "bestcarriedneighbours": 4,
}
VCVARS64_CANDIDATES = (
    r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
)


class EngineBridgeUnavailableError(RuntimeError):
    """Raised visibly when the read-only vp-td-engine C++ bridge cannot be built or located."""


def _find_vcvars64() -> Optional[str]:
    for p in VCVARS64_CANDIDATES:
        if os.path.isfile(p):
            return p
    return None


def _bridge_cpp_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "cpp", "td_engine_bridge.cpp")


_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')


def collect_transitive_bridge_sources(
    engine_root: str = VP_TD_ENGINE_ROOT,
    bridge_cpp: Optional[str] = None,
) -> List[Tuple[str, str]]:
    """Recursively walk all `#include` directives starting from `td_engine_bridge.cpp`,
    `TdV2UnifiedEngine.cpp`, `cpu/TdV2RefWarpAndFilters.cpp`, and `FrameRoleDetector.cpp`
    under `engine_root/src` and local file directories (MUST-FIX #1: zero missed transitive headers!).

    Returns deterministically sorted `(norm_rel_key, abs_path)` pairs.
    """
    src_inc = os.path.abspath(os.path.join(engine_root, "src"))
    b_cpp = os.path.abspath(bridge_cpp or _bridge_cpp_path())
    v2_dir = os.path.join(src_inc, "VP-V", "modules", "repair", "temporal_detail", "v2")
    frame_role_cpp = os.path.join(
        src_inc, "VP-V", "modules", "input", "source_analysis", "identity", "quality_pattern", "FrameRoleDetector.cpp"
    )
    seeds = [
        b_cpp,
        os.path.join(v2_dir, "TdV2UnifiedEngine.cpp"),
        os.path.join(v2_dir, "cpu", "TdV2RefWarpAndFilters.cpp"),
        frame_role_cpp,
    ]

    visited: Dict[str, str] = {}
    queue: List[str] = [os.path.abspath(p) for p in seeds if os.path.isfile(p)]

    def _rel_key(ap: str) -> str:
        ap_norm = os.path.abspath(ap)
        if ap_norm == b_cpp:
            return "td/cpp/td_engine_bridge.cpp"
        try:
            rel = os.path.relpath(ap_norm, src_inc)
            if not rel.startswith(".."):
                return "vp_td_engine/src/" + rel.replace("\\", "/")
        except ValueError:
            pass
        return ap_norm.replace("\\", "/")

    while queue:
        cur = queue.pop()
        cur_key = os.path.normcase(cur)
        if cur_key in visited:
            continue
        visited[cur_key] = cur
        cur_dir = os.path.dirname(cur)
        try:
            with open(cur, "r", encoding="utf-8", errors="ignore") as fh:
                lines = fh.readlines()
        except OSError:
            continue
        for ln in lines:
            m = _INCLUDE_RE.match(ln)
            if not m:
                continue
            inc = m.group(1)
            for base_d in (cur_dir, src_inc):
                cand = os.path.abspath(os.path.join(base_d, inc))
                if os.path.isfile(cand):
                    if os.path.normcase(cand) not in visited:
                        queue.append(cand)
                    break

    entries = [(_rel_key(ap), ap) for ap in visited.values()]
    entries.sort(key=lambda item: item[0])
    return entries


def _source_signature(engine_root: str, bridge_cpp: Optional[str] = None) -> str:
    """Hash normalized relative paths + exact file contents of the complete transitive include closure."""
    h = hashlib.sha256()
    entries = collect_transitive_bridge_sources(engine_root=engine_root, bridge_cpp=bridge_cpp)
    for rel_key, ap in entries:
        h.update(rel_key.encode("utf-8"))
        h.update(b":")
        with open(ap, "rb") as fh:
            h.update(fh.read())
        h.update(b";")
    return h.hexdigest()[:16]


def ensure_engine_bridge_exe(
    engine_root: str = VP_TD_ENGINE_ROOT,
    build_root: Optional[str] = None,
) -> str:
    """Build (if not already cached) and return path to `td_engine_bridge.exe` outside vp-td-engine."""
    src_inc = os.path.join(engine_root, "src")
    unified_cpp = os.path.join(src_inc, r"VP-V\modules\repair\temporal_detail\v2\TdV2UnifiedEngine.cpp")
    warp_cpp = os.path.join(src_inc, r"VP-V\modules\repair\temporal_detail\v2\cpu\TdV2RefWarpAndFilters.cpp")
    frame_role_cpp = os.path.join(
        src_inc, "VP-V", "modules", "input", "source_analysis", "identity", "quality_pattern", "FrameRoleDetector.cpp"
    )
    bridge_cpp = _bridge_cpp_path()

    for req in (bridge_cpp, unified_cpp, warp_cpp, frame_role_cpp):
        if not os.path.isfile(req):
            raise EngineBridgeUnavailableError(f"Missing required C++ source for vp-td-engine bridge: {req}")

    sig = _source_signature(engine_root)
    base_dir = build_root or os.path.join(tempfile.gettempdir(), "dj_base_td_engine_bridge")
    out_dir = os.path.join(base_dir, sig)
    exe_path = os.path.join(out_dir, "td_engine_bridge.exe")
    if os.path.isfile(exe_path):
        return exe_path

    vcvars = _find_vcvars64()
    if vcvars is None:
        raise EngineBridgeUnavailableError(
            f"MSVC vcvars64.bat not found in {VCVARS64_CANDIDATES}; cannot build read-only vp-td-engine bridge."
        )

    os.makedirs(out_dir, exist_ok=True)
    bat_path = os.path.join(out_dir, "build_bridge.bat")
    bat_content = "\r\n".join(
        [
            "@echo off",
            f'call "{vcvars}" >nul || exit /b 1',
            (
                'cl /nologo /std:c++17 /EHsc /O2 /fp:precise /W3 /D_CRT_SECURE_NO_WARNINGS '
                f'/I "{src_inc}" "{bridge_cpp}" "{unified_cpp}" "{warp_cpp}" "{frame_role_cpp}" '
                f'/Fo"{out_dir}\\\\" /Fe"{exe_path}" || exit /b 1'
            ),
        ]
    )
    with open(bat_path, "w", encoding="ascii") as fh:
        fh.write(bat_content + "\r\n")

    proc = subprocess.run(
        ["cmd.exe", "/c", bat_path],
        cwd=out_dir,
        capture_output=True,
        text=True,
        timeout=120,
    )
    if proc.returncode != 0 or not os.path.isfile(exe_path):
        raise EngineBridgeUnavailableError(
            f"Failed to compile td_engine_bridge.exe (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return exe_path


def _fmt_num(v: float) -> str:
    if math.isnan(v):
        return "nan"
    if math.isinf(v):
        return "inf" if v > 0 else "-inf"
    return f"{float(v):.17g}"


def cpp_solve_batch(
    queries: Sequence[Dict[str, Any]],
    engine_root: str = VP_TD_ENGINE_ROOT,
) -> List[Dict[str, Any]]:
    """Run a batch of SolveCappedWeights / SolveCappedWeightsFp32 / DecideCellBand / DecideHBand
    queries against the real compiled `vp-td-engine` (1d1b4463) C++ code."""
    exe = ensure_engine_bridge_exe(engine_root=engine_root)
    lines: List[str] = []
    for q in queries:
        kind = str(q["kind"])
        if kind in ("SOLVE64", "SOLVE32"):
            n = int(q["n"])
            C = q["C"]
            g = q["g"]
            toks = [kind, str(n), _fmt_num(q["sum_cap"])]
            for i in range(n):
                for j in range(n):
                    toks.append(_fmt_num(C[i][j]))
            for i in range(n):
                toks.append(_fmt_num(g[i]))
            lines.append(" ".join(toks))
        elif kind in ("DECIDE", "DECIDEH"):
            cfg: UnifiedDecisionConfig = q["config"]
            rule_idx = AMOUNT_RULES.index(cfg.rule)
            C = q["C"]
            ev: Sequence[DonorEvidence] = q["evidence"]
            toks = [
                kind,
                str(rule_idx),
                _fmt_num(cfg.strength),
                str(int(cfg.sourceBits)),
                "1" if cfg.fp32Solve else "0",
                _fmt_num(cfg.expectedSumCap),
                _fmt_num(cfg.consistencyK),
                _fmt_num(cfg.consistencyFull),
                _fmt_num(cfg.consistencyZero),
                _fmt_num(cfg.qualityBalance),
                str(int(q.get("band", 2 if kind == "DECIDEH" else 0))),
                str(int(q["n"])),
            ]
            for i in range(3):
                for j in range(3):
                    val = C[i][j] if (i < len(C) and j < len(C[i])) else 0.0
                    toks.append(_fmt_num(val))
            for k in range(3):
                e = ev[k] if k < len(ev) else DonorEvidence()
                toks.extend(
                    [
                        _fmt_num(e.uncertaintyPx),
                        _fmt_num(e.fbErrorPx),
                        "1" if e.veto else "0",
                        _fmt_num(e.knownGrainVar),
                        _fmt_num(e.amountCap),
                        _fmt_num(e.matchTighten),
                        _fmt_num(e.curError),
                        _fmt_num(e.donorError),
                        _fmt_num(e.consistencyD),
                    ]
                )
            if kind == "DECIDEH":
                single = q["single_share"]
                for k in range(3):
                    toks.append(_fmt_num(single[k] if k < len(single) else 0.0))
                toks.append(_fmt_num(q["blend_share"]))
            lines.append(" ".join(toks))
        else:
            raise ValueError(f"Unknown oracle query kind: {kind!r}")
    lines.append("END")

    proc = subprocess.run(
        [exe, "--solve-batch"],
        input="\n".join(lines) + "\n",
        capture_output=True,
        text=True,
        timeout=60,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"td_engine_bridge --solve-batch failed (rc={proc.returncode}): {proc.stderr}")

    out_lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    if len(out_lines) != len(queries):
        raise RuntimeError(f"Expected {len(queries)} lines from td_engine_bridge, got {len(out_lines)}")

    results: List[Dict[str, Any]] = []
    for q, ln in zip(queries, out_lines):
        toks = ln.split()
        kind = q["kind"]
        if kind in ("SOLVE64", "SOLVE32"):
            results.append(
                {
                    "solved": int(toks[0]) != 0,
                    "weights": [float(toks[1]), float(toks[2]), float(toks[3])],
                }
            )
        elif kind == "DECIDE":
            results.append(
                {
                    "reason": toks[0],
                    "closed": int(toks[1]) != 0,
                    "weightSum": float(toks[2]),
                    "weights": [float(toks[3]), float(toks[4]), float(toks[5])],
                    "t": [float(toks[6]), float(toks[7]), float(toks[8])],
                    "a": [float(toks[9]), float(toks[10]), float(toks[11])],
                    "g": [float(toks[12]), float(toks[13]), float(toks[14])],
                    "donorFlags": [int(toks[15]), int(toks[16]), int(toks[17])],
                }
            )
        elif kind == "DECIDEH":
            results.append(
                {
                    "reason": toks[0],
                    "closed": int(toks[1]) != 0,
                    "weightSum": float(toks[2]),
                    "weights": [float(toks[3]), float(toks[4]), float(toks[5])],
                    "donorFlags": [int(toks[6]), int(toks[7]), int(toks[8])],
                    "badShare": int(toks[9]) != 0,
                    "shareScaled": int(toks[10]) != 0,
                }
            )
    return results


def _bilinear_sample_2ch(field_2hw: np.ndarray, x_half: np.ndarray, y_half: np.ndarray, H: int, W: int) -> Tuple[np.ndarray, np.ndarray]:
    """Bilinearly sample a 2-channel half-res flow `(2, fh, fw)` at continuous half-res pixel coordinates
    `(x_half, y_half)` where half-res pixel centers sit at `(ix + 0.5, iy + 0.5)`.

    Non-finite coordinates (NaN / Inf) are guarded BEFORE `np.clip` and `.astype(np.int64)` (H11, matching
    `stations/frame_fetch.py:441`) and return `NaN` in both channels without raising `IndexError`.
    """
    fh, fw = field_2hw.shape[-2:]
    sx = (x_half * (fw / float(W))) - 0.5
    sy = (y_half * (fh / float(H))) - 0.5
    finite = np.isfinite(sx) & np.isfinite(sy)
    sx_safe = np.where(finite, sx, 0.0)
    sy_safe = np.where(finite, sy, 0.0)
    sx_c = np.clip(sx_safe, 0.0, max(0.0, float(fw - 1)))
    sy_c = np.clip(sy_safe, 0.0, max(0.0, float(fh - 1)))
    x0 = np.floor(sx_c).astype(np.int64)
    y0 = np.floor(sy_c).astype(np.int64)
    x1 = np.minimum(x0 + 1, fw - 1)
    y1 = np.minimum(y0 + 1, fh - 1)
    tx = sx_c - x0
    ty = sy_c - y0

    def _s(ch_arr: np.ndarray) -> np.ndarray:
        v00 = ch_arr[y0, x0]
        v10 = ch_arr[y0, x1]
        v01 = ch_arr[y1, x0]
        v11 = ch_arr[y1, x1]
        val = (v00 * (1.0 - tx) + v10 * tx) * (1.0 - ty) + (v01 * (1.0 - tx) + v11 * tx) * ty
        return np.where(finite, val, np.nan)

    return _s(field_2hw[0]), _s(field_2hw[1])


def _chain_lagrangian_cell_paths(
    source: TdFrameSource,
    cur_idx: int,
    d_idx: int,
    motion_source: str,
    H: int,
    W: int,
    ch: int,
    cw: int,
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]]:
    """Chain per-16x16-cell paths from `cur_idx` to `d_idx` in TRUE Lagrangian coordinates with
    bilinear interpolation at every intermediate hop and explicit out-of-frame `covered` marking
    (MUST-FIX #4, H11, H12, M3: zero Eulerian summing, NaN-safe indexing, -1.0 unknown uncertainty/FB).

    Returns `(vx_4k, vy_4k, unc_px, fb_px, covered_bool)` each `(ch, cw)`, or `None` if motion chain missing.
    """
    # Cell centers in half-res pixel coordinates (cell (cx, cy) spans 4K [16*cx..16*cx+16) -> half-res [8*cx..8*cx+8))
    cy_grid, cx_grid = np.meshgrid(np.arange(ch, dtype=np.float64), np.arange(cw, dtype=np.float64), indexing="ij")
    xh_0 = cx_grid * 8.0 + 4.0
    yh_0 = cy_grid * 8.0 + 4.0

    cur_xh = xh_0.copy()
    cur_yh = yh_0.copy()
    oob = (~np.isfinite(cur_xh)) | (~np.isfinite(cur_yh))
    oob |= (cur_xh < 0.0) | (cur_xh >= float(W)) | (cur_yh < 0.0) | (cur_yh >= float(H))
    unc_sq = np.zeros((ch, cw), dtype=np.float64)
    unc_valid = np.ones((ch, cw), dtype=bool)
    unc_all_present = True

    step_list = list(range(cur_idx, d_idx)) if d_idx > cur_idx else list(range(cur_idx - 1, d_idx - 1, -1))
    step_side = 0 if d_idx > cur_idx else 1

    hop_rev_flows: List[np.ndarray] = []
    for p in step_list:
        mp = source.motion_pair(p, motion_source, thing=0)
        if mp is None:
            return None
        fh_np = mp[step_side][:2].detach().cpu().numpy().astype(np.float64)
        rh_np = mp[1 - step_side][:2].detach().cpu().numpy().astype(np.float64)
        hop_rev_flows.append(rh_np)

        cur_fin = np.isfinite(cur_xh) & np.isfinite(cur_yh)
        oob |= ~cur_fin
        oob |= np.where(cur_fin, (cur_xh < 0.0) | (cur_xh >= float(W)) | (cur_yh < 0.0) | (cur_yh >= float(H)), True)
        dvx, dvy = _bilinear_sample_2ch(fh_np, cur_xh, cur_yh, H, W)
        hop_fin = cur_fin & np.isfinite(dvx) & np.isfinite(dvy)
        oob |= ~hop_fin

        # Sample per-hop uncertainty at the current advected cell before moving (H12: propagate -1.0 unknown sentinel!).
        u_pair = source.motion_uncertainty(p, motion_source)
        if u_pair is None:
            unc_all_present = False
        else:
            u_arr = u_pair[step_side].detach().cpu().numpy().astype(np.float64)
            if u_arr.shape == (ch, cw):
                safe_yh = np.where(np.isfinite(cur_yh), cur_yh, 0.0)
                safe_xh = np.where(np.isfinite(cur_xh), cur_xh, 0.0)
                ucy = np.clip(np.floor(safe_yh / 8.0), 0.0, float(ch - 1)).astype(np.int64)
                ucx = np.clip(np.floor(safe_xh / 8.0), 0.0, float(cw - 1)).astype(np.int64)
                u_samp = u_arr[ucy, ucx]
                u_ok = cur_fin & np.isfinite(u_samp) & (u_samp >= 0.0)
                unc_valid &= u_ok
                unc_sq = np.where(u_ok, unc_sq + np.square(np.where(u_ok, u_samp, 0.0)), unc_sq)
            else:
                raise ValueError(
                    f"Motion uncertainty grid shape mismatch at frame {p}: "
                    f"got {u_arr.shape}, expected {(ch, cw)}."
                )

        cur_xh = np.where(hop_fin, cur_xh + np.where(hop_fin, dvx, 0.0), cur_xh)
        cur_yh = np.where(hop_fin, cur_yh + np.where(hop_fin, dvy, 0.0), cur_yh)
        end_fin = np.isfinite(cur_xh) & np.isfinite(cur_yh)
        oob |= ~end_fin
        oob |= np.where(end_fin, (cur_xh < 0.0) | (cur_xh >= float(W)) | (cur_yh < 0.0) | (cur_yh >= float(H)), True)

    vx_4k = 2.0 * (cur_xh - xh_0)
    vy_4k = 2.0 * (cur_yh - yh_0)

    # Reverse Lagrangian chain from landed (cur_xh, cur_yh) back to cur_idx to compute exact chained FB error
    back_xh = cur_xh.copy()
    back_yh = cur_yh.copy()
    back_valid = ~oob
    for rh_np in reversed(hop_rev_flows):
        rvx, rvy = _bilinear_sample_2ch(rh_np, back_xh, back_yh, H, W)
        rf = back_valid & np.isfinite(back_xh) & np.isfinite(back_yh) & np.isfinite(rvx) & np.isfinite(rvy)
        back_valid &= rf
        back_xh = np.where(rf, back_xh + np.where(rf, rvx, 0.0), back_xh)
        back_yh = np.where(rf, back_yh + np.where(rf, rvy, 0.0), back_yh)

    fb_raw = 2.0 * np.hypot(back_xh - xh_0, back_yh - yh_0)
    if motion_source == "exact":
        unc_px = np.zeros((ch, cw), dtype=np.float64)
    elif unc_all_present:
        unc_px = np.where(unc_valid & np.isfinite(unc_sq), np.sqrt(np.maximum(0.0, unc_sq)), -1.0)
    else:
        unc_px = np.full((ch, cw), -1.0, dtype=np.float64)

    # Zero out non-finite vectors cleanly where OOB is already marked covered=True; M3: OOB cells report fb_px = -1.0!
    vx_4k = np.where(np.isfinite(vx_4k), vx_4k, 0.0)
    vy_4k = np.where(np.isfinite(vy_4k), vy_4k, 0.0)
    fb_px = np.where((~oob) & back_valid & np.isfinite(fb_raw), fb_raw, -1.0)
    return vx_4k, vy_4k, unc_px, fb_px, oob


def _enclosing_scene_bounds(cur_idx: int, lo: int, hi: int, cuts: Sequence[int]) -> Tuple[int, int]:
    """Return inclusive `[scene_lo, scene_hi]` containing `cur_idx` for cut-start indices `cuts`."""
    scene_lo = int(lo)
    scene_hi = int(hi)
    for c in sorted(int(x) for x in cuts):
        if c <= cur_idx:
            if c > scene_lo:
                scene_lo = c
        else:
            if c - 1 < scene_hi:
                scene_hi = c - 1
    return scene_lo, scene_hi


def _read_frame_quality_dict(source: Any, fi: int) -> Optional[Dict[str, Any]]:
    """Read optional per-frame quality / coding-evidence mapping from `source` (never recomputes)."""
    forced_missing = getattr(source, "missing_shared_inputs", None)
    if forced_missing is not None and "coding_evidence" in forced_missing:
        return None
    fq_fn = getattr(source, "frame_quality", None)
    if callable(fq_fn):
        val = fq_fn(int(fi))
        if isinstance(val, Mapping):
            return dict(val)
    si_fn = getattr(source, "shared_input", None)
    if callable(si_fn):
        val = si_fn("coding_evidence", int(fi))
        if isinstance(val, Mapping):
            return dict(val)
    return None


def _coerce_copy_frac(val: Any) -> float:
    if isinstance(val, bool):
        return 1.0 if val else 0.0
    if val is None:
        return 0.0
    return float(val)


def _extract_copy_of_idx(q: Mapping[str, Any], fi: int) -> Optional[int]:
    for key in ("copy_of_frame_idx", "copy_of_frame", "copy_of_seq", "copyOfSeq"):
        if key in q and q[key] is not None:
            return int(q[key])
    c1 = _coerce_copy_frac(q.get("exact_copy_prev1", q.get("exactCopyPrev1", q.get("exact_copy_frac_prev1", 0.0))))
    if c1 >= K_FULL_FRAME_COPY_FRAC:
        return int(fi) - 1
    c2 = _coerce_copy_frac(q.get("exact_copy_prev2", q.get("exactCopyPrev2", q.get("exact_copy_frac_prev2", 0.0))))
    if c2 >= K_FULL_FRAME_COPY_FRAC:
        return int(fi) - 2
    return None


def _parse_explicit_quality(q: Mapping[str, Any], fi: int) -> Tuple[int, float, bool, bool, bool, bool, Optional[int]]:
    """Parse explicit `FrameQualityView` fields from a per-frame quality dict.

    Returns `(state_int, score, score_valid, provisional, exact_copy, copy_known, copy_of_idx)`.
    `state_int` matches `TdV2::BestFrameState` (`0=Unknown, 1=NotBest, 2=Best, 3=ProvisionalBest`).
    """
    provisional = bool(q.get("provisional", False))
    exact_copy = bool(q.get("exact_copy", q.get("exactCopy", False)))

    state_raw = q.get("state", q.get("best_state", q.get("role", None)))
    state_int = 0
    explicit_numeric_state = False
    if isinstance(state_raw, int) and not isinstance(state_raw, bool):
        if state_raw not in (0, 1, 2, 3):
            raise ValueError(f"Invalid BestFrameState integer {state_raw!r} for frame {fi}; expected 0..3")
        state_int = int(state_raw)
        explicit_numeric_state = True
    elif isinstance(state_raw, str):
        tok = state_raw.strip().lower().replace("-", "_")
        if tok in ("unknown", ""):
            state_int = 0
        elif tok in ("notbest", "not_best", "reference", "nonreference", "non_reference", "valley"):
            state_int = 1
        elif tok in ("exactcopy", "exact_copy"):
            state_int = 1
            exact_copy = True
        elif tok in ("best", "peak", "anchor", "i"):
            state_int = 3 if provisional else 2
        elif tok in ("provisionalbest", "provisional_best", "provisional_peak"):
            state_int = 3
            provisional = True
        else:
            raise ValueError(f"Unrecognized frame quality state/role {state_raw!r} for frame {fi}")
    elif "is_best" in q or "is_peak" in q:
        flag = bool(q.get("is_best", q.get("is_peak", False)))
        state_int = (3 if provisional else 2) if flag else 1

    if state_int == 3:
        provisional = True
    elif provisional and state_int == 2 and not explicit_numeric_state:
        state_int = 3

    score_raw = q.get("score", q.get("quality_score", q.get("qualityScore", None)))
    if score_raw is not None:
        score = float(score_raw)
        default_score_valid = math.isfinite(score)
    else:
        score = 0.0
        default_score_valid = False
    score_valid = bool(q.get("score_valid", q.get("scoreValid", default_score_valid)))

    copy_of_idx = _extract_copy_of_idx(q, fi)
    c1 = _coerce_copy_frac(q.get("exact_copy_prev1", q.get("exactCopyPrev1", q.get("exact_copy_frac_prev1", 0.0))))
    c2 = _coerce_copy_frac(q.get("exact_copy_prev2", q.get("exactCopyPrev2", q.get("exact_copy_frac_prev2", 0.0))))
    if c1 >= K_FULL_FRAME_COPY_FRAC or c2 >= K_FULL_FRAME_COPY_FRAC:
        exact_copy = True
    copy_known = bool(q.get("copy_known", q.get("copyKnown", copy_of_idx is not None)))
    if not copy_known:
        copy_of_idx = None

    if exact_copy and state_int in (2, 3):
        state_int = 1

    return state_int, score, score_valid, provisional, exact_copy, copy_known, copy_of_idx


def _parse_detector_evidence(
    q: Mapping[str, Any],
    fi: int,
    respect_cuts: bool,
    cuts_set: set,
) -> Tuple[int, float, float, float, float, float, float, bool, bool]:
    """Parse one `QualityPattern::FrameRoleEvidence` row from a quality dict."""
    q_score = float(q.get("quality_score", q.get("qualityScore", q.get("score", 0.0))))
    step_mean = float(q.get("step_mean", q.get("stepMean", 0.0)))
    step_p90 = float(q.get("step_p90", q.get("stepP90", 0.0)))
    step_max = float(q.get("step_max", q.get("stepMax", 0.0)))
    c1 = _coerce_copy_frac(
        q.get("exact_copy_prev1", q.get("exactCopyPrev1", q.get("exact_copy_frac_prev1", q.get("exactCopyFracPrev1", 0.0))))
    )
    c2 = _coerce_copy_frac(
        q.get("exact_copy_prev2", q.get("exactCopyPrev2", q.get("exact_copy_frac_prev2", q.get("exactCopyFracPrev2", 0.0))))
    )
    is_cut = bool(q.get("is_cut", q.get("isCut", False))) or (respect_cuts and fi in cuts_set)
    is_fade = bool(q.get("is_fade", q.get("isFade", False)))
    return int(fi), q_score, step_mean, step_p90, step_max, c1, c2, is_cut, is_fade


def _detector_carried_peak_candidates(
    evidence_rows: Sequence[Tuple[int, float, float, float, float, float, float, bool, bool]],
    past_limit_lo: int,
    reach_lo: int,
) -> List[int]:
    """Return past frame indices in `[past_limit_lo, reach_lo - 1]` that satisfy the necessary
    local-peak condition of `QualityPattern::FrameRoleDetector` (strictly unique, non-fade,
    and strictly above adjacent unique frame(s) in `evidence_rows`).

    Purely a candidate-offering superset so `UnifiedEngine` has pictures + paths available if
    `CarriedFrameTracker` pins a detector-classified `Peak` older than `max_back`; the actual
    role classification and donor selection happen 100% unmodified in C++.
    """
    unique_rows: List[Tuple[int, float, bool]] = []
    for fi, q_score, _sm, _sp, _sx, c1, c2, is_cut, is_fade in evidence_rows:
        if is_fade or not math.isfinite(q_score):
            continue
        if c1 >= K_FULL_FRAME_COPY_FRAC or c2 >= K_FULL_FRAME_COPY_FRAC:
            continue
        unique_rows.append((fi, max(0.0, min(1.0, q_score)), bool(is_cut)))

    cands: List[int] = []
    n = len(unique_rows)
    for pos, (fi, sc, is_cut) in enumerate(unique_rows):
        if not (past_limit_lo <= fi < reach_lo):
            continue
        above_prev = True if (pos == 0 or is_cut) else (sc > unique_rows[pos - 1][1])
        above_next = True if (pos == n - 1 or unique_rows[pos + 1][2]) else (sc > unique_rows[pos + 1][1])
        if above_prev and above_next:
            cands.append(fi)
    return cands


def _pack_quality_block(
    fi: int,
    seq_offset: int,
    use_detector: bool,
    evidence_idx_set: set,
    quality_by_idx: Mapping[int, Dict[str, Any]],
) -> bytes:
    """Serialize one TDU4 frame quality block (`qualityMode` 0=Unknown, 1=FrameQualityView, 2=DetectorRecord)."""
    if use_detector and fi in evidence_idx_set:
        return struct.pack("<B", 2)
    q = quality_by_idx.get(fi)
    if q is None:
        return struct.pack("<B", 0)
    state_int, score, score_valid, provisional, exact_copy, copy_known, copy_of_idx = _parse_explicit_quality(q, fi)
    copy_of_seq = int(copy_of_idx + seq_offset) if (copy_known and copy_of_idx is not None) else 0
    return struct.pack(
        "<BBdBBBBQ",
        1,
        state_int,
        float(score),
        1 if score_valid else 0,
        1 if provisional else 0,
        1 if exact_copy else 0,
        1 if copy_known else 0,
        copy_of_seq,
    )


def _parse_donor_line(ln: str, seq_offset: int) -> Optional[Dict[str, Any]]:
    kv: Dict[str, str] = {}
    for tok in ln.split()[2:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            kv[k] = v
    if "seq" in kv and "kind" in kv and "span" in kv:
        d_seq = int(kv["seq"])
        return {
            "frame_idx": int(d_seq - seq_offset),
            "kind": str(kv["kind"]),
            "span": int(kv["span"]),
            "ramp": float(kv.get("ramp", "1.0")),
            "leaving": bool(int(kv.get("leaving", "0")) != 0),
        }
    return None


def _parse_engine_status_txt(
    status_txt: str,
    seq_offset: int,
    default_plan: str,
    default_max_back: int,
    default_max_ahead: int,
    default_warmup: int,
    default_enable_ramps: bool = True,
) -> Dict[str, Any]:
    """Parse TDU4 `engine_status.txt` summary metadata and exact `donor <k> ...` lines."""
    parsed: Dict[str, Any] = {
        "plan": default_plan,
        "max_back": int(default_max_back),
        "max_ahead": int(default_max_ahead),
        "warmup": int(default_warmup),
        "detector_records": 0,
        "h_cells_with_seq": 0,
        "effective_fade_frames": 1,
        "enable_donor_ramps": bool(default_enable_ramps),
        "nonfinite": 0,
        "clamped": 0,
        "chosen_donors": [],
    }

    for raw_ln in status_txt.splitlines():
        ln = raw_ln.strip()
        if not ln:
            continue
        if ln.startswith("processed="):
            for tok in ln.split():
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k == "plan":
                    parsed["plan"] = v
                elif k in ("max_back", "max_ahead", "warmup", "detector_records", "h_cells_with_seq", "effective_fade_frames", "nonfinite", "clamped"):
                    parsed[k] = int(v)
                elif k == "enable_donor_ramps":
                    parsed[k] = int(v) != 0
        elif ln.startswith("donor "):
            d = _parse_donor_line(ln, seq_offset)
            if d is not None:
                parsed["chosen_donors"].append(d)
    if int(parsed["nonfinite"]) > 0:
        raise RuntimeError(
            f"td_engine_bridge --run-unified reported nonfinite={parsed['nonfinite']} pixels (fail-closed)."
        )
    return parsed


def _parse_engine_seq_status_txt(
    status_txt: str,
    expected_frames: int,
    seq_offset: int,
    default_plan: str,
    default_max_back: int,
    default_max_ahead: int,
    default_enable_ramps: bool = True,
) -> List[Dict[str, Any]]:
    """Parse TDS1 `engine_seq_status.txt` into ordered per-frame metadata dicts."""
    frames: Dict[int, Dict[str, Any]] = {}
    cur_entry: Optional[Dict[str, Any]] = None

    for raw_ln in status_txt.splitlines():
        ln = raw_ln.strip()
        if not ln:
            continue
        if ln.startswith("FRAME "):
            toks = ln.split()
            if len(toks) < 2:
                continue
            s_idx = int(toks[1])
            cur_entry = {
                "seq_pos": s_idx,
                "processed": True,
                "donors": 0,
                "plan": default_plan,
                "max_back": int(default_max_back),
                "max_ahead": int(default_max_ahead),
                "detector_records": 0,
                "h_cells_with_seq": 0,
                "effective_fade_frames": 1,
                "enable_donor_ramps": bool(default_enable_ramps),
                "nonfinite": 0,
                "clamped": 0,
                "status": "",
                "chosen_donors": [],
            }
            for tok in toks[2:]:
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k == "plan":
                    cur_entry["plan"] = v
                elif k in ("donors", "max_back", "max_ahead", "detector_records", "h_cells_with_seq", "effective_fade_frames", "nonfinite", "clamped"):
                    cur_entry[k] = int(v)
                elif k in ("processed", "enable_donor_ramps"):
                    cur_entry[k] = int(v) != 0
            frames[s_idx] = cur_entry
        elif ln.startswith("status ") and cur_entry is not None:
            cur_entry["status"] = ln[len("status "):]
        elif ln.startswith("donor ") and cur_entry is not None:
            d = _parse_donor_line(ln, seq_offset)
            if d is not None:
                cur_entry["chosen_donors"].append(d)

    if len(frames) != expected_frames:
        raise RuntimeError(
            f"td_engine_bridge --run-unified-seq returned {len(frames)} frame status blocks, expected {expected_frames}."
        )
    out_frames = [frames[i] for i in range(expected_frames)]
    for fr in out_frames:
        if int(fr["nonfinite"]) > 0:
            raise RuntimeError(
                f"td_engine_bridge --run-unified-seq reported nonfinite={fr['nonfinite']} pixels "
                f"at frame seq_pos={fr['seq_pos']} (fail-closed)."
            )
    return out_frames


def _parse_engine_switches(switches: Dict[str, Any]) -> Dict[str, Any]:
    """Validate and resolve shared ENGINE switches for both single-frame and sequence modes."""
    rule_str = str(switches.get("engine_amount_rule", "match*difference"))
    if rule_str not in AMOUNT_RULES:
        raise ValueError(f"Unknown engine_amount_rule {rule_str!r}; expected one of {AMOUNT_RULES}")
    rule_idx = AMOUNT_RULES.index(rule_str)

    max_back = max(0, int(switches.get("max_back", K_ENGINE_DEFAULT_MAX_BACK)))
    max_ahead = max(0, int(switches.get("max_ahead", K_ENGINE_DEFAULT_MAX_AHEAD)))
    respect_cuts = bool(switches.get("respect_cuts", True))
    plan_token_req = str(switches.get("engine_donor_plan", "best+carried+neighbours")).strip().lower()
    if plan_token_req not in DONOR_PLAN_TO_INT:
        raise ValueError(f"Unknown engine_donor_plan {plan_token_req!r}; expected one of {tuple(DONOR_PLAN_TO_INT)}")
    plan_int = DONOR_PLAN_TO_INT[plan_token_req]
    enable_ramps = 1 if bool(switches.get("engine_donor_ramps", True)) else 0
    motion_source = str(switches.get("motion_source", "ours"))
    strength = float(switches.get("engine_strength", 0.6))
    fp32_solver = 1 if bool(switches.get("engine_fp32_solver", True)) else 0
    h_mode_str = str(switches.get("engine_h_mode", "one"))
    if h_mode_str not in ("one", "blend"):
        raise ValueError(f"Unknown engine_h_mode {h_mode_str!r}; expected 'one' or 'blend'")
    h_mode_int = 2 if h_mode_str == "blend" else 1

    return {
        "rule_idx": rule_idx,
        "max_back": max_back,
        "max_ahead": max_ahead,
        "respect_cuts": respect_cuts,
        "plan_token_req": plan_token_req,
        "plan_int": plan_int,
        "enable_ramps": enable_ramps,
        "motion_source": motion_source,
        "strength": strength,
        "fp32_solver": fp32_solver,
        "h_mode_int": h_mode_int,
    }


def _build_frame_donors_payload(
    *,
    source: TdFrameSource,
    cur_idx: int,
    candidate_donors: Sequence[int],
    motion_source: str,
    H: int,
    W: int,
    ch: int,
    cw: int,
) -> Tuple[
    List[Tuple[int, np.ndarray, Optional[np.ndarray], Optional[np.ndarray], List[Tuple[float, float, float, float, int]]]],
    Dict[int, str],
    int,
    int,
    int,
]:
    """Build per-16x16-cell donor paths via true Lagrangian multi-hop chaining and extract optional grain variances."""
    donors_payload: List[
        Tuple[int, np.ndarray, Optional[np.ndarray], Optional[np.ndarray], List[Tuple[float, float, float, float, int]]]
    ] = []
    dropped_donors: Dict[int, str] = {}
    oob_cells_total = 0
    cells_total = 0
    forwarded_donor_gv_count = 0

    for d_idx in candidate_donors:
        d_split = source.grain_split(d_idx)
        if d_split is not None:
            assert_not_single_frame_grain_split(d_split, frame_idx=d_idx)
        if d_split is None or d_split.clean_y is None:
            dropped_donors[int(d_idx)] = "missing_shared_clean_picture"
            continue
        chained = _chain_lagrangian_cell_paths(
            source=source,
            cur_idx=cur_idx,
            d_idx=d_idx,
            motion_source=motion_source,
            H=H,
            W=W,
            ch=ch,
            cw=cw,
        )
        if chained is None:
            dropped_donors[int(d_idx)] = f"missing_{motion_source}_motion_chain"
            continue
        vx_cell, vy_cell, unc_cell, fb_cell, oob_mask = chained
        oob_cells_total += int(oob_mask.sum())
        cells_total += int(ch * cw)

        d_gvl_np = (
            d_split.grain_var_luma.detach().cpu().numpy().astype(np.float64)
            if (d_split.grain_var_luma is not None and tuple(d_split.grain_var_luma.shape) == (ch, cw))
            else None
        )
        d_gvb_np = (
            d_split.grain_var_band.detach().cpu().numpy().astype(np.float64)
            if (d_split.grain_var_band is not None and tuple(d_split.grain_var_band.shape) == (ch, cw, 3))
            else None
        )
        if d_gvl_np is not None or d_gvb_np is not None:
            forwarded_donor_gv_count += 1

        cells_list: List[Tuple[float, float, float, float, int]] = []
        for cy in range(ch):
            for cx in range(cw):
                cells_list.append(
                    (
                        float(vx_cell[cy, cx]),
                        float(vy_cell[cy, cx]),
                        float(unc_cell[cy, cx]),
                        float(fb_cell[cy, cx]),
                        1 if bool(oob_mask[cy, cx]) else 0,
                    )
                )
        donors_payload.append(
            (
                int(d_idx),
                d_split.clean_y.detach().cpu().numpy().astype(np.float64),
                d_gvl_np,
                d_gvb_np,
                cells_list,
            )
        )
    return donors_payload, dropped_donors, oob_cells_total, cells_total, forwarded_donor_gv_count


def _reattach_present_grain_and_untouched_chroma(
    *,
    out_clean_np: np.ndarray,
    cur_split: Any,
    source_bits: int,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Re-attach present frame's own pre-separated luma grain (0.0 ULP on unmodified pixels)
    and preserve untouched chroma (`0.0 ULP`, Entry #23)."""
    clean_out_y = torch.from_numpy(out_clean_np.astype(np.float32)).to(device=device)
    cur_clean_t = cur_split.clean_y.to(device=device, dtype=torch.float32)
    cur_grain_t = cur_split.grain_y.to(device=device, dtype=torch.float32)
    peak_code = float((1 << source_bits) - 1)
    # Owner Change #12 & M8: unconditionally re-attach present frame's own pre-separated grain (complete film frame).
    # Clamp consistently on both delta == 0 and delta != 0 to eliminate boundary discontinuities near [0, peak],
    # while preserving exact 0.0 ULP film_y on unmodified in-range pixels.
    film_y_t = cur_split.film_y.to(device=device, dtype=torch.float32)
    raw_out_y = (clean_out_y + cur_grain_t).clamp(0.0, peak_code)
    modified_mask = clean_out_y != cur_clean_t
    out_y = torch.where(modified_mask, raw_out_y, film_y_t)
    out_uv = cur_split.film_uv.to(device=device, dtype=torch.float32).clone()
    return out_y, out_uv, clean_out_y


def run_vp_td_engine_unchanged(
    source: TdFrameSource,
    cur_idx: int,
    t1_out: T1FramesOutput,
    switches: Dict[str, Any],
    device: torch.device,
    engine_root: str = VP_TD_ENGINE_ROOT,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Invoke `D:\\codex\\vp-td-engine` (1d1b4463) `TdV2::UnifiedEngine` UNCHANGED on files.

    Runs unmodified `DonorPlan::BestCarriedNeighbours` (8 back, 6 ahead), unmodified
    `CarriedFrameTracker` (driven by chronological warm-up frames), and optional unmodified
    `QualityPattern::FrameRoleDetector(2)` when source quality dicts set `use_detector=True`.

    Returns `(out_y, out_uv, clean_out_y, diagnostics)`.
    Note: `UnifiedEngine` operates on luma (`PictureForm::GrainSplit` clean base), and the
    present frame's own pre-separated grain is re-attached externally per HARD RULE (T4) &
    Owner Change #12.
    """
    _ = t1_out  # Preserved in signature for caller compatibility; ENGINE builds its full 8-back/6-ahead+carried pool.
    # Validate current frame's pre-separated grain split upfront BEFORE invoking or compiling the C++ bridge
    # so missing or single-frame inputs fail fast with MissingSharedProductError (Owner Change #18).
    cur_split = source.grain_split(cur_idx)
    assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)
    if cur_split is None or cur_split.clean_y is None or cur_split.grain_y is None:
        raise MissingSharedProductError(
            f"Preset ENGINE requires pre-separated shared grain-split input files for frame {cur_idx}."
        )

    cfg = _parse_engine_switches(switches)
    rule_idx = int(cfg["rule_idx"])
    max_back = int(cfg["max_back"])
    max_ahead = int(cfg["max_ahead"])
    respect_cuts = bool(cfg["respect_cuts"])
    plan_token_req = str(cfg["plan_token_req"])
    plan_int = int(cfg["plan_int"])
    enable_ramps = int(cfg["enable_ramps"])
    motion_source = str(cfg["motion_source"])
    strength = float(cfg["strength"])
    fp32_solver = int(cfg["fp32_solver"])
    h_mode_int = int(cfg["h_mode_int"])

    cur_clean_y = cur_split.clean_y.detach().cpu().numpy().astype(np.float64)
    H4, W4 = cur_clean_y.shape
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    cw = (W4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX
    ch = (H4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX

    # Scene bounds (respecting cuts) and active buffer queue range
    cuts_sorted = tuple(sorted(int(c) for c in getattr(source, "cuts", ())))
    cuts_set = set(cuts_sorted)
    if respect_cuts:
        scene_lo, scene_hi = _enclosing_scene_bounds(cur_idx, source.lo, source.hi, cuts_sorted)
    else:
        scene_lo, scene_hi = int(source.lo), int(source.hi)

    is_cut_at_cur = bool(respect_cuts and (cur_idx in cuts_set))
    future_cuts = [c for c in cuts_sorted if c > cur_idx] if respect_cuts else []
    has_next_cut = len(future_cuts) > 0
    next_cut_idx = future_cuts[0] if has_next_cut else 0

    q_lo_raw, q_hi_raw = source.queue_range(cur_idx)
    queue_lo = max(int(source.lo), int(q_lo_raw))
    queue_hi = min(int(source.hi), int(q_hi_raw))
    if queue_lo > cur_idx:
        queue_lo = cur_idx
    if queue_hi < cur_idx:
        queue_hi = cur_idx

    # Determine reach window and carried-frame history floor (within maxAgeFrames=32, never crossing cuts).
    reach_lo = max(int(source.lo), scene_lo, queue_lo, cur_idx - max_back)
    reach_hi = min(int(source.hi), scene_hi, queue_hi, cur_idx + max_ahead)
    effective_back_floor = max(int(source.lo), scene_lo, cur_idx - max_back)
    allow_carried_history = (queue_lo < cur_idx) and (queue_lo <= effective_back_floor)
    past_limit_lo = (
        max(int(source.lo), scene_lo, cur_idx - K_CARRIED_MAX_AGE_FRAMES)
        if allow_carried_history
        else max(int(source.lo), scene_lo, queue_lo)
    )

    # Scan per-frame quality / coding evidence across in-scene history + lookahead (+2 lead for FrameRoleDetector).
    ev_lo = (
        max(int(source.lo), scene_lo, past_limit_lo - K_ROLE_DETECTOR_MAX_LEAD)
        if allow_carried_history
        else past_limit_lo
    )
    ev_hi = min(int(source.hi), scene_hi, queue_hi, cur_idx + max_ahead + K_ROLE_DETECTOR_MAX_LEAD)

    quality_by_idx: Dict[int, Dict[str, Any]] = {}
    for fi in range(ev_lo, ev_hi + 1):
        qd = _read_frame_quality_dict(source, fi)
        if qd is not None:
            quality_by_idx[int(fi)] = qd

    if not quality_by_idx:
        quality_source = "absent_unknown"
        use_detector = False
    elif any(bool(q.get("use_detector", False)) for q in quality_by_idx.values()):
        quality_source = "source_frame_role_detector"
        use_detector = True
    else:
        quality_source = "source_frame_quality"
        use_detector = False

    evidence_rows: List[Tuple[int, float, float, float, float, float, float, bool, bool]] = []
    evidence_idx_set: set = set()
    if use_detector:
        for fi in sorted(quality_by_idx.keys()):
            row = _parse_detector_evidence(quality_by_idx[fi], fi, respect_cuts, cuts_set)
            evidence_rows.append(row)
            evidence_idx_set.add(fi)

    # Chronological warm-up frames (< cur_idx) to drive CarriedFrameTracker inside UnifiedEngine::Process.
    warmup_indices: List[int] = []
    if quality_source != "absent_unknown" and not is_cut_at_cur:
        past_q_indices = [fi for fi in quality_by_idx.keys() if past_limit_lo <= fi < cur_idx]
        if past_q_indices:
            first_warmup = min(past_q_indices)
            warmup_indices = list(range(first_warmup, cur_idx))

    # Legal candidate pool: ALL in-scene donors in [cur_idx - max_back, cur_idx + max_ahead]
    # PLUS any earlier in-scene past Peak/Best candidate frames within maxAgeFrames=32 for Carried selection.
    in_reach_donors = [fi for fi in range(reach_lo, reach_hi + 1) if fi != cur_idx]
    earlier_carried_candidates: List[int] = []
    if allow_carried_history and past_limit_lo < reach_lo:
        if use_detector:
            earlier_carried_candidates = _detector_carried_peak_candidates(
                evidence_rows, past_limit_lo, reach_lo
            )
        else:
            for fi in range(past_limit_lo, reach_lo):
                qd = quality_by_idx.get(fi)
                if qd is None:
                    continue
                st_i, _sc, _sv, _pr, ex_copy, _ck, _co = _parse_explicit_quality(qd, fi)
                if st_i in (2, 3) and not ex_copy:
                    earlier_carried_candidates.append(fi)

    candidate_donors = sorted(set(in_reach_donors) | set(earlier_carried_candidates))

    # Shift sequence indices safely across cur_idx, warmup frames, evidence frames, donors, cuts, and copyOfSeq.
    all_seq_indices: List[int] = [int(cur_idx)] + candidate_donors + warmup_indices + [r[0] for r in evidence_rows]
    if has_next_cut:
        all_seq_indices.append(int(next_cut_idx))
    for fi, qd in quality_by_idx.items():
        co_idx = _extract_copy_of_idx(qd, fi)
        if co_idx is not None:
            all_seq_indices.append(int(co_idx))
    seq_offset = max(0, -min(all_seq_indices)) + 100
    cur_seq = int(cur_idx + seq_offset)
    next_cut_seq = int(next_cut_idx + seq_offset) if has_next_cut else 0

    # Optional grain variance products forwarded to UnifiedEngine when supplied
    has_gvl = cur_split.grain_var_luma is not None and tuple(cur_split.grain_var_luma.shape) == (ch, cw)
    has_gvb = cur_split.grain_var_band is not None and tuple(cur_split.grain_var_band.shape) == (ch, cw, 3)

    # Build per-16x16-cell paths from cur_idx to each candidate donor via true Lagrangian multi-hop chaining.
    # MUST-FIX #2: surface EVERY dropped donor and its exact reason in `dropped_donors` (zero silent skips!).
    donors_payload, dropped_donors, oob_cells_total, cells_total, forwarded_donor_gv_count = _build_frame_donors_payload(
        source=source,
        cur_idx=cur_idx,
        candidate_donors=candidate_donors,
        motion_source=motion_source,
        H=H,
        W=W,
        ch=ch,
        cw=cw,
    )

    source_bits = int(getattr(source, "source_bits", 10))
    exe = ensure_engine_bridge_exe(engine_root=engine_root)

    with tempfile.TemporaryDirectory(prefix="td_unified_run_") as tmp_dir:
        req_path = os.path.join(tmp_dir, "engine_req.bin")
        with open(req_path, "wb") as fh:
            fh.write(b"TDU4")
            fh.write(
                struct.pack(
                    "<iiiQiiidiiiiiiiBBBQii",
                    W4,
                    H4,
                    source_bits,
                    cur_seq,
                    len(donors_payload),
                    1,  # PictureForm::GrainSplit
                    rule_idx,
                    strength,
                    fp32_solver,
                    h_mode_int,
                    1 if has_gvl else 0,
                    1 if has_gvb else 0,
                    max_back,
                    max_ahead,
                    plan_int,
                    enable_ramps,
                    1 if is_cut_at_cur else 0,
                    1 if has_next_cut else 0,
                    next_cut_seq,
                    len(evidence_rows),
                    len(warmup_indices),
                )
            )
            # Chronological QualityPattern::FrameRoleEvidence sequence (optional)
            for e_fi, q_sc, s_mean, s_p90, s_max, c1, c2, e_cut, e_fade in evidence_rows:
                fh.write(
                    struct.pack(
                        "<QddddddBB",
                        int(e_fi + seq_offset),
                        float(q_sc),
                        float(s_mean),
                        float(s_p90),
                        float(s_max),
                        float(c1),
                        float(c2),
                        1 if e_cut else 0,
                        1 if e_fade else 0,
                    )
                )
            # Sequential warm-up frames (< cur_idx)
            for w_fi in warmup_indices:
                w_cut = 1 if (respect_cuts and w_fi in cuts_set) else 0
                fh.write(struct.pack("<QB", int(w_fi + seq_offset), w_cut))
                fh.write(_pack_quality_block(w_fi, seq_offset, use_detector, evidence_idx_set, quality_by_idx))
            # Current frame quality + luma + optional grain variance maps
            fh.write(_pack_quality_block(cur_idx, seq_offset, use_detector, evidence_idx_set, quality_by_idx))
            fh.write(np.ascontiguousarray(cur_clean_y, dtype=np.float64).tobytes())
            if has_gvl:
                assert cur_split.grain_var_luma is not None
                fh.write(np.ascontiguousarray(cur_split.grain_var_luma.detach().cpu().numpy(), dtype=np.float64).tobytes())
            if has_gvb:
                assert cur_split.grain_var_band is not None
                fh.write(np.ascontiguousarray(cur_split.grain_var_band.detach().cpu().numpy(), dtype=np.float64).tobytes())
            # Offered donors
            for d_idx, d_y, d_gvl, d_gvb, cells_list in donors_payload:
                d_seq = int(d_idx + seq_offset)
                fh.write(struct.pack("<Qiiii", d_seq, cw, ch, 1 if d_gvl is not None else 0, 1 if d_gvb is not None else 0))
                fh.write(_pack_quality_block(d_idx, seq_offset, use_detector, evidence_idx_set, quality_by_idx))
                fh.write(np.ascontiguousarray(d_y, dtype=np.float64).tobytes())
                if d_gvl is not None:
                    fh.write(np.ascontiguousarray(d_gvl, dtype=np.float64).tobytes())
                if d_gvb is not None:
                    fh.write(np.ascontiguousarray(d_gvb, dtype=np.float64).tobytes())
                for vx, vy, unc, fb, cov in cells_list:
                    fh.write(struct.pack("<ddddB", vx, vy, unc, fb, cov))

        proc = subprocess.run([exe, "--run-unified", tmp_dir], capture_output=True, text=True, timeout=120)
        if proc.returncode != 0:
            raise RuntimeError(
                f"td_engine_bridge --run-unified failed (rc={proc.returncode}): {proc.stderr}"
            )
        out_clean = np.fromfile(os.path.join(tmp_dir, "engine_out.bin"), dtype=np.float64)
        expected_elems = H4 * W4
        if out_clean.size != expected_elems:
            raise RuntimeError(
                f"td_engine_bridge --run-unified output size mismatch: got {out_clean.size}, expected {expected_elems}"
            )
        if not np.isfinite(out_clean).all():
            nf_cnt = int(np.count_nonzero(~np.isfinite(out_clean)))
            raise RuntimeError(
                f"td_engine_bridge --run-unified output contains {nf_cnt} non-finite elements (fail-closed)."
            )
        out_clean = out_clean.reshape(H4, W4)
        with open(os.path.join(tmp_dir, "engine_status.txt"), "r", encoding="utf-8") as fh:
            status_txt = fh.read().strip()

    parsed = _parse_engine_status_txt(
        status_txt=status_txt,
        seq_offset=seq_offset,
        default_plan=plan_token_req,
        default_max_back=max_back,
        default_max_ahead=max_ahead,
        default_warmup=len(warmup_indices),
        default_enable_ramps=bool(enable_ramps != 0),
    )
    chosen_donors = list(parsed["chosen_donors"])
    out_y, out_uv, clean_out_y = _reattach_present_grain_and_untouched_chroma(
        out_clean_np=out_clean,
        cur_split=cur_split,
        source_bits=source_bits,
        device=device,
    )

    actual_fn = getattr(source, "motion_source_actual", None)
    ms_actual = str(actual_fn(motion_source)) if callable(actual_fn) else motion_source

    return out_y, out_uv, clean_out_y, {
        "engine_commit": VP_TD_ENGINE_COMMIT,
        "engine_exe": exe,
        "engine_status": status_txt,
        "donor_plan": str(parsed["plan"]),
        "max_back": int(parsed["max_back"]),
        "max_ahead": int(parsed["max_ahead"]),
        "enable_donor_ramps": bool(parsed["enable_donor_ramps"]),
        "h_cells_with_seq": int(parsed["h_cells_with_seq"]),
        "effective_fade_frames": int(parsed["effective_fade_frames"]),
        "chosen_donors": chosen_donors,
        "chosen_donor_indices": [int(d["frame_idx"]) for d in chosen_donors],
        "selected_donors": tuple(int(d["frame_idx"]) for d in chosen_donors),
        "warmup_frames_fed": int(parsed["warmup"]),
        "detector_records_count": int(parsed["detector_records"]),
        "quality_source": quality_source,
        "donors_offered": len(donors_payload),
        "dropped_donors": dropped_donors,
        "oob_cells_marked_covered": oob_cells_total,
        "cells_total": cells_total,
        "forwarded_grain_var_luma": has_gvl,
        "forwarded_grain_var_band": has_gvb,
        "forwarded_donor_grain_var_count": forwarded_donor_gv_count,
        "motion_source_requested": motion_source,
        "motion_source_actual": ms_actual,
    }


def run_vp_td_engine_sequence(
    source: TdFrameSource,
    frame_indices: Sequence[int],
    switches: Dict[str, Any],
    device: torch.device,
    engine_root: str = VP_TD_ENGINE_ROOT,
) -> List[Tuple[torch.Tensor, torch.Tensor, torch.Tensor, Dict[str, Any]]]:
    """Run `D:\\codex\\vp-td-engine` (1d1b4463) `TdV2::UnifiedEngine` statefully across `frame_indices`
    using ONE persistent C++ `UnifiedEngine` instance (`--run-unified-seq`, TDS1).

    `Memory::ramps`, `Memory::hcells`, and `CarriedFrameTracker` persist naturally across every frame
    in `frame_indices`. When `len(frame_indices) == 1` (cold single-frame negative control), ONLY that
    single frame is processed with zero artificial warmup so donors join cold at `1 / effectiveFadeFrames`.

    Returns a list of `(out_y, out_uv, clean_out_y, diagnostics)` tuples aligned 1:1 with `frame_indices`.
    """
    seq_indices = [int(fi) for fi in frame_indices]
    if not seq_indices:
        return []

    # Validate every target frame's pre-separated grain split upfront BEFORE invoking or compiling the C++ bridge
    # so missing or single-frame inputs fail fast with MissingSharedProductError (Owner Change #18).
    splits_by_pos: List[Any] = []
    H4 = W4 = 0
    for pos, cur_idx in enumerate(seq_indices):
        sp = source.grain_split(cur_idx)
        assert_not_single_frame_grain_split(sp, frame_idx=cur_idx)
        if sp is None or sp.clean_y is None or sp.grain_y is None:
            raise MissingSharedProductError(
                f"Preset ENGINE requires pre-separated shared grain-split input files for frame {cur_idx}."
            )
        if pos == 0:
            H4, W4 = int(sp.clean_y.shape[0]), int(sp.clean_y.shape[1])
        elif tuple(sp.clean_y.shape) != (H4, W4):
            raise ValueError(
                f"Inconsistent frame geometry at frame {cur_idx}: got {tuple(sp.clean_y.shape)}, expected {(H4, W4)}"
            )
        splits_by_pos.append(sp)

    cfg = _parse_engine_switches(switches)
    rule_idx = int(cfg["rule_idx"])
    max_back = int(cfg["max_back"])
    max_ahead = int(cfg["max_ahead"])
    respect_cuts = bool(cfg["respect_cuts"])
    plan_token_req = str(cfg["plan_token_req"])
    plan_int = int(cfg["plan_int"])
    enable_ramps = int(cfg["enable_ramps"])
    motion_source = str(cfg["motion_source"])
    strength = float(cfg["strength"])
    fp32_solver = int(cfg["fp32_solver"])
    h_mode_int = int(cfg["h_mode_int"])

    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    cw = (W4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX
    ch = (H4 + K_ENGINE_CELL_PX - 1) // K_ENGINE_CELL_PX
    source_bits = int(getattr(source, "source_bits", 10))
    cuts_sorted = tuple(sorted(int(c) for c in getattr(source, "cuts", ())))
    cuts_set = set(cuts_sorted)

    # Scan per-frame quality / coding evidence across the full sequence window (including look-behind + lead)
    min_fi = min(seq_indices)
    max_fi = max(seq_indices)
    ev_lo = max(int(source.lo), min_fi - K_CARRIED_MAX_AGE_FRAMES - K_ROLE_DETECTOR_MAX_LEAD)
    ev_hi = min(int(source.hi), max_fi + max_ahead + K_ROLE_DETECTOR_MAX_LEAD)
    quality_by_idx: Dict[int, Dict[str, Any]] = {}
    for fi in range(ev_lo, ev_hi + 1):
        qd = _read_frame_quality_dict(source, fi)
        if qd is not None:
            quality_by_idx[int(fi)] = qd

    if not quality_by_idx:
        quality_source = "absent_unknown"
        use_detector = False
    elif any(bool(q.get("use_detector", False)) for q in quality_by_idx.values()):
        quality_source = "source_frame_role_detector"
        use_detector = True
    else:
        quality_source = "source_frame_quality"
        use_detector = False

    evidence_rows: List[Tuple[int, float, float, float, float, float, float, bool, bool]] = []
    evidence_idx_set: set = set()
    if use_detector:
        for fi in sorted(quality_by_idx.keys()):
            row = _parse_detector_evidence(quality_by_idx[fi], fi, respect_cuts, cuts_set)
            evidence_rows.append(row)
            evidence_idx_set.add(fi)

    # Build per-frame candidate pools and Lagrangian multi-hop paths
    frame_records: List[Dict[str, Any]] = []
    all_seq_indices: List[int] = list(seq_indices) + [r[0] for r in evidence_rows]
    for fi, qd in quality_by_idx.items():
        co_idx = _extract_copy_of_idx(qd, fi)
        if co_idx is not None:
            all_seq_indices.append(int(co_idx))

    for pos, (cur_idx, cur_split) in enumerate(zip(seq_indices, splits_by_pos)):
        if respect_cuts:
            scene_lo, scene_hi = _enclosing_scene_bounds(cur_idx, source.lo, source.hi, cuts_sorted)
        else:
            scene_lo, scene_hi = int(source.lo), int(source.hi)

        is_cut_at_cur = bool(respect_cuts and (cur_idx in cuts_set))
        future_cuts = [c for c in cuts_sorted if c > cur_idx] if respect_cuts else []
        has_next_cut = len(future_cuts) > 0
        next_cut_idx = future_cuts[0] if has_next_cut else 0
        if has_next_cut:
            all_seq_indices.append(int(next_cut_idx))

        q_lo_raw, q_hi_raw = source.queue_range(cur_idx)
        queue_lo = max(int(source.lo), int(q_lo_raw))
        queue_hi = min(int(source.hi), int(q_hi_raw))
        if queue_lo > cur_idx:
            queue_lo = cur_idx
        if queue_hi < cur_idx:
            queue_hi = cur_idx

        reach_lo = max(int(source.lo), scene_lo, queue_lo, cur_idx - max_back)
        reach_hi = min(int(source.hi), scene_hi, queue_hi, cur_idx + max_ahead)
        effective_back_floor = max(int(source.lo), scene_lo, cur_idx - max_back)
        allow_carried_history = (queue_lo < cur_idx) and (queue_lo <= effective_back_floor)
        past_limit_lo = (
            max(int(source.lo), scene_lo, cur_idx - K_CARRIED_MAX_AGE_FRAMES)
            if allow_carried_history
            else max(int(source.lo), scene_lo, queue_lo)
        )

        in_reach_donors = [fi for fi in range(reach_lo, reach_hi + 1) if fi != cur_idx]
        earlier_carried_candidates: List[int] = []
        if allow_carried_history and past_limit_lo < reach_lo:
            if use_detector:
                earlier_carried_candidates = _detector_carried_peak_candidates(
                    evidence_rows, past_limit_lo, reach_lo
                )
            else:
                for fi in range(past_limit_lo, reach_lo):
                    qd = quality_by_idx.get(fi)
                    if qd is None:
                        continue
                    st_i, _sc, _sv, _pr, ex_copy, _ck, _co = _parse_explicit_quality(qd, fi)
                    if st_i in (2, 3) and not ex_copy:
                        earlier_carried_candidates.append(fi)

        candidate_donors = sorted(set(in_reach_donors) | set(earlier_carried_candidates))
        all_seq_indices.extend(candidate_donors)

        has_gvl = cur_split.grain_var_luma is not None and tuple(cur_split.grain_var_luma.shape) == (ch, cw)
        has_gvb = cur_split.grain_var_band is not None and tuple(cur_split.grain_var_band.shape) == (ch, cw, 3)

        donors_payload, dropped_donors, oob_cells_total, cells_total, forwarded_donor_gv_count = (
            _build_frame_donors_payload(
                source=source,
                cur_idx=cur_idx,
                candidate_donors=candidate_donors,
                motion_source=motion_source,
                H=H,
                W=W,
                ch=ch,
                cw=cw,
            )
        )

        frame_records.append(
            {
                "pos": pos,
                "cur_idx": cur_idx,
                "cur_split": cur_split,
                "cur_clean_y": cur_split.clean_y.detach().cpu().numpy().astype(np.float64),
                "is_cut_at_cur": is_cut_at_cur,
                "has_next_cut": has_next_cut,
                "next_cut_idx": next_cut_idx,
                "has_gvl": has_gvl,
                "has_gvb": has_gvb,
                "donors_payload": donors_payload,
                "dropped_donors": dropped_donors,
                "oob_cells_total": oob_cells_total,
                "cells_total": cells_total,
                "forwarded_donor_gv_count": forwarded_donor_gv_count,
            }
        )

    seq_offset = max(0, -min(all_seq_indices)) + 100
    exe = ensure_engine_bridge_exe(engine_root=engine_root)

    with tempfile.TemporaryDirectory(prefix="td_unified_seq_") as tmp_dir:
        req_path = os.path.join(tmp_dir, "engine_seq_req.bin")
        with open(req_path, "wb") as fh:
            fh.write(b"TDS1")
            fh.write(
                struct.pack(
                    "<iiiiidiiiiiBii",
                    W4,
                    H4,
                    source_bits,
                    1,  # PictureForm::GrainSplit
                    rule_idx,
                    strength,
                    fp32_solver,
                    h_mode_int,
                    max_back,
                    max_ahead,
                    plan_int,
                    enable_ramps,
                    len(evidence_rows),
                    len(frame_records),
                )
            )
            for e_fi, q_sc, s_mean, s_p90, s_max, c1, c2, e_cut, e_fade in evidence_rows:
                fh.write(
                    struct.pack(
                        "<QddddddBB",
                        int(e_fi + seq_offset),
                        float(q_sc),
                        float(s_mean),
                        float(s_p90),
                        float(s_max),
                        float(c1),
                        float(c2),
                        1 if e_cut else 0,
                        1 if e_fade else 0,
                    )
                )

            for rec in frame_records:
                cur_idx = int(rec["cur_idx"])
                cur_split = rec["cur_split"]
                cur_seq = int(cur_idx + seq_offset)
                next_cut_seq = int(rec["next_cut_idx"] + seq_offset) if rec["has_next_cut"] else 0
                donors_payload = rec["donors_payload"]
                fh.write(
                    struct.pack(
                        "<QBBQiii",
                        cur_seq,
                        1 if rec["is_cut_at_cur"] else 0,
                        1 if rec["has_next_cut"] else 0,
                        next_cut_seq,
                        1 if rec["has_gvl"] else 0,
                        1 if rec["has_gvb"] else 0,
                        len(donors_payload),
                    )
                )
                fh.write(_pack_quality_block(cur_idx, seq_offset, use_detector, evidence_idx_set, quality_by_idx))
                fh.write(np.ascontiguousarray(rec["cur_clean_y"], dtype=np.float64).tobytes())
                if rec["has_gvl"]:
                    assert cur_split.grain_var_luma is not None
                    fh.write(
                        np.ascontiguousarray(cur_split.grain_var_luma.detach().cpu().numpy(), dtype=np.float64).tobytes()
                    )
                if rec["has_gvb"]:
                    assert cur_split.grain_var_band is not None
                    fh.write(
                        np.ascontiguousarray(cur_split.grain_var_band.detach().cpu().numpy(), dtype=np.float64).tobytes()
                    )
                for d_idx, d_y, d_gvl, d_gvb, cells_list in donors_payload:
                    d_seq = int(d_idx + seq_offset)
                    fh.write(
                        struct.pack(
                            "<Qiiii", d_seq, cw, ch, 1 if d_gvl is not None else 0, 1 if d_gvb is not None else 0
                        )
                    )
                    fh.write(_pack_quality_block(d_idx, seq_offset, use_detector, evidence_idx_set, quality_by_idx))
                    fh.write(np.ascontiguousarray(d_y, dtype=np.float64).tobytes())
                    if d_gvl is not None:
                        fh.write(np.ascontiguousarray(d_gvl, dtype=np.float64).tobytes())
                    if d_gvb is not None:
                        fh.write(np.ascontiguousarray(d_gvb, dtype=np.float64).tobytes())
                    for vx, vy, unc, fb, cov in cells_list:
                        fh.write(struct.pack("<ddddB", vx, vy, unc, fb, cov))

        proc = subprocess.run([exe, "--run-unified-seq", tmp_dir], capture_output=True, text=True, timeout=180)
        if proc.returncode != 0:
            raise RuntimeError(
                f"td_engine_bridge --run-unified-seq failed (rc={proc.returncode}): {proc.stderr}"
            )

        out_clean_all = np.fromfile(os.path.join(tmp_dir, "engine_seq_out.bin"), dtype=np.float64)
        expected_elems = len(frame_records) * H4 * W4
        if out_clean_all.size != expected_elems:
            raise RuntimeError(
                f"td_engine_bridge --run-unified-seq output size mismatch: got {out_clean_all.size}, expected {expected_elems}"
            )
        if not np.isfinite(out_clean_all).all():
            nf_cnt = int(np.count_nonzero(~np.isfinite(out_clean_all)))
            raise RuntimeError(
                f"td_engine_bridge --run-unified-seq output contains {nf_cnt} non-finite elements (fail-closed)."
            )
        out_clean_all = out_clean_all.reshape(len(frame_records), H4, W4)

        with open(os.path.join(tmp_dir, "engine_seq_status.txt"), "r", encoding="utf-8") as fh:
            status_txt = fh.read().strip()

    parsed_frames = _parse_engine_seq_status_txt(
        status_txt=status_txt,
        expected_frames=len(frame_records),
        seq_offset=seq_offset,
        default_plan=plan_token_req,
        default_max_back=max_back,
        default_max_ahead=max_ahead,
        default_enable_ramps=bool(enable_ramps != 0),
    )

    actual_fn = getattr(source, "motion_source_actual", None)
    ms_actual = str(actual_fn(motion_source)) if callable(actual_fn) else motion_source

    results: List[Tuple[torch.Tensor, torch.Tensor, torch.Tensor, Dict[str, Any]]] = []
    for pos, (rec, pf) in enumerate(zip(frame_records, parsed_frames)):
        cur_split = rec["cur_split"]
        chosen_donors = list(pf["chosen_donors"])
        out_y, out_uv, clean_out_y = _reattach_present_grain_and_untouched_chroma(
            out_clean_np=out_clean_all[pos],
            cur_split=cur_split,
            source_bits=source_bits,
            device=device,
        )
        diag: Dict[str, Any] = {
            "frame_idx": int(rec["cur_idx"]),
            "seq_pos": int(pos),
            "sequence_length": len(frame_records),
            "engine_commit": VP_TD_ENGINE_COMMIT,
            "engine_exe": exe,
            "engine_status": str(pf["status"]),
            "donor_plan": str(pf["plan"]),
            "max_back": int(pf["max_back"]),
            "max_ahead": int(pf["max_ahead"]),
            "enable_donor_ramps": bool(pf["enable_donor_ramps"]),
            "h_cells_with_seq": int(pf["h_cells_with_seq"]),
            "effective_fade_frames": int(pf["effective_fade_frames"]),
            "chosen_donors": chosen_donors,
            "chosen_donor_indices": [int(d["frame_idx"]) for d in chosen_donors],
            "selected_donors": tuple(int(d["frame_idx"]) for d in chosen_donors),
            "warmup_frames_fed": 0,
            "detector_records_count": int(pf["detector_records"]),
            "quality_source": quality_source,
            "donors_offered": len(rec["donors_payload"]),
            "dropped_donors": rec["dropped_donors"],
            "oob_cells_marked_covered": int(rec["oob_cells_total"]),
            "cells_total": int(rec["cells_total"]),
            "forwarded_grain_var_luma": bool(rec["has_gvl"]),
            "forwarded_grain_var_band": bool(rec["has_gvb"]),
            "forwarded_donor_grain_var_count": int(rec["forwarded_donor_gv_count"]),
            "motion_source_requested": motion_source,
            "motion_source_actual": ms_actual,
        }
        results.append((out_y, out_uv, clean_out_y, diag))
    return results
