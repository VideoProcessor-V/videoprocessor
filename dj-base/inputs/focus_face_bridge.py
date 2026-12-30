"""focus_face_bridge.py: Read-only C++ bridge & binary contract helpers for VP-V kFocusMap + kFaceMask.

Compiles `inputs/cpp/vpv_focus_face_bridge.cpp` directly against UNCHANGED
`C:\\dev\\vp-train2-build\\src\\VP-V` (commit `985feb71c`) + `FaceDetector.cpp` into a temp cache
directory outside the product repo. NEVER edits `C:\\dev\\vp-train2-build`. Pure NumPy/OpenCV
(zero PyTorch, zero CUDA, zero DirectML).
"""
from __future__ import annotations

import hashlib
import json
import math
import os
import re
import struct
import subprocess
import tempfile
from typing import Any, Dict, List, Mapping, Optional, Tuple

import cv2
import numpy as np

# ==============================================================================
# Read-only VP-V Product Paths & Exact Contract Constants (Rule 1: zero invented numbers)
# ==============================================================================
VPV_REPO_ROOT: str = r"C:\dev\vp-train2-build"
VPV_PRODUCT_COMMIT: str = "985feb71c"
VPV_ORT_RUNTIME_DIR: str = r"C:\dev\vp-train2-build\3rdparty\onnxruntime_directml\x64"
VPV_YUNET_MODEL_PATH: str = r"D:\codex\models\yunet\face_detection_yunet_2026may.onnx"

# kFocusMap (Products.h:99, FocusMap.h:37-65)
FOCUS_MAP_PRODUCT_ID: int = 32
FOCUS_MAP_PRODUCT_TOKEN: str = "focus_map"
FOCUS_MAP_UNIT_VERSION: int = 2
FOCUS_MAP_BYTES_PER_BLOCK: int = 8
FOCUS_MAP_MIN_CONFIDENCE: float = 0.3
FOCUS_MAP_MIN_COVERAGE: float = 0.5  # FocusMap.h:61 (Params::minCoverage)
FOCUS_EDGE_LO: float = 0.05  # FocusMap.h:64 (Params::edgeLo)
FOCUS_EDGE_HI: float = 0.6   # FocusMap.h:64 (Params::edgeHi)
FOCUS_ZERO_MOTION_NOTE: str = (
    "Single-frame defocus & confidence are motion-independent; "
    "delta/kChanged/kSharper use zero-motion (kNoMotion set visibly in .bin flags)."
)
FOCUS_FLAG_VALID: int = 1
FOCUS_FLAG_NO_SPLIT: int = 2
FOCUS_FLAG_NO_MOTION: int = 4
FOCUS_FLAG_CAMERA_MOTION: int = 8
FOCUS_FLAG_NO_PREVIOUS: int = 16
FOCUS_FLAG_CHANGED: int = 32
FOCUS_FLAG_SHARPER: int = 64
FOCUS_FLAG_LOW_CONFIDENCE: int = 128
FOCUS_FLAG_NO_PREVIOUS_RETAINED: int = 256
FOCUS_FLAG_KNOWN_MASK: int = 0x01FF

# kFaceMask (Products.h:107, FaceMask.h:32-48, 92)
FACE_MASK_PRODUCT_ID: int = 37
FACE_MASK_PRODUCT_TOKEN: str = "face.mask"
FACE_MASK_MAGIC: int = 0x45434146  # 'FACE'
FACE_MASK_VERSION: int = 1
FACE_MASK_UNIT_VERSION: int = 1
FACE_MASK_CELL_PX: int = 16
FACE_MASK_SOFT_PX: int = 4
FACE_MASK_MAX_FACES: int = 32
FACE_MASK_HEADER_BYTES: int = 16
FACE_MASK_BOX_BYTES: int = 20
FACE_MASK_FIXED_BYTES: int = 656
FACE_MASK_MIN_DIM: int = 32
FACE_MASK_MAX_DIM: int = 16384
FACE_FLAG_DETECTOR_RAN: int = 1
FACE_FLAG_SOFT_MASK: int = 2
FACE_FLAG_TRUNCATED: int = 4
FACE_FLAG_KNOWN_MASK: int = FACE_FLAG_DETECTOR_RAN | FACE_FLAG_SOFT_MASK | FACE_FLAG_TRUNCATED  # 0x07

