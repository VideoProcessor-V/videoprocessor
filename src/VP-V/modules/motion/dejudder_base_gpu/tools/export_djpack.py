# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""export_djpack.py: Read-only Python exporter bridging Step 1 (dj-base) Stations 1..4 to Step 2 GPU.

Emits:
  - <clip>_f<i>_<stage>_<dir>.djpack (128-B header + 48-B directory w/ dep_switch_mask + 64-B aligned tensors)
  - <clip>_p<k>_s<milli>.djpair      (optional opt3_water_alone sidecar)
  - Optional reference outputs (ref_O.f32, ref_C.f32, ref_bg_O.f32, ref_bg_C.f32, ref_meta.json)

Features:
  - Exact 1:1 switch_hash_s1_s4 FNV-1a parity with C++ DjBaseConfig::ComputeSwitchHashS1ToS4.
  - Per-tensor dep_switch_mask enabling incremental re-export (skips recomputing/rewriting unchanged tensors
    when only non-dependent Station 3/4 switches changed).
  - Reserves layer2_reserved[4] = (0, 0, 0, 0) in header for future see_through 2nd motion layer.
  - Strict zero hardcoded private paths: pass --dj-base-dir or env DJ_BASE_DIR.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys
import zlib
from typing import Any, Dict, List, Optional, Tuple
import numpy as np

# Exact binary contract constants matching include/DjPackFormat.h.
DJPACK_MAGIC = b"DJGPU01\x00"
DJPAIR_MAGIC = b"DJPAR01\x00"
DJPACK_VERSION = 1
DJPAIR_VERSION = 1
DJPACK_ALIGN = 64

# Precision-whitelisted DXGI_FORMAT values matching DjPackFormat.h.
DXGI_R32G32B32A32_FLOAT = 2
DXGI_R16G16B16A16_UNORM = 11
DXGI_R16G16B16A16_SNORM = 13
DXGI_R32G32_FLOAT = 16
DXGI_R16G16_UNORM = 35
DXGI_R16G16_SNORM = 37
DXGI_R32_FLOAT = 41
DXGI_R32_UINT = 42
DXGI_R16_UNORM = 56
DXGI_R8_UINT = 62

# DjPackHeader::flags bits.
FLAG_MIRRORED = 1 << 0
FLAG_HAS_FIX_BG = 1 << 1
FLAG_HAS_OPT4 = 1 << 2
FLAG_HAS_WATER = 1 << 3
FLAG_HAS_REPAIRED = 1 << 4
FLAG_HAS_HOOK_UNSURE = 1 << 5
FLAG_LOW_OTHER_MOTION = 1 << 6

# DjPackHeader::flags_ext bits.
FLAG_EXT_WATER_HOLD_FILM = 1 << 0
FLAG_EXT_HAS_REPAIRED_A = 1 << 1
FLAG_EXT_HAS_REPAIRED_B = 1 << 2
FLAG_EXT_HAS_REP_UN_MARK = 1 << 3

# DjSwitchDepMask bits matching DjPackFormat.h.
DEP_TIME_TOLERANCE_MS = 1 << 0
DEP_MOTION_SOURCE = 1 << 1
DEP_OPT4_UNSURE_NO_VOTE = 1 << 2
DEP_OPT4_SCALE = 1 << 3
DEP_OPT4_HOLD = 1 << 4
DEP_OPT6B_PIECE_CHECKS = 1 << 5
DEP_OPT6F_FOLD_RULE = 1 << 6
DEP_OPT6N_BORROW = 1 << 7
DEP_OPT3_WATER_ALONE = 1 << 8
DEP_OPT3_SCALE = 1 << 9
DEP_OPT3_HOLD = 1 << 10
DEP_THING_OUTLIER_RULE = 1 << 11
DEP_BG_NO_VOTE_IN_THING = 1 << 12
DEP_THING_STIFF_REFEREE = 1 << 13
DEP_FUTURE_ROUNDS = 1 << 14
DEP_FUTURE_FRONT_FIXED = 1 << 15
DEP_FUTURE_SEE_THROUGH = 1 << 16
DEP_OPT6B_SCALE = 1 << 17
DEP_OPT6F_SCALE = 1 << 18
DEP_OPT6N_THR = 1 << 19
DEP_BEND_SMOOTH = 1 << 20
DEP_BEND_SMOOTH_SCALE = 1 << 21

DEP_S2_ALL = DEP_MOTION_SOURCE | DEP_OPT4_UNSURE_NO_VOTE | DEP_OPT4_SCALE | DEP_OPT4_HOLD
DEP_S3_CUT = (
    DEP_OPT6B_PIECE_CHECKS | DEP_OPT6B_SCALE | DEP_OPT6F_FOLD_RULE | DEP_OPT6F_SCALE
    | DEP_OPT6N_BORROW | DEP_OPT6N_THR | DEP_FUTURE_ROUNDS | DEP_FUTURE_FRONT_FIXED | DEP_FUTURE_SEE_THROUGH
)
DEP_S3_WATER = DEP_OPT3_WATER_ALONE | DEP_OPT3_SCALE | DEP_OPT3_HOLD
DEP_S4_ALL = (
    DEP_THING_OUTLIER_RULE | DEP_BG_NO_VOTE_IN_THING | DEP_THING_STIFF_REFEREE
    | DEP_BEND_SMOOTH | DEP_BEND_SMOOTH_SCALE
)

TENSOR_DEP_MASKS: Dict[str, int] = {
    "fg_zone_un": DEP_S2_ALL | DEP_S3_CUT | DEP_S3_WATER,
    "doubt_flags": DEP_S2_ALL | DEP_S3_CUT | DEP_S3_WATER,
    "fg4_pre_pull": DEP_S2_ALL | DEP_S3_CUT,
    "wa_wb": DEP_S2_ALL | DEP_S3_CUT,
    "va_vb": DEP_S2_ALL | DEP_S3_CUT,
    "ma_mb": DEP_S2_ALL | DEP_S3_CUT | DEP_S4_ALL,
    "T_mat": DEP_S2_ALL | DEP_S3_CUT,
    "fix_Y0": DEP_S2_ALL | DEP_S3_CUT,
    "fix_C0": DEP_S2_ALL | DEP_S3_CUT,
    "rep_a_v": DEP_MOTION_SOURCE | DEP_FUTURE_ROUNDS,
    "rep_b_v": DEP_MOTION_SOURCE | DEP_FUTURE_ROUNDS,
    "rep_flags": DEP_MOTION_SOURCE | DEP_FUTURE_ROUNDS,
    "O_F": DEP_S3_WATER,
    "C_F": DEP_S3_WATER,
    "fr_F": DEP_S3_WATER,
    "idx_F": DEP_S3_WATER,
}

