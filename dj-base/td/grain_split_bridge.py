"""grain_split_bridge.py: Read-only C++ bridge to unmodified C:\\dev\\vp-train2-build (commit 985feb71c).

NEVER modifies or writes a single file inside `C:\\dev\\vp-train2-build` or `td/cache/`.
Compiles `td/cpp/td_grain_split_bridge.cpp` against the unchanged VP-V headers
(`GrainLevel.h`, `GrainSplit.h`, `ComposedVectors.h`, `WarpSampler.h`) into a local temp build cache
directory so:
  1. MAIN-column TD evaluation uses VP-V's real unchanged multi-frame luma-only grain separator
     (`GrainLevel.h`, CPU law v5: L1 NLF_t + L2 coherence gate + Option B 8-back / configurable-ahead
     NeighbourWiener, strictly `clean_uv=None, grain_uv=None`).
  2. Red-Team negative-control physics tests can invoke unchanged single-frame `GrainSplit.h` on the
     exact same frames to prove multi-frame preservation beats single-frame spatial Wiener and that
     single-frame output is rejected loudly by `assert_multiframe_grain_split` and `TdPipeline.run`.
"""
from __future__ import annotations

import dataclasses
import hashlib
import math
import os
import re
import struct
import subprocess
import tempfile
from collections.abc import Mapping
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union

import numpy as np
import torch

from td.contracts_td import GrainSplitFrame, MissingSharedProductError
from td.inputs_td import (
    VPV_MULTIFRAME_SEPARATOR_COMMIT,
    VPV_MULTIFRAME_SPLIT_LAW_TAG,
)

VPV_TRAIN2_BUILD_ROOT: str = r"C:\dev\vp-train2-build"
VPV_PRODUCT_COMMIT: str = VPV_MULTIFRAME_SEPARATOR_COMMIT

VCVARS64_CANDIDATES: Tuple[str, ...] = (
    r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
)

_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')


class GrainSplitBridgeUnavailableError(RuntimeError):
    """Raised visibly when the read-only VP-V GrainLevel.h C++ bridge cannot be built or located."""


def _find_vcvars64() -> Optional[str]:
    for p in VCVARS64_CANDIDATES:
        if os.path.isfile(p):
            return p
    return None


def _bridge_cpp_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "cpp", "td_grain_split_bridge.cpp")


def _read_vpv_git_head_prefix(vpv_root: str, length: int = 9) -> Optional[str]:
    """Read short git HEAD commit SHA from `vpv_root` (supports normal repos and git worktrees)."""
    git_entry = os.path.join(vpv_root, ".git")
    if os.path.isfile(git_entry):
        try:
            with open(git_entry, "r", encoding="utf-8") as fh:
                line = fh.read().strip()
        except OSError:
            return None
        if not line.startswith("gitdir:"):
            return None
        raw_gd = line.split(":", 1)[1].strip()
        git_dir = raw_gd if os.path.isabs(raw_gd) else os.path.normpath(os.path.join(vpv_root, raw_gd))
    elif os.path.isdir(git_entry):
        git_dir = git_entry
    else:
        return None

    head_path = os.path.join(git_dir, "HEAD")
    if not os.path.isfile(head_path):
        return None
    try:
        with open(head_path, "r", encoding="utf-8") as fh:
            ref = fh.read().strip()
    except OSError:
        return None
    if ref.startswith("ref:"):
        rel = ref.split(":", 1)[1].strip()
        search_dirs = [git_dir]
        commondir_file = os.path.join(git_dir, "commondir")
        if os.path.isfile(commondir_file):
            try:
                with open(commondir_file, "r", encoding="utf-8") as fh:
                    cd_rel = fh.read().strip()
                search_dirs.append(
                    cd_rel if os.path.isabs(cd_rel) else os.path.normpath(os.path.join(git_dir, cd_rel))
                )
            except OSError:
                pass
        for sdir in search_dirs:
            ref_file = os.path.join(sdir, *rel.split("/"))
            if os.path.isfile(ref_file):
                try:
                    with open(ref_file, "r", encoding="utf-8") as fh:
                        return fh.read().strip()[:length]
                except OSError:
                    continue
            packed = os.path.join(sdir, "packed-refs")
            if os.path.isfile(packed):
                try:
                    with open(packed, "r", encoding="utf-8") as fh:
                        for ln in fh:
                            if not ln.startswith("#") and ln.strip().endswith(rel):
                                return ln.split()[0][:length]
                except OSError:
                    continue
        return None
    return ref[:length] if ref else None