VCVARS64_CANDIDATES: Tuple[str, ...] = (
    r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
    r"C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
)

_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
_FOCUS_BLOCK_DTYPE = np.dtype([("d", "<u2"), ("dl", "<i2"), ("c", "<u2"), ("f", "<u2")])


class FocusFaceBridgeUnavailableError(RuntimeError):
    """Raised visibly when the read-only VP-V focus/face C++ bridge cannot be located or built."""


def _find_vcvars64() -> Optional[str]:
    for cand in VCVARS64_CANDIDATES:
        if os.path.isfile(cand):
            return cand
    return None


def _bridge_cpp_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "cpp", "vpv_focus_face_bridge.cpp")


def default_places_manifest_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "focus_face_places.json")


def load_places_manifest(path: Optional[str] = None) -> Tuple[Dict[str, Any], Dict[str, Dict[str, Any]]]:
    """Load `focus_face_places.json` and return `(manifest_dict, places_by_id)`."""
    mp = path or default_places_manifest_path()
    with open(mp, "r", encoding="utf-8") as fh:
        manifest = json.load(fh)
    places = manifest.get("places")
    if not isinstance(places, list) or not places:
        raise ValueError(f"Invalid or empty 'places' list in {mp}")
    by_id: Dict[str, Dict[str, Any]] = {}
    for entry in places:
        pid = str(entry["id"])
        if pid in by_id:
            raise ValueError(f"Duplicate place id {pid!r} in {mp}")
        by_id[pid] = entry
    return manifest, by_id


def focus_block_size_for(height: int) -> int:
    """Exact mirror of `RegionEvidence::BlockSizeFor(h)` (RegionEvidence.h:99-106) for geometry validation ONLY."""
    if height <= 0:
        return 16
    e = math.floor(math.log2(float(height) / 1080.0) + 0.5)
    shift = int(e)
    b = (16 << min(shift, 2)) if shift >= 0 else (16 >> min(-shift, 1))
    return max(8, min(64, b))


def collect_transitive_bridge_sources(
    repo_root: str = VPV_REPO_ROOT,
    bridge_cpp: Optional[str] = None,
) -> List[Tuple[str, str]]:
    """Recursively walk all `#include` directives from `vpv_focus_face_bridge.cpp` and `FaceDetector.cpp`
    under `repo_root/src` and `repo_root/3rdparty/onnxruntime_directml/include`.

    Returns deterministically sorted `(norm_rel_key, abs_path)` pairs.
    """
    repo_abs = os.path.abspath(repo_root)
    src_inc = os.path.join(repo_abs, "src")
    ort_inc = os.path.join(repo_abs, "3rdparty", "onnxruntime_directml", "include")
    b_cpp = os.path.abspath(bridge_cpp or _bridge_cpp_path())
    face_det_cpp = os.path.join(
        src_inc, "VP-V", "modules", "input", "source_analysis", "face", "FaceDetector.cpp"
    )

    seeds = [b_cpp, face_det_cpp]
    visited: Dict[str, str] = {}
    queue: List[str] = [os.path.abspath(p) for p in seeds if os.path.isfile(p)]

    def _rel_key(ap: str) -> str:
        ap_norm = os.path.abspath(ap)
        if os.path.normcase(ap_norm) == os.path.normcase(b_cpp):
            return "inputs/cpp/vpv_focus_face_bridge.cpp"
        try:
            rel_src = os.path.relpath(ap_norm, src_inc)
            if not rel_src.startswith(".."):
                return "vp_v/src/" + rel_src.replace("\\", "/")
        except ValueError:
            pass
        try:
            rel_ort = os.path.relpath(ap_norm, ort_inc)
            if not rel_ort.startswith(".."):
                return "vp_v/ort_include/" + rel_ort.replace("\\", "/")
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
        except OSError as exc:
            raise OSError(f"Failed to read bridge source file {cur!r}: {exc}") from exc
        for ln in lines:
            m = _INCLUDE_RE.match(ln)
            if not m:
                continue
            inc = m.group(1)
            for base_d in (cur_dir, src_inc, ort_inc):
                cand = os.path.abspath(os.path.join(base_d, inc))
                if os.path.isfile(cand):
                    if os.path.normcase(cand) not in visited:
                        queue.append(cand)
                    break

    entries = [(_rel_key(ap), ap) for ap in visited.values()]
    entries.sort(key=lambda item: item[0])
    return entries