SWITCH_NAME_TO_DEP_BIT: Dict[str, int] = {
    "time_tolerance_ms": DEP_TIME_TOLERANCE_MS,
    "motion_source": DEP_MOTION_SOURCE,
    "opt4_unsure_no_vote": DEP_OPT4_UNSURE_NO_VOTE,
    "opt4_scale": DEP_OPT4_SCALE,
    "opt4_hold": DEP_OPT4_HOLD,
    "opt6b_piece_checks": DEP_OPT6B_PIECE_CHECKS,
    "opt6b_scale": DEP_OPT6B_SCALE,
    "opt6f_fold_rule": DEP_OPT6F_FOLD_RULE,
    "opt6f_scale": DEP_OPT6F_SCALE,
    "opt6n_borrow": DEP_OPT6N_BORROW,
    "opt6n_thr": DEP_OPT6N_THR,
    "opt3_water_alone": DEP_OPT3_WATER_ALONE,
    "opt3_scale": DEP_OPT3_SCALE,
    "opt3_hold": DEP_OPT3_HOLD,
    "thing_outlier_rule": DEP_THING_OUTLIER_RULE,
    "bg_no_vote_in_thing": DEP_BG_NO_VOTE_IN_THING,
    "thing_stiff_referee": DEP_THING_STIFF_REFEREE,
    "bend_smooth": DEP_BEND_SMOOTH,
    "bend_smooth_scale": DEP_BEND_SMOOTH_SCALE,
    "rounds": DEP_FUTURE_ROUNDS,
    "front_fixed": DEP_FUTURE_FRONT_FIXED,
    "see_through": DEP_FUTURE_SEE_THROUGH,
}

# Struct formats (little-endian, exact match to #pragma pack(1) in DjPackFormat.h).
# Header (128 B): 8s I i i 3I 6I f f 4i Q 4I I I 3I I
DJPACK_HDR_FMT = "<8sIiiIIIIIIIIIffiiiiQIIIIIIIIII"
# Verify 128 bytes cleanly at import time:
assert struct.calcsize(DJPACK_HDR_FMT) == 128, f"Header size {struct.calcsize(DJPACK_HDR_FMT)} != 128"

# Directory entry (48 B): 16s I I I I Q Q
DIR_ENT_FMT = "<16sIIIIQQ"
assert struct.calcsize(DIR_ENT_FMT) == 48, f"Dir entry size {struct.calcsize(DIR_ENT_FMT)} != 48"

# Pair sidecar header (64 B): 8s I i i I 4I Q I I I I
DJPAIR_HDR_FMT = "<8sIiiIIIIIQIIII"
assert struct.calcsize(DJPAIR_HDR_FMT) == 64, f"Pair header size {struct.calcsize(DJPAIR_HDR_FMT)} != 64"

FNV1A_OFFSET_64 = 14695981039346656037
FNV1A_PRIME_64 = 1099511628211


def _fmt_f4(val: float) -> str:
    s = f"{float(val):.4f}"
    return "0.0000" if s == "-0.0000" else s


def canonical_switch_json_s1_s4(switches: Dict[str, Any]) -> str:
    """Exact byte-for-byte parity with C++ DjBaseConfig::CanonicalSwitchJsonS1ToS4."""
    fields: Dict[str, str] = {
        "bend_smooth": "true" if bool(switches.get("bend_smooth", False)) else "false",
        "bend_smooth_scale": _fmt_f4(float(switches.get("bend_smooth_scale", 1.0))),
        "bg_no_vote_in_thing": "true" if bool(switches.get("bg_no_vote_in_thing", True)) else "false",
        "motion_source": json.dumps(str(switches.get("motion_source", "raw"))),
        "opt3_hold": "true" if bool(switches.get("opt3_hold", False)) else "false",
        "opt3_scale": _fmt_f4(float(switches.get("opt3_scale", 1.0))),
        "opt3_water_alone": "true" if bool(switches.get("opt3_water_alone", False)) else "false",
        "opt4_hold": "true" if bool(switches.get("opt4_hold", False)) else "false",
        "opt4_scale": _fmt_f4(float(switches.get("opt4_scale", 1.0))),
        "opt4_unsure_no_vote": "true" if bool(switches.get("opt4_unsure_no_vote", False)) else "false",
        "opt6b_piece_checks": "true" if bool(switches.get("opt6b_piece_checks", False)) else "false",
        "opt6b_scale": _fmt_f4(float(switches.get("opt6b_scale", 1.0))),
        "opt6f_fold_rule": "true" if bool(switches.get("opt6f_fold_rule", False)) else "false",
        "opt6f_scale": _fmt_f4(float(switches.get("opt6f_scale", 1.0))),
        "opt6n_borrow": "true" if bool(switches.get("opt6n_borrow", False)) else "false",
        "opt6n_thr": _fmt_f4(float(switches.get("opt6n_thr", 0.5))),
        "thing_outlier_rule": "true" if bool(switches.get("thing_outlier_rule", True)) else "false",
        "thing_stiff_referee": "true" if bool(switches.get("thing_stiff_referee", True)) else "false",
        "time_tolerance_ms": _fmt_f4(float(switches.get("time_tolerance_ms", 4.0))),
    }
    for future_key in ("rounds", "front_fixed", "see_through"):
        val = switches.get(future_key)
        if val is not None and str(val).strip():
            fields[future_key] = json.dumps(str(val).strip().lower())

    parts = [f"{json.dumps(k)}:{fields[k]}" for k in sorted(fields)]
    return "{" + ",".join(parts) + "}"


def compute_switch_hash_s1_s4(switches: Dict[str, Any]) -> int:
    text = canonical_switch_json_s1_s4(switches).encode("ascii")
    h = FNV1A_OFFSET_64
    for b in text:
        h ^= b
        h = (h * FNV1A_PRIME_64) & 0xFFFFFFFFFFFFFFFF
    return h


def compute_changed_switch_mask(prev_switches: Optional[Dict[str, Any]], cur_switches: Dict[str, Any]) -> int:
    """Bitmask of Station 1..4 switches that differ from previous export (all bits if no previous)."""
    if prev_switches is None:
        return 0xFFFFFFFFFFFFFFFF
    mask = 0
    for name, bit in SWITCH_NAME_TO_DEP_BIT.items():
        if prev_switches.get(name) != cur_switches.get(name):
            mask |= bit
    return mask