def collect_transitive_grain_split_sources(
    vpv_root: str = VPV_TRAIN2_BUILD_ROOT,
    bridge_cpp: Optional[str] = None,
) -> List[Tuple[str, str]]:
    """Recursively walk all `#include` directives starting from `td_grain_split_bridge.cpp`
    across `vpv_root/src` and local directories.

    Returns deterministically sorted `(norm_rel_key, abs_path)` pairs.
    """
    src_inc = os.path.abspath(os.path.join(vpv_root, "src"))
    b_cpp = os.path.abspath(bridge_cpp or _bridge_cpp_path())
    visited: Dict[str, str] = {}
    queue: List[str] = [b_cpp] if os.path.isfile(b_cpp) else []

    def _rel_key(ap: str) -> str:
        ap_norm = os.path.abspath(ap)
        if ap_norm == b_cpp:
            return "td/cpp/td_grain_split_bridge.cpp"
        try:
            rel = os.path.relpath(ap_norm, src_inc)
            if not rel.startswith(".."):
                return "vp_train2_build/src/" + rel.replace("\\", "/")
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


def _source_signature(vpv_root: str, bridge_cpp: Optional[str] = None) -> str:
    """Hash normalized relative paths + exact file contents of the complete transitive include closure."""
    h = hashlib.sha256()
    entries = collect_transitive_grain_split_sources(vpv_root=vpv_root, bridge_cpp=bridge_cpp)
    for rel_key, ap in entries:
        h.update(rel_key.encode("utf-8"))
        h.update(b":")
        with open(ap, "rb") as fh:
            h.update(fh.read())
        h.update(b";")
    return h.hexdigest()[:16]