def bridge_source_signature(
    repo_root: str = VPV_REPO_ROOT,
    bridge_cpp: Optional[str] = None,
) -> str:
    """Compute deterministic SHA-256 signature (16-hex prefix) over the full transitive source closure."""
    h = hashlib.sha256()
    entries = collect_transitive_bridge_sources(repo_root=repo_root, bridge_cpp=bridge_cpp)
    if not entries:
        raise FocusFaceBridgeUnavailableError(
            f"No bridge sources discovered under repo_root={repo_root!r} bridge_cpp={bridge_cpp!r}"
        )
    for rel_key, ap in entries:
        h.update(rel_key.encode("utf-8"))
        h.update(b":")
        with open(ap, "rb") as fh:
            h.update(fh.read())
        h.update(b";")
    return h.hexdigest()[:16]


def ensure_focus_face_bridge_exe(
    repo_root: str = VPV_REPO_ROOT,
    build_root: Optional[str] = None,
    allow_compile: bool = True,
) -> str:
    """Return path to cached `vpv_focus_face_bridge.exe`, compiling outside `repo_root` only if `allow_compile=True`."""
    repo_abs = os.path.abspath(repo_root)
    src_inc = os.path.join(repo_abs, "src")
    ort_inc = os.path.join(repo_abs, "3rdparty", "onnxruntime_directml", "include")
    face_det_cpp = os.path.join(
        src_inc, "VP-V", "modules", "input", "source_analysis", "face", "FaceDetector.cpp"
    )
    bridge_cpp = _bridge_cpp_path()

    for req in (bridge_cpp, face_det_cpp):
        if not os.path.isfile(req):
            raise FocusFaceBridgeUnavailableError(f"Missing required C++ source: {req}")
    if not os.path.isdir(ort_inc):
        raise FocusFaceBridgeUnavailableError(f"Missing ONNX Runtime include directory: {ort_inc}")

    sig = bridge_source_signature(repo_root=repo_abs, bridge_cpp=bridge_cpp)
    base_dir = build_root or os.path.join(tempfile.gettempdir(), "dj_base_focus_face_bridge")
    out_dir = os.path.join(base_dir, sig)
    exe_path = os.path.join(out_dir, "vpv_focus_face_bridge.exe")
    if os.path.isfile(exe_path):
        return exe_path

    if not allow_compile:
        raise FocusFaceBridgeUnavailableError(
            f"Cached vpv_focus_face_bridge.exe not found at {exe_path} and allow_compile=False."
        )

    vcvars = _find_vcvars64()
    if vcvars is None:
        raise FocusFaceBridgeUnavailableError(
            f"MSVC vcvars64.bat not found in {VCVARS64_CANDIDATES}; cannot build read-only focus/face bridge."
        )

    os.makedirs(out_dir, exist_ok=True)
    bat_path = os.path.join(out_dir, "build_bridge.bat")
    bat_content = "\r\n".join(
        [
            "@echo off",
            f'call "{vcvars}" >nul || exit /b 1',
            (
                "cl /nologo /std:c++17 /EHsc /O2 /fp:precise /W3 /D_CRT_SECURE_NO_WARNINGS "
                f'/I "{src_inc}" /I "{ort_inc}" "{bridge_cpp}" "{face_det_cpp}" '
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
        raise FocusFaceBridgeUnavailableError(
            f"Failed to compile vpv_focus_face_bridge.exe (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return exe_path


def unpack_focus_map_bin(data: bytes, width: int, height: int) -> Dict[str, Any]:
    """Strictly unpack & validate raw product `FocusMap::Pack` bytes (fail closed on any mismatch)."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise ValueError("FocusMap payload must be bytes-like")
    w, h = int(width), int(height)
    if w <= 0 or h <= 0:
        raise ValueError(f"Invalid FocusMap frame dimensions {w}x{h}")

    block_px = focus_block_size_for(h)
    gw = (w + block_px - 1) // block_px
    gh = (h + block_px - 1) // block_px
    n_blocks = gw * gh
    expected_bytes = n_blocks * FOCUS_MAP_BYTES_PER_BLOCK
    if len(data) != expected_bytes:
        raise ValueError(
            f"FocusMap byte size mismatch for {w}x{h} (B={block_px}, {gw}x{gh}): "
            f"got {len(data)} bytes, expected {expected_bytes}"
        )

    raw = np.frombuffer(data, dtype=_FOCUS_BLOCK_DTYPE, count=n_blocks).reshape(gh, gw)
    if bool(np.any(raw["dl"] == -32768)):
        raise ValueError("Corrupt FocusMap payload: delta int16 == -32768 outside [-32767, 32767]")
    flags = raw["f"].astype(np.uint16).copy()
    if bool(np.any((flags & ~np.uint16(FOCUS_FLAG_KNOWN_MASK)) != 0)):
        raise ValueError("Corrupt FocusMap payload: unknown flag bits set outside 0x01FF")

    defocus = (raw["d"].astype(np.float32) / np.float32(65535.0)).copy()
    delta = (raw["dl"].astype(np.float32) / np.float32(32767.0)).copy()
    conf_raw = (raw["c"].astype(np.float32) / np.float32(65535.0)).copy()
    if not (
        bool(np.all(np.isfinite(defocus)))
        and bool(np.all(np.isfinite(delta)))
        and bool(np.all(np.isfinite(conf_raw)))
    ):
        raise ValueError("Non-finite values encountered while unpacking FocusMap")

    valid = (flags & np.uint16(FOCUS_FLAG_VALID)) != 0
    in_focus = np.where(valid, np.float32(1.0) - defocus, np.float32(0.0)).astype(np.float32)
    confidence = np.where(valid, conf_raw, np.float32(0.0)).astype(np.float32)

    return {
        "block_px": block_px,
        "gw": gw,
        "gh": gh,
        "defocus": defocus,
        "in_focus": in_focus,
        "delta": delta,
        "confidence": confidence,
        "flags": flags,
        "valid": valid,
    }


def unpack_face_mask_bin(data: bytes, width: int, height: int) -> Dict[str, Any]:
    """Strictly unpack & validate raw product `FaceMask::Pack` bytes (fail closed on any mismatch)."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise ValueError("FaceMask payload must be bytes-like")
    w, h = int(width), int(height)
    if not (FACE_MASK_MIN_DIM <= w <= FACE_MASK_MAX_DIM and FACE_MASK_MIN_DIM <= h <= FACE_MASK_MAX_DIM):
        raise ValueError(f"FaceMask frame dimensions {w}x{h} outside [{FACE_MASK_MIN_DIM}, {FACE_MASK_MAX_DIM}]")

    cw = (w + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
    ch = (h + FACE_MASK_CELL_PX - 1) // FACE_MASK_CELL_PX
    sw = (w + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX
    sh = (h + FACE_MASK_SOFT_PX - 1) // FACE_MASK_SOFT_PX
    n_cells = cw * ch
    n_soft = sw * sh
    expected_bytes = FACE_MASK_FIXED_BYTES + n_cells + n_soft
    if len(data) != expected_bytes:
        raise ValueError(
            f"FaceMask byte size mismatch for {w}x{h} (cells {cw}x{ch}, soft {sw}x{sh}): "
            f"got {len(data)} bytes, expected {expected_bytes}"
        )

    magic, version, cell_px, flags, hdr_cw, hdr_ch, face_count, soft_px, reserved = struct.unpack_from(
        "<IHBBHHHBB", data, 0
    )
    if magic != FACE_MASK_MAGIC:
        raise ValueError(f"Bad FaceMask magic 0x{magic:08X} (expected 0x{FACE_MASK_MAGIC:08X})")
    if version != FACE_MASK_VERSION:
        raise ValueError(f"Unsupported FaceMask version {version} (expected {FACE_MASK_VERSION})")
    if cell_px != FACE_MASK_CELL_PX:
        raise ValueError(f"Unexpected FaceMask cell_px={cell_px} (expected {FACE_MASK_CELL_PX})")
    if (flags & ~FACE_FLAG_KNOWN_MASK) != 0:
        raise ValueError(f"Corrupt FaceMask flags 0x{flags:02X}: unknown bits outside 0x{FACE_FLAG_KNOWN_MASK:02X}")
    if soft_px != FACE_MASK_SOFT_PX:
        raise ValueError(f"Unexpected FaceMask soft_px={soft_px} (expected {FACE_MASK_SOFT_PX})")
    if hdr_cw != cw or hdr_ch != ch:
        raise ValueError(f"FaceMask grid mismatch: header has {hdr_cw}x{hdr_ch}, expected {cw}x{ch}")
    if face_count > FACE_MASK_MAX_FACES:
        raise ValueError(f"FaceMask face_count={face_count} exceeds max {FACE_MASK_MAX_FACES}")
    if reserved != 0:
        raise ValueError(f"FaceMask reserved header byte non-zero ({reserved})")

    boxes: List[Dict[str, float]] = []
    for idx in range(face_count):
        x0, y0, x1, y1, score = struct.unpack_from(
            "<5f", data, FACE_MASK_HEADER_BYTES + idx * FACE_MASK_BOX_BYTES
        )
        vals = (x0, y0, x1, y1, score)
        if not all(math.isfinite(v) for v in vals):
            raise ValueError(f"Non-finite box values at face index {idx}: {vals}")
        if not (0.0 <= x0 < x1 <= float(w)) or not (0.0 <= y0 < y1 <= float(h)) or not (0.0 <= score <= 1.0):
            raise ValueError(
                f"Out-of-contract face box at index {idx} for {w}x{h}: "
                f"x=[{x0}, {x1}], y=[{y0}, {y1}], score={score}"
            )
        boxes.append(
            {
                "x0": float(x0),
                "y0": float(y0),
                "x1": float(x1),
                "y1": float(y1),
                "score": float(score),
            }
        )

    cells = np.frombuffer(data, dtype=np.uint8, count=n_cells, offset=FACE_MASK_FIXED_BYTES).reshape(ch, cw).copy()
    soft = np.frombuffer(
        data, dtype=np.uint8, count=n_soft, offset=FACE_MASK_FIXED_BYTES + n_cells
    ).reshape(sh, sw).copy()

    return {
        "magic": int(magic),
        "version": int(version),
        "cell_px": int(cell_px),
        "soft_px": int(soft_px),
        "flags": int(flags),
        "detector_ran": bool(flags & FACE_FLAG_DETECTOR_RAN),
        "soft_mask_present": bool(flags & FACE_FLAG_SOFT_MASK),
        "truncated": bool(flags & FACE_FLAG_TRUNCATED),
        "cw": cw,
        "ch": ch,
        "sw": sw,
        "sh": sh,
        "boxes": boxes,
        "cells": cells,
        "soft": soft,
    }


def frame_byte_offset(place: Mapping[str, Any], stored_idx: int) -> int:
    """Exact 64-bit byte offset of the Y plane start for `stored_idx` in a `.yuv` or `.y4m` 4:2:0 file."""
    idx = int(stored_idx)
    if idx < 0:
        raise ValueError(f"Negative stored_idx={idx}")
    if "n_frames" in place and place["n_frames"] is not None:
        n_frames = int(place["n_frames"])
        if idx >= n_frames:
            raise ValueError(f"stored_idx={idx} out of range [0, {n_frames}) for {place.get('id', '?')}")

    w = int(place["width"])
    h = int(place["height"])
    bits = int(place["bits"])
    if w <= 0 or h <= 0 or (w % 2) != 0 or (h % 2) != 0:
        raise ValueError(f"Invalid 4:2:0 frame dimensions {w}x{h}")
    if bits not in (8, 10):
        raise ValueError(f"Unsupported bit depth {bits}; expected 8 or 10")

    n_px = w * h
    bpe = 2 if bits == 10 else 1
    payload = (n_px * 3 // 2) * bpe
    if bool(place.get("is_y4m", False)):
        hdr = int(place["y4m_header_bytes"])
        if hdr <= 0:
            raise ValueError(f"Missing positive y4m_header_bytes for {place.get('id', '?')}")
        return hdr + idx * (payload + 6) + 6
    return idx * payload


def read_native_yuv420_frame(place: Mapping[str, Any], stored_idx: int) -> Tuple[np.ndarray, np.ndarray]:
    """Read native-resolution `(Y10_float32, UV10_float32)` using exact `<< 2` (* 4.0) for 8-bit and verbatim `<u2` for 10-bit."""
    w = int(place["width"])
    h = int(place["height"])
    bits = int(place["bits"])
    n_px = w * h
    bpe = 2 if bits == 10 else 1
    payload = (n_px * 3 // 2) * bpe
    offset = frame_byte_offset(place, stored_idx)
    path = str(place["path"])

    with open(path, "rb") as fh:
        if bool(place.get("is_y4m", False)):
            fh.seek(offset - 6)
            tag = fh.read(6)
            if tag != b"FRAME\n":
                raise ValueError(
                    f"Expected b'FRAME\\n' at offset {offset - 6} in {path}, got {tag!r}"
                )
        else:
            fh.seek(offset)
        raw = fh.read(payload)
    if len(raw) != payload:
        raise ValueError(
            f"Short read in {path} at offset {offset}: got {len(raw)} of {payload} bytes"
        )

    if bits == 10:
        q = np.frombuffer(raw, dtype="<u2").astype(np.float32)
    else:
        q = np.frombuffer(raw, dtype=np.uint8).astype(np.float32) * np.float32(4.0)

    y10 = q[:n_px].reshape(h, w).copy()
    uv10 = q[n_px:].reshape(2, h // 2, w // 2).copy()
    return y10, uv10


def yuv10_to_bgr8(Y10: np.ndarray, UV10: np.ndarray, hdr: bool = False) -> np.ndarray:
    """Convert 10-bit `(Y10, UV10)` to 8-bit BGR matching `dj-base/metrics.py:yuv_to_bgr8` (pure NumPy/OpenCV)."""
    if Y10.ndim != 2 or UV10.ndim != 3 or UV10.shape[0] != 2:
        raise ValueError(f"Expected Y10 (H,W) and UV10 (2,H/2,W/2), got {Y10.shape} and {UV10.shape}")
    h, w = int(Y10.shape[0]), int(Y10.shape[1])
    u_up = cv2.resize(UV10[0].astype(np.float32), (w, h), interpolation=cv2.INTER_LINEAR)
    v_up = cv2.resize(UV10[1].astype(np.float32), (w, h), interpolation=cv2.INTER_LINEAR)

    yv = np.float32(1.164) * (Y10.astype(np.float32) * np.float32(0.25) - np.float32(16.0))
    uv = u_up * np.float32(0.25) - np.float32(128.0)
    vv = v_up * np.float32(0.25) - np.float32(128.0)

    b = np.clip(yv + np.float32(2.112) * uv, 0.0, 255.0)
    g = np.clip(yv - np.float32(0.213) * uv - np.float32(0.533) * vv, 0.0, 255.0)
    r = np.clip(yv + np.float32(1.793) * vv, 0.0, 255.0)
    bgr = np.stack([b, g, r], axis=-1).astype(np.uint8)
    if hdr:
        p = bgr.astype(np.float32) / np.float32(255.0)
        bgr = ((p ** np.float32(0.6)) * np.float32(255.0)).astype(np.uint8)
    return bgr