def _align_up(n: int, align: int = DJPACK_ALIGN) -> int:
    return (n + align - 1) // align * align


def _read_existing_djpack_tensors(path: str) -> Tuple[Optional[bytes], Dict[str, Tuple[int, int, int, int, int, bytes]]]:
    """Read existing tensor payloads keyed by name for incremental re-export."""
    if not os.path.isfile(path):
        return None, {}
    with open(path, "rb") as fh:
        raw = fh.read()
    if len(raw) < 128 or raw[:8] != DJPACK_MAGIC:
        return None, {}
    hdr = struct.unpack(DJPACK_HDR_FMT, raw[:128])
    crc_calc = zlib.crc32(raw[:124]) & 0xFFFFFFFF
    if crc_calc != hdr[-1]:
        return None, {}
    tensor_count = hdr[24]
    out: Dict[str, Tuple[int, int, int, int, int, bytes]] = {}
    off = 128
    for _ in range(tensor_count):
        if off + 48 > len(raw):
            return None, {}
        name_b, fmt, w, h, pitch, dep_mask, byte_off = struct.unpack(DIR_ENT_FMT, raw[off : off + 48])
        off += 48
        tname = name_b.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        nbytes = pitch * h
        out[tname] = (fmt, w, h, pitch, dep_mask, raw[byte_off : byte_off + nbytes])
    return raw[:128], out


def write_djpack_file(
    out_path: str,
    *,
    frame_idx: int,
    pair_k: int,
    stage: int,
    direction: int,
    flags: int,
    flags_ext: int,
    W4: int,
    H4: int,
    sc: float,
    barp: float,
    bar_box4: Tuple[int, int, int, int],
    switch_hash: int,
    tensors: List[Tuple[str, int, int, int, int, bytes]],
    changed_mask: int = 0xFFFFFFFFFFFFFFFF,
) -> Dict[str, int]:
    """Write 64-B aligned .djpack file, reusing unchanged tensors when changed_mask omits their deps."""
    _, existing = _read_existing_djpack_tensors(out_path)
    final_tensors: List[Tuple[str, int, int, int, int, int, bytes]] = []
    reused = 0
    written = 0

    for name, fmt, w, h, pitch, payload in tensors:
        dep_mask = TENSOR_DEP_MASKS.get(name, 0xFFFFFFFFFFFFFFFF)
        if name in existing and (changed_mask & dep_mask) == 0:
            e_fmt, e_w, e_h, e_pitch, _e_dep, e_bytes = existing[name]
            if (e_fmt, e_w, e_h, e_pitch) == (fmt, w, h, pitch) and len(e_bytes) == len(payload):
                payload = e_bytes
                reused += 1
            else:
                written += 1
        else:
            written += 1
        final_tensors.append((name, fmt, w, h, pitch, dep_mask, payload))

    W, H = W4 // 2, H4 // 2
    WC, HC = W // 4, H // 4
    dir_end = 128 + len(final_tensors) * 48
    cur_off = _align_up(dir_end, DJPACK_ALIGN)

    dir_bytes = bytearray()
    body_chunks: List[Tuple[int, bytes]] = []
    for name, fmt, w, h, pitch, dep_mask, payload in final_tensors:
        name_fixed = name.encode("ascii")[:15].ljust(16, b"\x00")
        dir_bytes.extend(struct.pack(DIR_ENT_FMT, name_fixed, fmt, w, h, pitch, dep_mask, cur_off))
        body_chunks.append((cur_off, payload))
        cur_off = _align_up(cur_off + len(payload), DJPACK_ALIGN)

    # Header with layer2_reserved[4] = (0, 0, 0, 0) and reserved_pad[3] = (0, 0, 0).
    hdr_no_crc = struct.pack(
        DJPACK_HDR_FMT[:-1],
        DJPACK_MAGIC,
        DJPACK_VERSION,
        int(frame_idx),
        int(pair_k),
        int(stage),
        int(direction),
        int(flags),
        int(W4),
        int(H4),
        int(W),
        int(H),
        int(WC),
        int(HC),
        float(sc),
        float(barp),
        int(bar_box4[0]),
        int(bar_box4[1]),
        int(bar_box4[2]),
        int(bar_box4[3]),
        int(switch_hash),
        0, 0, 0, 0,  # layer2_reserved[4] = 0 (reserved for future see_through 2nd layer)
        len(final_tensors),
        int(flags_ext),
        0, 0, 0,     # reserved_pad[3] = 0
    )
    crc = zlib.crc32(hdr_no_crc) & 0xFFFFFFFF
    hdr_full = hdr_no_crc + struct.pack("<I", crc)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as fh:
        fh.write(hdr_full)
        fh.write(dir_bytes)
        pos = len(hdr_full) + len(dir_bytes)
        for offset, payload in body_chunks:
            if offset > pos:
                fh.write(b"\x00" * (offset - pos))
            fh.write(payload)
            pos = offset + len(payload)
    return {"reused": reused, "written": written}


def write_djpair_file(
    out_path: str,
    *,
    pair_k: int,
    s_milli: int,
    water_mode: int,
    W4: int,
    H4: int,
    switch_hash: int,
    flags: int,
    tensors: List[Tuple[str, int, int, int, int, bytes]],
) -> None:
    W, H = W4 // 2, H4 // 2
    dir_end = 64 + len(tensors) * 48
    cur_off = _align_up(dir_end, DJPACK_ALIGN)

    dir_bytes = bytearray()
    body_chunks: List[Tuple[int, bytes]] = []
    for name, fmt, w, h, pitch, payload in tensors:
        dep_mask = TENSOR_DEP_MASKS.get(name, DEP_S3_WATER)
        name_fixed = name.encode("ascii")[:15].ljust(16, b"\x00")
        dir_bytes.extend(struct.pack(DIR_ENT_FMT, name_fixed, fmt, w, h, pitch, dep_mask, cur_off))
        body_chunks.append((cur_off, payload))
        cur_off = _align_up(cur_off + len(payload), DJPACK_ALIGN)

    hdr_no_crc = struct.pack(
        DJPAIR_HDR_FMT[:-1],
        DJPAIR_MAGIC,
        DJPAIR_VERSION,
        int(pair_k),
        int(s_milli),
        int(water_mode),
        int(W4),
        int(H4),
        int(W),
        int(H),
        int(switch_hash),
        len(tensors),
        int(flags),
        0,
    )
    crc = zlib.crc32(hdr_no_crc) & 0xFFFFFFFF
    hdr_full = hdr_no_crc + struct.pack("<I", crc)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as fh:
        fh.write(hdr_full)
        fh.write(dir_bytes)
        pos = len(hdr_full) + len(dir_bytes)
        for offset, payload in body_chunks:
            if offset > pos:
                fh.write(b"\x00" * (offset - pos))
            fh.write(payload)
            pos = offset + len(payload)