def ensure_grain_split_bridge_exe(
    vpv_root: str = VPV_TRAIN2_BUILD_ROOT,
    build_root: Optional[str] = None,
) -> str:
    """Build (if not already cached) and return path to `td_grain_split_bridge.exe` outside vp-train2-build."""
    src_inc = os.path.join(vpv_root, "src")
    grain_level_h = os.path.join(src_inc, "VP-V", "modules", "repair", "grain_split", "GrainLevel.h")
    grain_split_h = os.path.join(src_inc, "VP-V", "modules", "repair", "grain_split", "GrainSplit.h")
    bridge_cpp = _bridge_cpp_path()

    for req in (bridge_cpp, grain_level_h, grain_split_h):
        if not os.path.isfile(req):
            raise GrainSplitBridgeUnavailableError(
                f"Missing required C++ source/header for VP-V grain-split bridge: {req}"
            )

    sig = _source_signature(vpv_root)
    base_dir = build_root or os.path.join(tempfile.gettempdir(), "dj_base_td_grain_split_bridge")
    out_dir = os.path.join(base_dir, sig)
    exe_path = os.path.join(out_dir, "td_grain_split_bridge.exe")
    if os.path.isfile(exe_path):
        return exe_path

    vcvars = _find_vcvars64()
    if vcvars is None:
        raise GrainSplitBridgeUnavailableError(
            f"MSVC vcvars64.bat not found in {VCVARS64_CANDIDATES}; cannot build read-only VP-V grain-split bridge."
        )

    os.makedirs(out_dir, exist_ok=True)
    bat_path = os.path.join(out_dir, "build_gs_bridge.bat")
    bat_content = "\r\n".join(
        [
            "@echo off",
            f'call "{vcvars}" >nul || exit /b 1',
            (
                'cl /nologo /std:c++17 /EHsc /O2 /fp:precise /W3 /D_CRT_SECURE_NO_WARNINGS '
                f'/I "{src_inc}" "{bridge_cpp}" '
                f'/Fo"{out_dir}\\\\" /Fe"{exe_path}" kernel32.lib || exit /b 1'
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
        raise GrainSplitBridgeUnavailableError(
            f"Failed to compile td_grain_split_bridge.exe (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return exe_path


def _parse_gs_status_txt(status_txt: str, expected_frames: int) -> Tuple[Dict[str, Any], List[Dict[str, Any]]]:
    """Parse `gs_status.txt` header and per-frame status lines emitted by `td_grain_split_bridge.exe`."""
    header: Dict[str, Any] = {"law_version": 0, "unit_version": 0, "commit": VPV_PRODUCT_COMMIT}
    per_frame: Dict[int, Dict[str, Any]] = {}

    for raw_ln in status_txt.splitlines():
        ln = raw_ln.strip()
        if not ln:
            continue
        if ln.startswith("law_version="):
            for tok in ln.split():
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k in ("law_version", "unit_version"):
                    header[k] = int(v)
                elif k == "commit":
                    header[k] = v
        elif ln.startswith("frame "):
            toks = ln.split()
            if len(toks) < 2:
                continue
            fi = int(toks[1])
            entry: Dict[str, Any] = {
                "frame_idx": fi,
                "mode": "SingleFrame",
                "neighbours_used": 0,
                "mean_keff": 0.0,
                "back": 0,
                "ahead": 0,
                "dropped_repeat": 0,
                "fallback_pixels": 0,
                "pixels": 0,
                "psd_white": False,
                "nonfinite": 0,
            }
            for tok in toks[2:]:
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k == "mode":
                    entry["mode"] = v
                elif k in ("neighbours_used", "back", "ahead", "dropped_repeat", "fallback_pixels", "pixels", "nonfinite"):
                    entry[k] = int(v)
                elif k == "mean_keff":
                    entry[k] = float(v)
                elif k == "psd_white":
                    entry[k] = int(v) != 0
            per_frame[fi] = entry

    if len(per_frame) != expected_frames:
        raise RuntimeError(
            f"td_grain_split_bridge returned {len(per_frame)} frame status rows, expected {expected_frames}.\n"
            f"Status:\n{status_txt}"
        )
    ordered = [per_frame[i] for i in range(expected_frames)]
    return header, ordered


def _make_grain_split_frame(
    *,
    frame_idx: int,
    film_y: torch.Tensor,
    film_uv: torch.Tensor,
    clean_y: torch.Tensor,
    grain_y: torch.Tensor,
    separator_tag: str,
    split_law: str,
    separator_commit: str,
    separator_mode: str,
    neighbours_used: int,
    mean_keff: float,
    back_frames: int,
    ahead_frames: int,
    law_version: int,
    nonfinite_pixels: int = 0,
    fallback_pixels: int = 0,
    dropped_repeat: bool = False,
    psd_white: bool = False,
) -> GrainSplitFrame:
    """Build a strictly luma-only `GrainSplitFrame` (`clean_uv=None, grain_uv=None`) carrying full
    C++ provenance metadata whether or not optional dataclass fields exist on `GrainSplitFrame`."""
    dc_field_names = {f.name for f in dataclasses.fields(GrainSplitFrame)}
    extra_meta: Dict[str, Any] = {
        "separator_mode": str(separator_mode),
        "neighbours_used": int(neighbours_used),
        "mean_keff": float(mean_keff),
        "back_frames": int(back_frames),
        "ahead_frames": int(ahead_frames),
        "law_version": int(law_version),
        "nonfinite_pixels": int(nonfinite_pixels),
        "fallback_pixels": int(fallback_pixels),
        "dropped_repeat": bool(dropped_repeat),
        "psd_white": bool(psd_white),
    }
    init_kwargs: Dict[str, Any] = {
        "frame_idx": int(frame_idx),
        "film_y": film_y,
        "film_uv": film_uv,
        "clean_y": clean_y,
        "grain_y": grain_y,
        "clean_uv": None,
        "grain_uv": None,
        "grain_var_luma": None,
        "grain_var_band": None,
        "separator_tag": str(separator_tag),
        "split_law": str(split_law),
        "separator_commit": str(separator_commit),
    }
    deferred_attrs: Dict[str, Any] = {}
    for k, v in extra_meta.items():
        if k in dc_field_names:
            init_kwargs[k] = v
        else:
            deferred_attrs[k] = v

    sp = GrainSplitFrame(**init_kwargs)
    for k, v in deferred_attrs.items():
        setattr(sp, k, v)
    return sp


def _extract_flow_pair(
    flows_half: Optional[
        Union[
            Mapping[int, Tuple[torch.Tensor, torch.Tensor]],
            Sequence[Optional[Tuple[torch.Tensor, torch.Tensor]]],
        ]
    ],
    pair_k: int,
) -> Optional[Tuple[np.ndarray, np.ndarray]]:
    if flows_half is None:
        return None
    raw_pair: Optional[Tuple[torch.Tensor, torch.Tensor]] = None
    if isinstance(flows_half, Mapping):
        raw_pair = flows_half.get(pair_k)
    elif 0 <= pair_k < len(flows_half):
        raw_pair = flows_half[pair_k]
    if raw_pair is None:
        return None
    fwd_t, bwd_t = raw_pair
    fwd_np = np.ascontiguousarray(fwd_t.detach().cpu().numpy(), dtype="<f4")
    bwd_np = np.ascontiguousarray(bwd_t.detach().cpu().numpy(), dtype="<f4")
    if fwd_np.ndim != 3 or fwd_np.shape[0] < 2 or bwd_np.ndim != 3 or bwd_np.shape[0] < 2:
        raise ValueError(
            f"Expected flow pair {pair_k} shapes (2, fh, fw), got fwd={fwd_np.shape}, bwd={bwd_np.shape}"
        )
    if fwd_np.shape[-2:] != bwd_np.shape[-2:]:
        raise ValueError(
            f"Flow pair {pair_k} fwd/bwd grid mismatch: fwd={fwd_np.shape[-2:]}, bwd={bwd_np.shape[-2:]}"
        )
    return fwd_np[:2], bwd_np[:2]


def _extract_pair_trust(
    pair_trusts: Optional[Any],
    pair_k: int,
    expected_shape: Tuple[int, int],
) -> Optional[np.ndarray]:
    if pair_trusts is None:
        return None
    raw_t: Optional[Any] = None
    if isinstance(pair_trusts, Mapping):
        raw_t = pair_trusts.get(pair_k)
    elif 0 <= pair_k < len(pair_trusts):
        raw_t = pair_trusts[pair_k]
    if raw_t is None:
        return None
    if torch.is_tensor(raw_t):
        arr = np.ascontiguousarray(raw_t.detach().cpu().numpy(), dtype="<f4")
    else:
        arr = np.ascontiguousarray(np.asarray(raw_t), dtype="<f4")
    if arr.shape != expected_shape:
        raise ValueError(
            f"Trust grid for flow pair {pair_k} has shape {arr.shape}, expected {expected_shape}"
        )
    return arr


def _run_grain_split_cli(
    *,
    mode_flag: str,
    frames_yu: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    flows_half: Optional[
        Union[
            Mapping[int, Tuple[torch.Tensor, torch.Tensor]],
            Sequence[Optional[Tuple[torch.Tensor, torch.Tensor]]],
        ]
    ],
    source_bits: int,
    source_hz: float,
    max_back: int,
    max_ahead: int,
    vpv_root: str,
    cuts: Sequence[int] = (),
    fades: Sequence[int] = (),
    epochs: Optional[Sequence[int]] = None,
    pair_trusts: Optional[Any] = None,
) -> Tuple[np.ndarray, Dict[str, Any], List[Dict[str, Any]], str, List[int], List[int], List[int]]:
    n_frames = len(frames_yu)
    if n_frames <= 0:
        raise ValueError("frames_yu must contain at least one frame")
    bits = int(source_bits)
    if not (8 <= bits <= 16):
        raise ValueError(f"source_bits must be in [8, 16], got {bits}")
    hz = float(source_hz)
    if not math.isfinite(hz) or hz <= 0.0:
        raise ValueError(f"source_hz must be finite and > 0, got {source_hz!r}")
    mb = int(max_back)
    ma = int(max_ahead)
    if mb < 0 or ma < 0:
        raise ValueError(f"max_back ({mb}) and max_ahead ({ma}) must be >= 0")

    first_y = frames_yu[0][0]
    if first_y.ndim != 2:
        raise ValueError(f"Expected 2D luma tensor (H, W), got shape {tuple(first_y.shape)}")
    H4, W4 = int(first_y.shape[0]), int(first_y.shape[1])

    luma_planes: List[np.ndarray] = []
    for t, (fy, _fuv) in enumerate(frames_yu):
        if tuple(fy.shape) != (H4, W4):
            raise ValueError(f"Frame {t} luma shape {tuple(fy.shape)} does not match frame 0 {(H4, W4)}")
        luma_planes.append(np.ascontiguousarray(fy.detach().cpu().numpy(), dtype="<f4"))

    # Per-frame cut/fade/epoch metadata for TDG2 (H13).
    cuts_set = {int(c) for c in cuts}
    fades_set = {int(fv) for fv in fades}
    if epochs is not None:
        if len(epochs) != n_frames:
            raise ValueError(f"epochs length ({len(epochs)}) must match len(frames_yu) ({n_frames})")
        epoch_ids = [int(e) for e in epochs]
    else:
        epoch_ids = []
        cur_ep = 0
        for t in range(n_frames):
            if t > 0 and t in cuts_set:
                cur_ep += 1
            epoch_ids.append(cur_ep)

    resets: List[int] = []
    fading_flags: List[int] = []
    for t in range(n_frames):
        is_cut = t in cuts_set
        is_fade = t in fades_set
        if is_cut:
            resets.append(1)  # GrainLevel::Reset::Cut
        elif is_fade and (t == 0 or (t - 1) not in fades_set):
            resets.append(2)  # GrainLevel::Reset::FadeStart
        else:
            resets.append(0)  # GrainLevel::Reset::None
        fading_flags.append(1 if is_fade else 0)

    # H7: Validate flows_half BEFORE calling ensure_grain_split_bridge_exe(...)!
    num_flow_pairs = (n_frames - 1) if (mode_flag == "--split-multiframe" and n_frames > 1) else 0
    extracted_pairs: List[Optional[Tuple[np.ndarray, np.ndarray]]] = []
    extracted_trusts: List[Optional[np.ndarray]] = []
    flow_h = 0
    flow_w = 0
    valid_pair_count = 0
    for k in range(num_flow_pairs):
        ep = _extract_flow_pair(flows_half, k)
        tr: Optional[np.ndarray] = None
        if ep is not None:
            fh_k, fw_k = int(ep[0].shape[1]), int(ep[0].shape[2])
            if flow_w == 0 and flow_h == 0:
                flow_h, flow_w = fh_k, fw_k
            elif (fh_k, fw_k) != (flow_h, flow_w):
                raise ValueError(
                    f"Inconsistent flow grid at pair {k}: got ({fh_k}, {fw_k}), expected ({flow_h}, {flow_w})"
                )
            tr = _extract_pair_trust(pair_trusts, k, (fh_k, fw_k))
            valid_pair_count += 1
        extracted_pairs.append(ep)
        extracted_trusts.append(tr)

    if mode_flag == "--split-multiframe" and n_frames > 1:
        if flows_half is None or valid_pair_count == 0 or flow_w == 0 or flow_h == 0:
            raise MissingSharedProductError(
                f"run_vpv_multiframe_grain_split requires non-empty motion pairs for n_frames={n_frames}; "
                f"got flows_half={'None' if flows_half is None else f'{valid_pair_count} valid pairs'}."
            )
    elif flow_w == 0 or flow_h == 0:
        num_flow_pairs = 0
        extracted_pairs = []
        extracted_trusts = []

    exe = ensure_grain_split_bridge_exe(vpv_root=vpv_root)

    with tempfile.TemporaryDirectory(prefix="td_grain_split_run_") as tmp_dir:
        req_path = os.path.join(tmp_dir, "gs_req.bin")
        with open(req_path, "wb") as fh:
            fh.write(b"TDG2")
            fh.write(
                struct.pack(
                    "<iiiidiiiii",
                    W4,
                    H4,
                    n_frames,
                    bits,
                    hz,
                    mb,
                    ma,
                    flow_w,
                    flow_h,
                    num_flow_pairs,
                )
            )
            for t in range(n_frames):
                fh.write(struct.pack("<BBi", resets[t], fading_flags[t], epoch_ids[t]))
            for arr_y in luma_planes:
                fh.write(arr_y.tobytes())
            for ep, tr in zip(extracted_pairs, extracted_trusts):
                if ep is None:
                    fh.write(struct.pack("<B", 0))
                else:
                    fwd_np, bwd_np = ep
                    fh.write(struct.pack("<B", 1))
                    fh.write(np.ascontiguousarray(fwd_np[0], dtype="<f4").tobytes())
                    fh.write(np.ascontiguousarray(fwd_np[1], dtype="<f4").tobytes())
                    fh.write(np.ascontiguousarray(bwd_np[0], dtype="<f4").tobytes())
                    fh.write(np.ascontiguousarray(bwd_np[1], dtype="<f4").tobytes())
                    if tr is None:
                        fh.write(struct.pack("<B", 0))
                    else:
                        fh.write(struct.pack("<B", 1))
                        fh.write(np.ascontiguousarray(tr, dtype="<f4").tobytes())

        proc = subprocess.run([exe, mode_flag, tmp_dir], capture_output=True, text=True, timeout=180)
        status_path = os.path.join(tmp_dir, "gs_status.txt")
        if proc.returncode != 0:
            raise RuntimeError(
                f"td_grain_split_bridge {mode_flag} failed (rc={proc.returncode}): {proc.stderr}"
            )

        out_path = os.path.join(tmp_dir, "gs_out.bin")
        raw_out = np.fromfile(out_path, dtype="<f4")
        expected_elems = n_frames * 2 * H4 * W4
        if raw_out.size != expected_elems:
            raise RuntimeError(
                f"td_grain_split_bridge output size mismatch: got {raw_out.size} floats, expected {expected_elems}"
            )
        out_planes = raw_out.reshape(n_frames, 2, H4, W4)

        with open(status_path, "r", encoding="utf-8") as fh:
            status_txt = fh.read().strip()

    header_meta, frame_metas = _parse_gs_status_txt(status_txt, expected_frames=n_frames)
    bad_nf = [(int(fm["frame_idx"]), int(fm["nonfinite"])) for fm in frame_metas if int(fm["nonfinite"]) > 0]
    if bad_nf:
        raise RuntimeError(
            f"td_grain_split_bridge {mode_flag} emitted non-finite clean pixels (H6 fail-closed): {bad_nf}"
        )
    git_head = _read_vpv_git_head_prefix(vpv_root, length=9)
    resolved_commit = git_head if git_head else str(header_meta.get("commit", VPV_PRODUCT_COMMIT))
    return out_planes, header_meta, frame_metas, resolved_commit, resets, fading_flags, epoch_ids


def run_vpv_multiframe_grain_split(
    frames_yu: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    flows_half: Optional[
        Union[
            Mapping[int, Tuple[torch.Tensor, torch.Tensor]],
            Sequence[Optional[Tuple[torch.Tensor, torch.Tensor]]],
        ]
    ] = None,
    *,
    source_bits: int = 10,
    source_hz: float = 24.0,
    max_back: int = 8,
    max_ahead: int = 4,
    vpv_root: str = VPV_TRAIN2_BUILD_ROOT,
    device: torch.device = torch.device("cpu"),
    cuts: Sequence[int] = (),
    fades: Sequence[int] = (),
    fading: Sequence[int] = (),
    epochs: Optional[Sequence[int]] = None,
    pair_trusts: Optional[Any] = None,
) -> List[GrainSplitFrame]:
    """Run VP-V's unchanged C++ multi-frame luma separator (`GrainLevel.h`, law v5) on `frames_yu`.

    Strictly luma-only: EVERY returned `GrainSplitFrame` has `clean_uv=None, grain_uv=None`.
    """
    eff_fades = tuple(sorted({int(x) for x in fades} | {int(x) for x in fading}))
    out_planes, header_meta, frame_metas, commit_sha, resets, fading_flags, epoch_ids = _run_grain_split_cli(
        mode_flag="--split-multiframe",
        frames_yu=frames_yu,
        flows_half=flows_half,
        source_bits=source_bits,
        source_hz=source_hz,
        max_back=max_back,
        max_ahead=max_ahead,
        vpv_root=vpv_root,
        cuts=cuts,
        fades=eff_fades,
        epochs=epochs,
        pair_trusts=pair_trusts,
    )

    # H7 post-C++ guard: never tag 0-neighbour / SingleFrame output on eligible multi-frame positions as vpv_multiframe.
    n_frames = len(frames_yu)
    if n_frames > 1:
        mb_i = int(max_back)
        ma_i = int(max_ahead)
        for t, fm in enumerate(frame_metas):
            if resets[t] != 0 or fading_flags[t] != 0:
                continue
            lo_r = max(0, t - mb_i)
            hi_r = min(n_frames - 1, t + ma_i)
            reach_same_epoch = sum(1 for r in range(lo_r, hi_r + 1) if r != t and epoch_ids[r] == epoch_ids[t])
            if reach_same_epoch >= 2 and (str(fm["mode"]) == "SingleFrame" or int(fm["neighbours_used"]) == 0):
                raise MissingSharedProductError(
                    f"Multi-frame grain separator returned degraded output at non-cut/non-fade frame {t} "
                    f"(mode={fm['mode']!r}, neighbours_used={fm['neighbours_used']}, reachable={reach_same_epoch})."
                )
            elif reach_same_epoch == 1 and int(fm["neighbours_used"]) == 0:
                raise MissingSharedProductError(
                    f"Multi-frame grain separator used 0 neighbours at non-cut/non-fade frame {t} "
                    f"(mode={fm['mode']!r}, neighbours_used={fm['neighbours_used']}, reachable={reach_same_epoch})."
                )

    dev = torch.device(device)
    sep_tag = f"vpv_multiframe_{int(max_back)}back_{int(max_ahead)}ahead"
    law_ver = int(header_meta["law_version"])

    results: List[GrainSplitFrame] = []
    for t, ((fy, fuv), fm) in enumerate(zip(frames_yu, frame_metas)):
        film_y_t = fy.detach().to(device=dev, dtype=torch.float32).clone()
        film_uv_t = fuv.detach().to(device=dev, dtype=torch.float32).clone()
        clean_y_t = torch.from_numpy(out_planes[t, 0].copy()).to(device=dev, dtype=torch.float32)
        grain_y_t = torch.from_numpy(out_planes[t, 1].copy()).to(device=dev, dtype=torch.float32)
        results.append(
            _make_grain_split_frame(
                frame_idx=t,
                film_y=film_y_t,
                film_uv=film_uv_t,
                clean_y=clean_y_t,
                grain_y=grain_y_t,
                separator_tag=sep_tag,
                split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
                separator_commit=commit_sha,
                separator_mode=str(fm["mode"]),
                neighbours_used=int(fm["neighbours_used"]),
                mean_keff=float(fm["mean_keff"]),
                back_frames=int(fm["back"]),
                ahead_frames=int(fm["ahead"]),
                law_version=law_ver,
                nonfinite_pixels=int(fm["nonfinite"]),
                fallback_pixels=int(fm["fallback_pixels"]),
                dropped_repeat=bool(int(fm["dropped_repeat"]) != 0),
                psd_white=bool(fm["psd_white"]),
            )
        )
    return results


def run_vpv_singleframe_grain_split_for_negative_control(
    frames_yu: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    *,
    source_bits: int = 10,
    vpv_root: str = VPV_TRAIN2_BUILD_ROOT,
    device: torch.device = torch.device("cpu"),
) -> List[GrainSplitFrame]:
    """Run VP-V's unchanged single-frame `GrainSplit.h` strictly for Red-Team negative-control tests.

    Tagged `separator_tag='vpv_single_frame_neg_control'`, `split_law='kSplitLawSingle'`,
    `separator_mode='SingleFrame'`, `neighbours_used=0`, `law_version=0`, so TD runtime guards
    (`assert_not_single_frame_grain_split`, `assert_multiframe_grain_split`, `TdPipeline.run`)
    always reject its outputs loudly (Owner Change #18).
    """
    out_planes, _header_meta, frame_metas, commit_sha, _resets, _fading, _epochs = _run_grain_split_cli(
        mode_flag="--split-singleframe",
        frames_yu=frames_yu,
        flows_half=None,
        source_bits=source_bits,
        source_hz=24.0,
        max_back=0,
        max_ahead=0,
        vpv_root=vpv_root,
    )

    dev = torch.device(device)
    results: List[GrainSplitFrame] = []
    for t, ((fy, fuv), fm) in enumerate(zip(frames_yu, frame_metas)):
        film_y_t = fy.detach().to(device=dev, dtype=torch.float32).clone()
        film_uv_t = fuv.detach().to(device=dev, dtype=torch.float32).clone()
        clean_y_t = torch.from_numpy(out_planes[t, 0].copy()).to(device=dev, dtype=torch.float32)
        grain_y_t = torch.from_numpy(out_planes[t, 1].copy()).to(device=dev, dtype=torch.float32)
        results.append(
            _make_grain_split_frame(
                frame_idx=t,
                film_y=film_y_t,
                film_uv=film_uv_t,
                clean_y=clean_y_t,
                grain_y=grain_y_t,
                separator_tag="vpv_single_frame_neg_control",
                split_law="kSplitLawSingle",
                separator_commit=commit_sha,
                separator_mode="SingleFrame",
                neighbours_used=0,
                mean_keff=0.0,
                back_frames=0,
                ahead_frames=0,
                law_version=0,
                nonfinite_pixels=int(fm["nonfinite"]),
                fallback_pixels=int(fm["fallback_pixels"]),
                dropped_repeat=bool(int(fm["dropped_repeat"]) != 0),
                psd_white=bool(fm["psd_white"]),
            )
        )
    return results