def _to_msb16_from_f32_10bit(arr_f32: np.ndarray) -> np.ndarray:
    """Convert float 10-bit code [0..1023] to MSB-aligned uint16 (round(val * 64)) for R16_UNORM."""
    return np.clip(np.rint(arr_f32.astype(np.float64) * 64.0), 0.0, 65535.0).astype(np.uint16)


def _pack_rgba32f(a_2hw: np.ndarray, b_2hw: np.ndarray) -> np.ndarray:
    """Pack two (2, H, W) FP32 motion fields into contiguous (H, W, 4) FP32."""
    h, w = a_2hw.shape[1], a_2hw.shape[2]
    out = np.empty((h, w, 4), dtype=np.float32)
    out[:, :, 0] = a_2hw[0]
    out[:, :, 1] = a_2hw[1]
    out[:, :, 2] = b_2hw[0]
    out[:, :, 3] = b_2hw[1]
    return out


def export_pair_from_dj_base(
    dj_base_dir: str,
    case_group: str,
    case_id: str,
    pair_k: int,
    s_req: float,
    preset: str,
    overrides: Dict[str, Any],
    out_dir: str,
    clip_tag: str,
    device_str: str = "cpu",
    export_refs: bool = False,
    source_override: Optional[Any] = None,
) -> Dict[str, Any]:
    """Run Step 1 Python Stations 1..4 (and optional 5..7 refs) read-only and emit .djpack/.djpair."""
    owned_src: List[Any] = []
    try:
        return _export_pair_from_dj_base_impl(
            dj_base_dir, case_group, case_id, pair_k, s_req, preset,
            overrides, out_dir, clip_tag, device_str, export_refs,
            source_override, owned_src,
        )
    finally:
        for s in owned_src:
            if hasattr(s, "clear_buffers"):
                s.clear_buffers()


def _export_pair_from_dj_base_impl(
    dj_base_dir: str,
    case_group: str,
    case_id: str,
    pair_k: int,
    s_req: float,
    preset: str,
    overrides: Dict[str, Any],
    out_dir: str,
    clip_tag: str,
    device_str: str,
    export_refs: bool,
    source_override: Optional[Any],
    owned_src: List[Any],
) -> Dict[str, Any]:
    import torch

    if dj_base_dir not in sys.path:
        sys.path.insert(0, dj_base_dir)

    import ops
    from datasets import FilmPlaceSource, MadeFigureSource, RaceCutoutSource, load_manifest
    from settings import load_registry
    from stations.station1_time import build_effective_source, run_station1_time
    from stations.station2_motion_in import run_station2_motion_in
    from stations.station3_things_order import run_station3_things_order
    from stations.station4_thing_motion import run_station4_thing_motion
    from stations.station7_limits_checks import (
        MATCHER_TRUST_MID,
        _collect_hook_masks4,
        compute_owner_undecided_order_half,
    )

    device = torch.device(device_str)
    torch.set_grad_enabled(False)
    manifest = load_manifest()
    registry = load_registry()
    _, sw = registry.resolve_preset(preset, overrides=overrides, rule_comparison=False)
    sw_hash = compute_switch_hash_s1_s4(sw)

    # Incremental re-export manifest tracking previous S1..S4 switches in out_dir.
    state_path = os.path.join(out_dir, f"{clip_tag}_export_state.json")
    prev_sw = None
    if os.path.isfile(state_path):
        try:
            with open(state_path, "r", encoding="utf-8") as fh:
                prev_sw = json.load(fh).get("switches_s1_s4")
        except Exception:
            prev_sw = None
    changed_mask = compute_changed_switch_mask(prev_sw, sw)

    # Resolve source from dj-base manifest (read-only).
    owns_src = source_override is None
    if case_group == "races":
        spec = next(r for r in manifest["full"]["races"] if r["id"] == case_id)
        src = source_override if not owns_src else RaceCutoutSource(spec, manifest, device)
        film_hz = float(spec["film_hz"])
    elif case_group == "film_places":
        spec = next(p for p in manifest["full"]["film_places"] if p["id"] == case_id)
        src = source_override if not owns_src else FilmPlaceSource(spec, manifest, device)
        film_hz = 24000.0 / 1001.0
    elif case_group == "made_figures":
        spec = next(f for f in manifest["full"]["made_figures"] if f["id"] == case_id)
        src = source_override if not owns_src else MadeFigureSource(spec["kind"], manifest, device)
        film_hz = 24000.0 / 1001.0
    else:
        raise ValueError(f"Unsupported group {case_group!r}")
    if owns_src:
        owned_src.append(src)

    time_out, eff_src = run_station1_time(src, pair_k, s_req, sw, film_hz=film_hz)
    motion_in = run_station2_motion_in(eff_src, time_out, sw, device)
    things_out = run_station3_things_order(eff_src, time_out, motion_in, sw, device)
    thing_motion = run_station4_thing_motion(eff_src, time_out, motion_in, things_out, sw, device)

    dir_tag = "mir" if time_out.mirrored else "fwd"
    dir_int = 1 if time_out.mirrored else 0
    stats_all: Dict[str, Any] = {"switch_hash_s1_s4": f"0x{sw_hash:016x}", "files": []}

    # Collect optional hook unsure + undecided-order 4K masks matching station7_limits_checks.py:370-384.
    H_pair, W_pair = things_out.cuts_final[pair_k].fg.shape[-2:]
    H4_pair, W4_pair = 2 * H_pair, 2 * W_pair
    grid = ops.get_grid(H_pair, W_pair, device)

    h3_uns, h3_ord = _collect_hook_masks4(things_out.hook_diagnostics, H4_pair, W4_pair, device)
    h4_uns, h4_ord = _collect_hook_masks4(getattr(thing_motion, "hook_diagnostics", {}), H4_pair, W4_pair, device)
    hook_unsure4_t = h3_uns | h4_uns
    hook_undecided_order4_t = h3_ord | h4_ord
    for cut_pq in (things_out.cuts_final[pair_k], things_out.cuts_final[pair_k + 1]):
        hu_pq = getattr(cut_pq, "hook_unsure", None)
        if torch.is_tensor(hu_pq) and tuple(hu_pq.shape) == (H4_pair, W4_pair):
            hook_unsure4_t |= hu_pq.to(device).bool()
    hook_unsure4_np = hook_unsure4_t.detach().cpu().numpy().astype(bool)
    hook_undecided_order4_np = hook_undecided_order4_t.detach().cpu().numpy().astype(bool)

    trust_pairs_map = motion_in.trust_pairs if motion_in is not None else {}
    pair_trust_cache: Dict[int, Optional[Tuple[torch.Tensor, torch.Tensor]]] = {}

    def _get_pair_trust(p_idx: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if p_idx not in pair_trust_cache:
            if p_idx in trust_pairs_map:
                pair_trust_cache[p_idx] = trust_pairs_map[p_idx]
            elif eff_src is not None and hasattr(eff_src, "matcher_trust"):
                pair_trust_cache[p_idx] = eff_src.matcher_trust(p_idx)
            else:
                pair_trust_cache[p_idx] = None
        return pair_trust_cache[p_idx]

    water_half_np = (
        things_out.water_mask_half.detach().cpu().numpy().astype(bool)
        if things_out.water_mask_half is not None
        else None
    )

    # Honest scene-wide active box + canonical bar strips for opt2_black_bar (station7_limits_checks.py:168).
    opt2_bar_box4: Optional[Tuple[int, int, int, int]] = None
    opt2_bar_pct: Optional[float] = None
    opt2_bar_ref_path: Optional[str] = None
    if bool(sw.get("opt2_black_bar", False)):
        import ext_modules

        opt2_mod = ext_modules.load_opt2()
        A_fr = tuple(t.to(device) for t in eff_src.frame(pair_k))
        _bar_h, bar4_opt2, opt2_bar_box4 = opt2_mod.detect_scene_bar(
            eff_src, (A_fr[0], A_fr[1]), {"opt2": 1, "opt2_scale": float(sw.get("opt2_scale", 1.0))}
        )
        opt2_bar_pct = 100.0 * float(bar4_opt2.float().mean())
        x0_b, y0_b, x1_b, y1_b = (int(v) for v in opt2_bar_box4)
        H4_b, W4_b = A_fr[0].shape[-2:]
        if x0_b > 0 or y0_b > 0 or x1_b < W4_b or y1_b < H4_b:
            ref_Y_b, ref_U_b = opt2_mod.get_bar_ref(bar4_opt2)
            if ref_Y_b is None or ref_U_b is None:
                raise RuntimeError("opt2_black_bar detected a bar box but opt2.get_bar_ref() returned None")
            ref_y16 = _to_msb16_from_f32_10bit(ref_Y_b.detach().cpu().float().numpy()).astype("<u2")
            ref_u_raw = ref_U_b.detach().cpu().float().numpy()
            ref_u16 = _to_msb16_from_f32_10bit(ref_u_raw[0]).astype("<u2")
            ref_v16 = _to_msb16_from_f32_10bit(ref_u_raw[1]).astype("<u2")
            opt2_bar_ref_path = os.path.join(out_dir, f"{clip_tag}_bar_ref.yuv")
            with open(opt2_bar_ref_path, "wb") as bf:
                bf.write(ref_y16.tobytes())
                bf.write(ref_u16.tobytes())
                bf.write(ref_v16.tobytes())
            stats_all["bar_ref_yuv"] = opt2_bar_ref_path

    def _export_cut(cut_obj: Any, stage_int: int, stage_tag: str, tm_obj: Optional[Any]) -> None:
        H, W = cut_obj.fg.shape[-2:]
        H4, W4 = 2 * H, 2 * W
        fi = int(cut_obj.frame_idx)

        fg_np = cut_obj.fg.detach().cpu().numpy().astype(bool)
        zone_np = cut_obj.zone.detach().cpu().numpy().astype(bool)
        un_np = cut_obj.un.detach().cpu().numpy().astype(bool)
        bar_np = cut_obj.bar.detach().cpu().numpy().astype(bool)
        unk_np = cut_obj.unk.detach().cpu().numpy().astype(bool)

        unconf_h = np.zeros((H, W), dtype=bool)
        if tm_obj is not None and tm_obj.unconfirmed_mask is not None:
            unconf_h = tm_obj.unconfirmed_mask.detach().cpu().numpy().astype(bool)
        elif cut_obj.unconfirmed_fg is not None:
            unconf_h = cut_obj.unconfirmed_fg.detach().cpu().numpy().astype(bool)

        rep = motion_in.repaired.get(fi) if motion_in.repaired is not None else None
        rep_bg_on = np.zeros((H, W), dtype=bool)
        if rep is not None and rep.a is not None:
            rep_bg_on = rep.a[1].detach().cpu().numpy().astype(bool)
        rep_un_h = np.zeros((H, W), dtype=bool)
        if rep is not None:
            un_mk_t = rep.un_mark if rep.un_mark is not None else rep.un_scene
            if un_mk_t is not None:
                rep_un_h = un_mk_t.detach().cpu().numpy().astype(bool)

        # Exact matcher_trust_low half-res mask matching station7_limits_checks.py:59-116:
        # slot 0 (k, tf), slot 1 (k, tg), slot 2 (k-1, tf), slot 3 (k+1, tg).
        trust_low_h = np.zeros((H, W), dtype=bool)
        slot_trust_spec: Optional[Tuple[int, int]] = None
        if fi == pair_k:
            slot_trust_spec = (pair_k, 0)
        elif fi == pair_k + 1:
            slot_trust_spec = (pair_k, 1)
        elif fi == pair_k - 1:
            slot_trust_spec = (pair_k - 1, 0)
        elif fi == pair_k + 2:
            slot_trust_spec = (pair_k + 1, 1)
        if slot_trust_spec is not None:
            tr_pair = _get_pair_trust(slot_trust_spec[0])
            if tr_pair is not None and tr_pair[slot_trust_spec[1]] is not None:
                tr_cell = tr_pair[slot_trust_spec[1]].to(device).float()
                low_cell = tr_cell < MATCHER_TRUST_MID
                if bool(low_cell.any()):
                    low_h = ops.u4(low_cell)[:H, :W]
                    if low_h.shape != (H, W):
                        low_h = (
                            torch.nn.functional.interpolate(
                                low_cell[None, None].float(), size=(H, W), mode="nearest"
                            )[0, 0]
                            > 0.5
                        )
                    trust_low_h = low_h.detach().cpu().numpy().astype(bool)

        undec_ord_h = np.zeros((H, W), dtype=bool)
        cut_hook_unsure_h = np.zeros((H, W), dtype=bool)
        if stage_int == 1:
            undec_ord_h = compute_owner_undecided_order_half(cut_obj, grid, device).detach().cpu().numpy().astype(bool)
            hu_cut = getattr(cut_obj, "hook_unsure", None)
            if torch.is_tensor(hu_cut) and tuple(hu_cut.shape) == (H, W):
                cut_hook_unsure_h = hu_cut.detach().cpu().numpy().astype(bool)

        doubt_flags = (
            (trust_low_h.astype(np.uint8) << 0)
            | (undec_ord_h.astype(np.uint8) << 1)
            | (rep_un_h.astype(np.uint8) << 2)
            | (cut_hook_unsure_h.astype(np.uint8) << 3)
        )

        water_h = water_half_np if (water_half_np is not None and stage_int == 1 and fi == pair_k) else np.zeros((H, W), dtype=bool)

        fg_zone_un = (
            (fg_np.astype(np.uint8) << 0)
            | (zone_np.astype(np.uint8) << 1)
            | (un_np.astype(np.uint8) << 2)
            | (bar_np.astype(np.uint8) << 3)
            | (unk_np.astype(np.uint8) << 4)
            | (unconf_h.astype(np.uint8) << 5)
            | (rep_bg_on.astype(np.uint8) << 6)
            | (water_h.astype(np.uint8) << 7)
        )

        wa_np = cut_obj.wa.detach().cpu().float().numpy()
        wb_np = cut_obj.wb.detach().cpu().float().numpy()
        va_np = cut_obj.owner_map.va.detach().cpu().float().numpy()
        vb_np = cut_obj.owner_map.vb.detach().cpu().float().numpy()
        T_np = cut_obj.mats[1].detach().cpu().float().numpy()

        wa_wb_rgba = _pack_rgba32f(wa_np, wb_np)
        va_vb_rgba = _pack_rgba32f(va_np, vb_np)

        flags = (FLAG_MIRRORED if time_out.mirrored else 0)
        if "other motion" in str(cut_obj.low):
            flags |= FLAG_LOW_OTHER_MOTION
        if motion_in.opt4_active:
            flags |= FLAG_HAS_OPT4
        if water_half_np is not None and bool(water_half_np.any()):
            flags |= FLAG_HAS_WATER
        if bool(hook_unsure4_np.any()) or bool(cut_hook_unsure_h.any()):
            flags |= FLAG_HAS_HOOK_UNSURE

        flags_ext = FLAG_EXT_WATER_HOLD_FILM if things_out.water_mode == "hold_film" else 0

        tensors: List[Tuple[str, int, int, int, int, bytes]] = [
            ("fg_zone_un", DXGI_R8_UINT, W, H, W, fg_zone_un.tobytes()),
            ("doubt_flags", DXGI_R8_UINT, W, H, W, doubt_flags.tobytes()),
            ("wa_wb", DXGI_R32G32B32A32_FLOAT, W, H, W * 16, wa_wb_rgba.tobytes()),
            ("va_vb", DXGI_R32G32B32A32_FLOAT, W, H, W * 16, va_vb_rgba.tobytes()),
            ("T_mat", DXGI_R32_FLOAT, W, H, W * 4, np.ascontiguousarray(T_np, dtype=np.float32).tobytes()),
        ]

        if stage_int == 1:
            fg4_pre_np = cut_obj.fg4_pre_pull.detach().cpu().numpy().astype(bool)
            fix_kn_np = (
                cut_obj.fix_known.detach().cpu().numpy().astype(bool)
                if cut_obj.fix_known is not None
                else np.zeros((H4, W4), dtype=bool)
            )
            hk_np = hook_unsure4_np if (fi == pair_k) else np.zeros((H4, W4), dtype=bool)
            hk_ord_np = hook_undecided_order4_np if (fi == pair_k) else np.zeros((H4, W4), dtype=bool)

            # Pre-project opt4 unconfirmed_fg via S4 so GPU never uploads 32 MiB S4!
            unconf4_np = np.repeat(np.repeat(unconf_h, 2, axis=0), 2, axis=1)
            if motion_in.opt4_active and bool(unconf_h.any()) and getattr(cut_obj.owner_map, "S4", None) is not None:
                s4_idx = cut_obj.owner_map.S4.detach().cpu().long().numpy().reshape(-1)
                fine_u = unconf_h.reshape(-1)[s4_idx].reshape(H4, W4) & fg4_pre_np
                unconf4_np = unconf4_np | fine_u

            fg4_packed = (
                (fg4_pre_np.astype(np.uint8) << 0)
                | (fix_kn_np.astype(np.uint8) << 1)
                | (hk_np.astype(np.uint8) << 2)
                | (unconf4_np.astype(np.uint8) << 3)
                | (hk_ord_np.astype(np.uint8) << 4)
            )
            tensors.append(("fg4_pre_pull", DXGI_R8_UINT, W4, H4, W4, fg4_packed.tobytes()))

            assert tm_obj is not None
            ma_mb_rgba = _pack_rgba32f(
                tm_obj.ma.detach().cpu().float().numpy(),
                tm_obj.mb.detach().cpu().float().numpy(),
            )
            tensors.append(("ma_mb", DXGI_R32G32B32A32_FLOAT, W, H, W * 16, ma_mb_rgba.tobytes()))

            if cut_obj.fix_Y0 is not None and cut_obj.fix_C0 is not None and cut_obj.fix_known is not None:
                flags |= FLAG_HAS_FIX_BG
                fy16 = _to_msb16_from_f32_10bit(cut_obj.fix_Y0.detach().cpu().float().numpy())
                fc_raw = cut_obj.fix_C0.detach().cpu().float().numpy()  # (2, H, W)
                fc16 = np.empty((H, W, 2), dtype=np.uint16)
                fc16[:, :, 0] = _to_msb16_from_f32_10bit(fc_raw[0])
                fc16[:, :, 1] = _to_msb16_from_f32_10bit(fc_raw[1])
                tensors.append(("fix_Y0", DXGI_R16_UNORM, W4, H4, W4 * 2, fy16.tobytes()))
                tensors.append(("fix_C0", DXGI_R16G16_UNORM, W, H, W * 4, fc16.tobytes()))

        if rep is not None:
            flags |= FLAG_HAS_REPAIRED
            if rep.a is not None:
                flags_ext |= FLAG_EXT_HAS_REPAIRED_A
            if rep.b is not None:
                flags_ext |= FLAG_EXT_HAS_REPAIRED_B
            if rep.un_mark is not None:
                flags_ext |= FLAG_EXT_HAS_REP_UN_MARK
            on_a = rep.a[1].detach().cpu().numpy().astype(bool) if rep.a is not None else np.zeros((H, W), dtype=bool)
            on_b = rep.b[1].detach().cpu().numpy().astype(bool) if rep.b is not None else np.zeros((H, W), dtype=bool)
            va_r = rep.a[0].detach().cpu().float().numpy() if rep.a is not None else np.zeros((2, H, W), dtype=np.float32)
            vb_r = rep.b[0].detach().cpu().float().numpy() if rep.b is not None else np.zeros((2, H, W), dtype=np.float32)
            un_sc = rep.un_scene.detach().cpu().numpy().astype(bool)
            th0 = (rep.thing_map.detach().cpu().numpy() == 0)
            rep_f = (
                (on_a.astype(np.uint8) << 0)
                | (on_b.astype(np.uint8) << 1)
                | (un_sc.astype(np.uint8) << 2)
                | (th0.astype(np.uint8) << 3)
                | (rep_un_h.astype(np.uint8) << 4)
            )
            va_hw2 = np.ascontiguousarray(np.transpose(va_r, (1, 2, 0)), dtype=np.float32)
            vb_hw2 = np.ascontiguousarray(np.transpose(vb_r, (1, 2, 0)), dtype=np.float32)
            tensors.append(("rep_a_v", DXGI_R32G32_FLOAT, W, H, W * 8, va_hw2.tobytes()))
            tensors.append(("rep_b_v", DXGI_R32G32_FLOAT, W, H, W * 8, vb_hw2.tobytes()))
            tensors.append(("rep_flags", DXGI_R8_UINT, W, H, W, rep_f.tobytes()))

        # Populate bar_box4 honestly: opt2 detected box when enabled, else L12 active bbox when barred, else full.
        if opt2_bar_box4 is not None:
            bar_box4_out = tuple(int(v) for v in opt2_bar_box4)
            barp_out = float(opt2_bar_pct) if opt2_bar_pct is not None else float(cut_obj.barp)
        elif float(cut_obj.barp) > 0.0 and bool(bar_np.any()):
            active_ys, active_xs = np.where(~bar_np)
            if active_xs.size > 0 and active_ys.size > 0:
                bar_box4_out = (
                    int(active_xs.min()) * 2,
                    int(active_ys.min()) * 2,
                    int(active_xs.max() + 1) * 2,
                    int(active_ys.max() + 1) * 2,
                )
            else:
                bar_box4_out = (0, 0, W4, H4)
            barp_out = float(cut_obj.barp)
        else:
            bar_box4_out = (0, 0, W4, H4)
            barp_out = float(cut_obj.barp)

        out_p = os.path.join(out_dir, f"{clip_tag}_f{fi}_{stage_tag}_{dir_tag}.djpack")
        st = write_djpack_file(
            out_p,
            frame_idx=fi,
            pair_k=pair_k,
            stage=stage_int,
            direction=dir_int,
            flags=flags,
            flags_ext=flags_ext,
            W4=W4,
            H4=H4,
            sc=float(cut_obj.sc),
            barp=barp_out,
            bar_box4=bar_box4_out,
            switch_hash=sw_hash,
            tensors=tensors,
            changed_mask=changed_mask,
        )
        stats_all["files"].append({"path": out_p, **st})

    # Export final cuts for {k, k+1} and round0 cuts for {k-1, k+2}.
    for fi in (pair_k, pair_k + 1):
        _export_cut(things_out.cuts_final[fi], 1, "final", thing_motion.motions[fi])
    for fi in (pair_k - 1, pair_k + 2):
        if fi in things_out.cuts_round0:
            _export_cut(things_out.cuts_round0[fi], 0, "round0", None)

    # Export optional .djpair sidecar when opt3_water_alone is active with F mode.
    if sw.get("opt3_water_alone", False) and things_out.water_mode == "F" and water_half_np is not None and bool(water_half_np.any()):
        import ext_modules

        O_F, C_F, info_F = ext_modules.run_frozen_plain(src, pair_k, s_req, device)
        H4, W4 = O_F.shape[-2:]
        H, W = H4 // 2, W4 // 2
        fr_raw = info_F.get("fr")
        idx_raw = info_F.get("idx")
        fr_invalid4 = np.zeros((H4, W4), dtype=bool)
        if torch.is_tensor(fr_raw):
            fr_np = fr_raw.detach().cpu().long().numpy()
            if fr_np.shape == (H, W):
                fr_np4 = np.repeat(np.repeat(fr_np, 2, axis=0), 2, axis=1)
            elif fr_np.shape == (H4, W4):
                fr_np4 = fr_np
            else:
                raise RuntimeError(f"Unexpected info_F['fr'] shape {fr_np.shape} (expected {(H, W)} or {(H4, W4)})")
            fr_invalid4 = (fr_np4 < 0) | (fr_np4 > 3)
            fr_F4 = np.where(fr_invalid4, 0, fr_np4).astype(np.uint8)
        else:
            src_h = info_F.get("src", torch.zeros((H, W), dtype=torch.bool, device=device)).to(device).bool()
            fr_F4 = ops.u2(src_h.long()).detach().cpu().numpy().astype(np.uint8)

        f_unsure_h = torch.zeros((H, W), dtype=torch.bool, device=device)
        if torch.is_tensor(info_F.get("kind")) and not bool(info_F.get("passthrough", False)):
            u_k = info_F["kind"].to(device) == 2
            if torch.is_tensor(info_F.get("plate")):
                u_k = u_k & (info_F["plate"].to(device) < 0.5)
            f_unsure_h |= u_k
        if torch.is_tensor(info_F.get("beside_unseen")) and not bool(info_F.get("passthrough", False)):
            f_unsure_h |= info_F["beside_unseen"].to(device).bool()
        f_unsure4 = ops.u2(f_unsure_h).detach().cpu().numpy().astype(np.uint8)
        fr_packed = (fr_F4 & 0x3) | ((f_unsure4 > 0).astype(np.uint8) << 7)

        of16 = _to_msb16_from_f32_10bit(O_F.detach().cpu().float().numpy())
        cf_raw = C_F.detach().cpu().float().numpy()
        cf16 = np.empty((H, W, 2), dtype=np.uint16)
        cf16[:, :, 0] = _to_msb16_from_f32_10bit(cf_raw[0])
        cf16[:, :, 1] = _to_msb16_from_f32_10bit(cf_raw[1])

        pair_tensors = [
            ("O_F", DXGI_R16_UNORM, W4, H4, W4 * 2, of16.tobytes()),
            ("C_F", DXGI_R16G16_UNORM, W, H, W * 4, cf16.tobytes()),
            ("fr_F", DXGI_R8_UINT, W4, H4, W4, fr_packed.tobytes()),
        ]
        pair_flags = 1  # has_water_unsure
        if torch.is_tensor(idx_raw):
            idx_np = idx_raw.detach().cpu().long().numpy()
            valid_idx = (idx_np >= 0) & (idx_np < H4 * W4) & (~fr_invalid4)
            idx_u32 = np.where(valid_idx, idx_np, 0xFFFFFFFF).astype(np.uint32)
            pair_tensors.append(("idx_F", DXGI_R32_UINT, W4, H4, W4 * 4, idx_u32.tobytes()))
            pair_flags |= 2
        elif bool(fr_invalid4.any()):
            idx_u32 = np.full((H4, W4), 0xFFFFFFFF, dtype=np.uint32)
            pair_tensors.append(("idx_F", DXGI_R32_UINT, W4, H4, W4 * 4, idx_u32.tobytes()))
            pair_flags |= 2

        s_milli = int(round(s_req * 1000.0))
        pair_path = os.path.join(out_dir, f"{clip_tag}_p{pair_k}_s{s_milli}.djpair")
        write_djpair_file(
            pair_path,
            pair_k=pair_k,
            s_milli=s_milli,
            water_mode=1,
            W4=W4,
            H4=H4,
            switch_hash=sw_hash,
            flags=pair_flags,
            tensors=pair_tensors,
        )
        stats_all["pair_sidecar"] = pair_path

    if export_refs:
        from stations.station5_background import run_station5_background
        from stations.station6_drawing import run_station6_drawing
        from stations.station7_limits_checks import run_station7_limits_checks

        bg_out = run_station5_background(eff_src, time_out, motion_in, things_out, sw, device)
        draw_out = run_station6_drawing(eff_src, time_out, motion_in, things_out, thing_motion, bg_out, sw, device)
        final_out = run_station7_limits_checks(
            eff_src, time_out, things_out, thing_motion, bg_out, draw_out, sw, device, motion_in=motion_in
        )
        ref_dir = os.path.join(out_dir, f"{clip_tag}_p{pair_k}_s{int(round(s_req * 1000))}_ref")
        os.makedirs(ref_dir, exist_ok=True)
        final_out.O.detach().cpu().float().numpy().tofile(os.path.join(ref_dir, "ref_O.f32"))
        final_out.C.detach().cpu().float().numpy().tofile(os.path.join(ref_dir, "ref_C.f32"))
        bg_out.O_bg.detach().cpu().float().numpy().tofile(os.path.join(ref_dir, "ref_bg_O.f32"))
        bg_out.C_bg.detach().cpu().float().numpy().tofile(os.path.join(ref_dir, "ref_bg_C.f32"))
        with open(os.path.join(ref_dir, "ref_meta.json"), "w", encoding="utf-8") as fh:
            json.dump(
                {
                    "switch_hash_s1_s4": f"0x{sw_hash:016x}",
                    "would_need_fallback_pct": final_out.would_need_fallback_pct,
                    "unsure_breakdown": final_out.unsure_breakdown,
                    "bar_pct": final_out.bar_pct,
                    "bar_box4": final_out.bar_box4,
                },
                fh,
                indent=2,
            )
        stats_all["ref_dir"] = ref_dir

    # Persist current S1..S4 switch state for subsequent incremental exports.
    os.makedirs(out_dir, exist_ok=True)
    with open(state_path, "w", encoding="utf-8") as fh:
        json.dump(
            {
                "switch_hash_s1_s4": f"0x{sw_hash:016x}",
                "canonical_json": canonical_switch_json_s1_s4(sw),
                "switches_s1_s4": {k: sw.get(k) for k in SWITCH_NAME_TO_DEP_BIT if k in sw},
            },
            fh,
            indent=2,
        )
    return stats_all


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Export Step 1 (dj-base) Stations 1..4 tensors into .djpack/.djpair")
    ap.add_argument("--dj-base-dir", default=os.environ.get("DJ_BASE_DIR", ""), help="Path to read-only dj-base folder")
    ap.add_argument("--group", choices=("races", "film_places", "made_figures"), default="races")
    ap.add_argument("--case-id", required=True, help="Case id from dj-base manifest")
    ap.add_argument("--pair-k", type=int, required=True, help="Film pair index k")
    ap.add_argument("--s", type=float, required=True, help="Shift s in [0, 1]")
    ap.add_argument("--preset", default="L12", help="Preset name (L12, BEST)")
    ap.add_argument("--set", action="append", default=[], help="Switch override key=value (repeatable)")
    ap.add_argument("--out-dir", required=True, help="Destination directory for .djpack/.djpair files")
    ap.add_argument("--clip-tag", required=True, help="Filename prefix tag")
    ap.add_argument("--device", default="cpu", choices=("cpu", "cuda"), help="Python export device")
    ap.add_argument("--export-refs", action="store_true", help="Also write Step 1 Station 5..7 reference binaries")
    ap.add_argument("--print-hash-only", action="store_true", help="Print canonical JSON & FNV-1a hash and exit")
    args = ap.parse_args(argv)

    overrides: Dict[str, Any] = {}
    for item in args.set:
        for tok in item.split(","):
            tok = tok.strip()
            if not tok:
                continue
            k, v = tok.split("=", 1)
            overrides[k.strip()] = v.strip()

    if args.print_hash_only:
        print(canonical_switch_json_s1_s4(overrides))
        print(f"0x{compute_switch_hash_s1_s4(overrides):016x}")
        return 0

    if not args.dj_base_dir or not os.path.isdir(args.dj_base_dir):
        print("Error: --dj-base-dir (or env DJ_BASE_DIR) must point to an existing dj-base directory", file=sys.stderr)
        return 2

    res = export_pair_from_dj_base(
        dj_base_dir=args.dj_base_dir,
        case_group=args.group,
        case_id=args.case_id,
        pair_k=args.pair_k,
        s_req=args.s,
        preset=args.preset,
        overrides=overrides,
        out_dir=args.out_dir,
        clip_tag=args.clip_tag,
        device_str=args.device,
        export_refs=args.export_refs,
    )
    print(json.dumps(res, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
