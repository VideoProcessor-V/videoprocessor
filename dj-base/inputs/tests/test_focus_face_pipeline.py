"""test_focus_face_pipeline.py: Pure-Python adversarial tests for Entry #34
(Product Focus-Map & Face-Mask Files + Side-by-Side Sheet).

Strictly derived from unchanged VP-V product C++ headers:
  - FocusMap.h       (kUnitVersion=2, 8 B/block <HhHH, edge law v2)
  - FaceMask.h       (magic 'FACE'=0x45434146, v1, 16px cells, 4px soft, max 32 faces)
  - FaceDetector.h   (Backend::Cpu reference, no DirectML fallback in this bridge)
  - RegionEvidence.h (BlockSizeFor(h) geometry)
  - BusyEdge.h       (3x3 Sobel magnitude)
  - GrainSplit.h     (shared grain split)

Hard locks:
  - Pure Python, ZERO skips, ZERO cl.exe / MSBuild, ZERO GPU / CUDA / DirectML.
  - Run with: python -I -B -m unittest discover -s D:\\codex\\reviews-scratch\\dj-base\\inputs\\tests -p test_focus_face_pipeline.py -v
"""
from __future__ import annotations

import hashlib
import inspect
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple
from unittest import mock

import cv2
import numpy as np

INPUTS_DIR = Path(__file__).resolve().parent.parent
if str(INPUTS_DIR) not in sys.path:
    sys.path.insert(0, str(INPUTS_DIR))

import focus_face_bridge as ffb  # noqa: E402

# ---------------------------------------------------------------------------
# Upstream VP-V contract constants (verified independently against headers)
# ---------------------------------------------------------------------------
_EXT_FIXTURES_ENV = os.environ.get("DJ_BASE_EXTERNAL_FIXTURES", "").strip()
_EXT_FIXTURES_ROOT = Path(_EXT_FIXTURES_ENV) if _EXT_FIXTURES_ENV else None
_UPSTREAM_REPO_ENV = os.environ.get("VP_UPSTREAM_REPO_ROOT", "").strip()
UPSTREAM_REPO_ROOT: Optional[Path] = (
    Path(_UPSTREAM_REPO_ENV)
    if _UPSTREAM_REPO_ENV
    else (Path(r"C:\dev\vp-train2-build") if os.name == "nt" else None)
)
UPSTREAM_SRC_DIR: Optional[Path] = (UPSTREAM_REPO_ROOT / "src" / "VP-V") if UPSTREAM_REPO_ROOT is not None else None
FOCUS_MAP_H: Optional[Path] = (UPSTREAM_SRC_DIR / "modules" / "input" / "source_analysis" / "focus_map" / "FocusMap.h") if UPSTREAM_SRC_DIR is not None else None
FACE_MASK_H: Optional[Path] = (UPSTREAM_SRC_DIR / "modules" / "input" / "source_analysis" / "face" / "FaceMask.h") if UPSTREAM_SRC_DIR is not None else None
FACE_DETECTOR_H: Optional[Path] = (UPSTREAM_SRC_DIR / "modules" / "input" / "source_analysis" / "face" / "FaceDetector.h") if UPSTREAM_SRC_DIR is not None else None
REGION_EVIDENCE_H: Optional[Path] = (UPSTREAM_SRC_DIR / "modules" / "input" / "source_analysis" / "regions" / "RegionEvidence.h") if UPSTREAM_SRC_DIR is not None else None

OWNER_LIST_TXT = (_EXT_FIXTURES_ROOT / "soft" / "owner-set-faces" / "list.txt") if _EXT_FIXTURES_ROOT else Path("soft/owner-set-faces/list.txt")
STOCK_PLACES_JSON = (_EXT_FIXTURES_ROOT / "soft" / "stock" / "places.json") if _EXT_FIXTURES_ROOT else Path("soft/stock/places.json")
TEST_SETS_JSON = INPUTS_DIR.parent / "manifests" / "test_sets.json"
MANIFEST_JSON = INPUTS_DIR / "focus_face_places.json"
BRIDGE_CPP = INPUTS_DIR / "cpp" / "vpv_focus_face_bridge.cpp"
SHEET_PY = INPUTS_DIR / "focus_face_sheet.py"

# FocusMap::Flag values from FocusMap.h:40-53
FM_FLAG_VALID = 1
FM_FLAG_NO_SPLIT = 2
FM_FLAG_NO_MOTION = 4
FM_FLAG_CAMERA_MOTION = 8
FM_FLAG_NO_PREVIOUS = 16
FM_FLAG_CHANGED = 32
FM_FLAG_SHARPER = 64
FM_FLAG_LOW_CONFIDENCE = 128
FM_FLAG_NO_PREVIOUS_RETAINED = 256

# FaceMask::Flags values from FaceMask.h:44-48
FACE_FLAG_DETECTOR_RAN = 1 << 0
FACE_FLAG_SOFT_MASK = 1 << 1
FACE_FLAG_TRUNCATED = 1 << 2

EXPECTED_O_IDS = [f"O{i:02d}" for i in range(1, 19)]
EXPECTED_B_IDS = [f"B{i:02d}" for i in range(1, 27)]
EXPECTED_RACE_IDS = [
    "Jockey_247",
    "ReadySetGo_362",
    "YachtRide_247",
    "Jockey_593",
    "crowd_run_203",
    "park_joy_300",
]
EXPECTED_ALL_50_IDS = EXPECTED_O_IDS + EXPECTED_B_IDS + EXPECTED_RACE_IDS
REQUIRED_SHEET_IDS = ["O04", "O05", "O06", "B18", "B21", "Jockey_247", "ReadySetGo_362"]
EXTRA_DARK_CANDIDATES = {"B17", "O12", "O13"}


# ---------------------------------------------------------------------------
# Independent reference helpers (derived straight from C++ headers)
# ---------------------------------------------------------------------------
def _ref_block_size_for(frame_height: int) -> int:
    """Exact mirror of RegionEvidence::BlockSizeFor (RegionEvidence.h:99-106)."""
    if frame_height <= 0:
        return 16
    e = math.floor(math.log2(float(frame_height) / 1080.0) + 0.5)
    shift = int(e)
    b = (16 << min(shift, 2)) if shift >= 0 else (16 >> min(-shift, 1))
    return max(8, min(64, b))


def _pack_u16_unorm(v: float) -> int:
    """Exact mirror of FocusMap::Pack u16 lambda (FocusMap.h:131-134)."""
    if not math.isfinite(v) or not (v > 0.0):
        return 0
    return int(round(min(v, 1.0) * 65535.0))


def _pack_i16_snorm(v: float) -> int:
    """Exact mirror of FocusMap::Pack i16 lambda (FocusMap.h:135-138)."""
    if not math.isfinite(v):
        return 0
    return int(round(min(max(v, -1.0), 1.0) * 32767.0))


def _pack_focus_map_blocks(blocks: Sequence[Tuple[float, float, float, int]]) -> bytes:
    """Pack sequence of (defocus, delta, confidence, flags) into 8 B/block LE bytes."""
    buf = bytearray()
    for defocus, delta, confidence, flags in blocks:
        buf.extend(
            struct.pack(
                "<HhHH",
                _pack_u16_unorm(defocus),
                _pack_i16_snorm(delta),
                _pack_u16_unorm(confidence),
                int(flags) & 0xFFFF,
            )
        )
    return bytes(buf)


def _pack_face_mask(
    width: int,
    height: int,
    boxes: Sequence[Tuple[float, float, float, float, float]],
    flags: int = FACE_FLAG_DETECTOR_RAN,
    cells: Optional[np.ndarray] = None,
    soft: Optional[np.ndarray] = None,
    *,
    magic: int = 0x45434146,
    version: int = 1,
    cell_px: int = 16,
    soft_px: int = 4,
    cw_override: Optional[int] = None,
    ch_override: Optional[int] = None,
    face_count_override: Optional[int] = None,
) -> bytes:
    """Pack synthetic FaceMask.h payload (header 16 B + 32*20 B boxes + cells + soft)."""
    cw = cw_override if cw_override is not None else ((width + 15) >> 4)
    ch = ch_override if ch_override is not None else ((height + 15) >> 4)
    sw = (width + 3) >> 2
    sh = (height + 3) >> 2

    trunc = len(boxes) > 32
    kept = list(boxes[:32])
    n_faces = face_count_override if face_count_override is not None else len(kept)
    eff_flags = (flags | FACE_FLAG_SOFT_MASK | (FACE_FLAG_TRUNCATED if trunc else 0)) & 0xFF

    header = struct.pack(
        "<IHBBHHHBB",
        magic,
        version,
        cell_px & 0xFF,
        eff_flags,
        cw,
        ch,
        n_faces,
        soft_px & 0xFF,
        0,
    )
    assert len(header) == 16

    box_bytes = bytearray(32 * 20)
    for i, b in enumerate(kept):
        struct.pack_into("<5f", box_bytes, i * 20, *b)

    if cells is None:
        cells_arr = np.zeros((max(ch, 0), max(cw, 0)), dtype=np.uint8)
    else:
        cells_arr = np.asarray(cells, dtype=np.uint8)
    if soft is None:
        soft_arr = np.zeros((sh, sw), dtype=np.uint8)
    else:
        soft_arr = np.asarray(soft, dtype=np.uint8)

    return header + bytes(box_bytes) + cells_arr.tobytes() + soft_arr.tobytes()


def _strip_cpp_comments(src: str) -> str:
    """Strip C/C++ // and /* */ comments while preserving string/char literals."""
    out: List[str] = []
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if c == '"' or c == "'":
            quote = c
            out.append(c)
            i += 1
            while i < n:
                ch = src[i]
                out.append(ch)
                if ch == "\\" and i + 1 < n:
                    out.append(src[i + 1])
                    i += 2
                    continue
                i += 1
                if ch == quote:
                    break
        elif c == "/" and nxt == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
        elif c == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                if src[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _hash_sources(sources: Sequence[Tuple[str, str]]) -> str:
    h = hashlib.sha256()
    for rel_key, abs_path in sources:
        h.update(rel_key.encode("utf-8"))
        h.update(b"\0")
        h.update(Path(abs_path).read_bytes())
        h.update(b"\0")
    return h.hexdigest()


def _load_manifest() -> Dict[str, Any]:
    assert MANIFEST_JSON.is_file(), f"Missing manifest: {MANIFEST_JSON}"
    return json.loads(MANIFEST_JSON.read_text(encoding="utf-8"))


def _manifest_places_map(manifest: Dict[str, Any]) -> Tuple[Dict[str, Dict[str, Any]], int]:
    """Return (id -> place dict, raw_count) while supporting dict or list storage."""
    raw = manifest.get("places")
    if isinstance(raw, dict):
        out: Dict[str, Dict[str, Any]] = {}
        for k, v in raw.items():
            entry = dict(v)
            entry.setdefault("id", k)
            out[str(k)] = entry
        return out, len(raw)
    if isinstance(raw, list):
        out = {}
        for item in raw:
            pid = str(item.get("id") or item.get("name") or "")
            assert pid, f"Place entry missing id/name: {item!r}"
            out[pid] = dict(item)
        return out, len(raw)
    raise AssertionError(f"manifest['places'] must be dict or list, got {type(raw).__name__}")


def _place_path(p: Dict[str, Any]) -> str:
    return str(p.get("file") or p.get("path") or "")


def _place_wh(p: Dict[str, Any]) -> Tuple[int, int]:
    w = p.get("w", p.get("width"))
    h = p.get("h", p.get("height"))
    assert w is not None and h is not None, f"Place missing w/h: {p!r}"
    return int(w), int(h)


def _place_bits(p: Dict[str, Any]) -> int:
    b = p.get("bits", p.get("bit_depth"))
    assert b in (8, 10), f"Place bits must be 8 or 10: {p!r}"
    return int(b)


def _place_is_y4m(p: Dict[str, Any]) -> bool:
    if "y4m" in p:
        return bool(p["y4m"])
    fmt = str(p.get("format", "")).lower()
    return fmt == "y4m" or _place_path(p).lower().endswith(".y4m")


def _parse_y4m_header(path: Path) -> Tuple[int, int, int, bytes]:
    """Read first line of a YUV4MPEG2 file and return (header_len, w, h, raw_header)."""
    with path.open("rb") as f:
        hdr = f.readline()
    assert hdr.startswith(b"YUV4MPEG2 "), f"Bad Y4M signature in {path}: {hdr[:40]!r}"
    tokens = hdr.decode("ascii").strip().split()
    w = h = None
    for tok in tokens[1:]:
        if tok.startswith("W"):
            w = int(tok[1:])
        elif tok.startswith("H"):
            h = int(tok[1:])
    assert w is not None and h is not None, f"Y4M header missing W/H in {path}: {hdr!r}"
    return len(hdr), w, h, hdr


def _parse_owner_list_dimensions() -> Dict[str, Tuple[int, int]]:
    dims: Dict[str, Tuple[int, int]] = {}
    for line in OWNER_LIST_TXT.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        cols = line.split("\t")
        name = cols[0].strip()
        w_s, h_s = cols[3].strip().lower().split("x")
        dims[name] = (int(w_s), int(h_s))
    return dims


def _write_raw_yuv420(path: Path, frames_y: Sequence[np.ndarray], frames_u: Sequence[np.ndarray], frames_v: Sequence[np.ndarray], bits: int) -> None:
    dtype = np.uint8 if bits == 8 else np.dtype("<u2")
    with path.open("wb") as f:
        for y, u, v in zip(frames_y, frames_u, frames_v):
            f.write(np.asarray(y, dtype=dtype).tobytes())
            f.write(np.asarray(u, dtype=dtype).tobytes())
            f.write(np.asarray(v, dtype=dtype).tobytes())


def _write_y4m_8bit(path: Path, frames_y: Sequence[np.ndarray], frames_u: Sequence[np.ndarray], frames_v: Sequence[np.ndarray]) -> int:
    h, w = frames_y[0].shape
    hdr = f"YUV4MPEG2 W{w} H{h} F50:1 Ip A0:0 C420mpeg2\n".encode("ascii")
    with path.open("wb") as f:
        f.write(hdr)
        for y, u, v in zip(frames_y, frames_u, frames_v):
            f.write(b"FRAME\n")
            f.write(np.asarray(y, dtype=np.uint8).tobytes())
            f.write(np.asarray(u, dtype=np.uint8).tobytes())
            f.write(np.asarray(v, dtype=np.uint8).tobytes())
    return len(hdr)


def _normalize_uv10(uv: np.ndarray, h: int, w: int) -> Tuple[np.ndarray, np.ndarray]:
    """Accept either (2, H//2, W//2) or (H//2, W//2, 2) UV layout."""
    if uv.shape == (2, h // 2, w // 2):
        return uv[0], uv[1]
    if uv.shape == (h // 2, w // 2, 2):
        return uv[..., 0], uv[..., 1]
    raise AssertionError(f"Unexpected UV10 shape {uv.shape} for frame {w}x{h}")


# ---------------------------------------------------------------------------
# 1. Product Source Authenticity & Static Guard Tests
# ---------------------------------------------------------------------------
class CppBridgeStaticGuardTests(unittest.TestCase):
    def test_bridge_cpp_includes_product_headers_and_enforces_safe_laws(self) -> None:
        self.assertTrue(BRIDGE_CPP.is_file(), f"Missing bridge C++ source: {BRIDGE_CPP}")
        raw = BRIDGE_CPP.read_text(encoding="utf-8")
        code = _strip_cpp_comments(raw)

        for hdr in ("FocusMap.h", "RegionEvidence.h", "BusyEdge.h", "FaceMask.h", "FaceDetector.h"):
            self.assertRegex(
                code,
                rf'#\s*include\s*[<"][^>"]*{re.escape(hdr)}[>"]',
                f"vpv_focus_face_bridge.cpp must include product header {hdr}",
            )

        # Must run FaceMask CPU reference EP ONLY — never DirectMl / DirectMlWarp.
        self.assertRegex(code, r"\bBackend::Cpu\b", "Bridge must explicitly use FaceMask::Backend::Cpu")
        self.assertNotRegex(code, r"\bBackend::DirectMl\b", "Bridge must NEVER use Backend::DirectMl")
        self.assertNotRegex(code, r"\bBackend::DirectMlWarp\b", "Bridge must NEVER use Backend::DirectMlWarp")

        # Must use real product FocusMap & Sobel calls (never private re-implementation).
        self.assertRegex(
            code,
            r"(DefocusBlockEdge|ComputeGrid)",
            "Bridge must call VP-V FocusMap product function (DefocusBlockEdge / ComputeGrid)",
        )
        self.assertRegex(
            code,
            r"(SobelMagnitude|EdgeSums)",
            "Bridge must call VP-V edge product function (SobelMagnitude / EdgeSums)",
        )

        # Must use 64-bit file seek (MSVC long is 32-bit -> bare fseek overflows at 2 GiB!).
        has_64_seek = bool(re.search(r"\b(_fseeki64|seekg)\b", code))
        self.assertTrue(has_64_seek, "Bridge must use 64-bit file seek (_fseeki64 or seekg) for >4 GiB HFR files")
        self.assertIsNone(
            re.search(r"(?<![A-Za-z0-9_])fseek\s*\(", code),
            "Bridge must NEVER call 32-bit fseek() — overflows on 14.9 GB HFR .yuv files!",
        )

        # Exact 8-bit -> 10-bit limited-range shift (<< 2 or * 4), NEVER 1023/255.
        has_exact_shift = bool(re.search(r"(<<\s*2\b|\*\s*4(?:\.0f?)?\b)", code))
        self.assertTrue(has_exact_shift, "Bridge must convert 8-bit samples via exact << 2 / * 4")
        self.assertIsNone(
            re.search(r"1023(?:\.0f?)?\s*/\s*255(?:\.0f?)?", code),
            "Bridge must NEVER use 1023.0/255.0 scaling for 8-bit limited-range video!",
        )

        # CLI contract modes.
        self.assertIn("--self-check", code)
        self.assertIn("--run-batch", code)

        # No silent swallowed catch blocks.
        self.assertIsNone(
            re.search(r"catch\s*\([^)]*\)\s*\{\s*\}", code),
            "Bridge must not swallow exceptions in empty catch blocks",
        )

    def test_strip_cpp_comments_negative_control(self) -> None:
        sample = '/* Backend::DirectMl */\n// fseek(f, 0, SEEK_SET)\nauto ok = Backend::Cpu;\n'
        stripped = _strip_cpp_comments(sample)
        self.assertNotIn("DirectMl", stripped)
        self.assertNotIn("fseek", stripped)
        self.assertIn("Backend::Cpu", stripped)

    def test_collect_transitive_bridge_sources_complete_deterministic_and_sensitive(self) -> None:
        sources_a = ffb.collect_transitive_bridge_sources(
            repo_root=str(ffb.VPV_REPO_ROOT),
            bridge_cpp=str(BRIDGE_CPP),
        )
        sources_b = ffb.collect_transitive_bridge_sources(
            repo_root=str(ffb.VPV_REPO_ROOT),
            bridge_cpp=str(BRIDGE_CPP),
        )
        self.assertEqual(sources_a, sources_b, "collect_transitive_bridge_sources must be deterministic")
        self.assertGreater(len(sources_a), 7, "Expected transitive closure of bridge sources")

        basenames = {os.path.basename(p) for _, p in sources_a}
        for req in (
            "FocusMap.h",
            "RegionEvidence.h",
            "BusyEdge.h",
            "GrainSplit.h",
            "FaceMask.h",
            "FaceDetector.h",
            "FaceDetector.cpp",
        ):
            self.assertIn(req, basenames, f"Transitive bridge sources missing required product file: {req}")

        for _, abs_path in sources_a:
            self.assertTrue(os.path.isfile(abs_path), f"Collected source missing on disk: {abs_path}")

        base_hash = _hash_sources(sources_a)
        with tempfile.TemporaryDirectory() as td:
            copy_cpp = Path(td) / "vpv_focus_face_bridge.cpp"
            shutil.copy2(BRIDGE_CPP, copy_cpp)
            src_unmod = ffb.collect_transitive_bridge_sources(
                repo_root=str(ffb.VPV_REPO_ROOT),
                bridge_cpp=str(copy_cpp),
            )
            # Hash of file contents (replacing only the bridge key path) matches when unmodified.
            self.assertEqual(
                hashlib.sha256(copy_cpp.read_bytes()).hexdigest(),
                hashlib.sha256(BRIDGE_CPP.read_bytes()).hexdigest(),
            )
            self.assertEqual(
                {os.path.basename(p) for _, p in src_unmod},
                basenames,
            )
            # Mutating one byte in temp bridge_cpp must change the computed content hash AND bridge_source_signature().
            sig_base = ffb.bridge_source_signature(
                repo_root=str(ffb.VPV_REPO_ROOT),
                bridge_cpp=str(copy_cpp),
            )
            self.assertEqual(len(sig_base), 16)
            copy_cpp.write_text(copy_cpp.read_text(encoding="utf-8") + "\n// hash-probe\n", encoding="utf-8")
            src_mod = ffb.collect_transitive_bridge_sources(
                repo_root=str(ffb.VPV_REPO_ROOT),
                bridge_cpp=str(copy_cpp),
            )
            sig_mod = ffb.bridge_source_signature(
                repo_root=str(ffb.VPV_REPO_ROOT),
                bridge_cpp=str(copy_cpp),
            )
            self.assertNotEqual(_hash_sources(src_mod), base_hash, "Hash must change when bridge source changes")
            self.assertNotEqual(sig_mod, sig_base, "bridge_source_signature() must change when bridge source changes")

    def test_ensure_bridge_exe_allow_compile_false_fails_closed_without_invoking_cl(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            with (
                mock.patch.object(subprocess, "run", side_effect=AssertionError("subprocess.run MUST NOT be called when allow_compile=False")),
                mock.patch.object(subprocess, "Popen", side_effect=AssertionError("subprocess.Popen MUST NOT be called when allow_compile=False")),
                mock.patch.object(subprocess, "check_output", side_effect=AssertionError("subprocess.check_output MUST NOT be called when allow_compile=False")),
            ):
                with self.assertRaises(ffb.FocusFaceBridgeUnavailableError):
                    ffb.ensure_focus_face_bridge_exe(
                        repo_root=str(ffb.VPV_REPO_ROOT),
                        build_root=td,
                        allow_compile=False,
                    )


# ---------------------------------------------------------------------------
# 2. Exported Constants Parity Against Upstream Headers
# ---------------------------------------------------------------------------
class BridgeConstantsContractTests(unittest.TestCase):
    def test_constants_match_upstream_cpp_headers(self) -> None:
        self.assertEqual(ffb.VPV_PRODUCT_COMMIT, "985feb71c")
        self.assertEqual(ffb.FOCUS_MAP_UNIT_VERSION, 2)
        self.assertEqual(ffb.FOCUS_MAP_BYTES_PER_BLOCK, 8)
        self.assertAlmostEqual(ffb.FOCUS_MAP_MIN_CONFIDENCE, 0.3, places=12)
        self.assertEqual(ffb.FACE_MASK_MAGIC, 0x45434146)
        self.assertEqual(ffb.FACE_MASK_VERSION, 1)
        self.assertEqual(ffb.FACE_MASK_CELL_PX, 16)
        self.assertEqual(ffb.FACE_MASK_SOFT_PX, 4)
        self.assertEqual(ffb.FACE_MASK_MAX_FACES, 32)
        self.assertEqual(ffb.FACE_MASK_HEADER_BYTES, 16)
        self.assertEqual(ffb.FACE_MASK_BOX_BYTES, 20)
        self.assertEqual(ffb.FACE_MASK_FIXED_BYTES, 656)

        self.assertTrue(os.path.isdir(ffb.VPV_REPO_ROOT), f"VPV_REPO_ROOT missing: {ffb.VPV_REPO_ROOT}")
        self.assertTrue(os.path.isdir(ffb.VPV_ORT_RUNTIME_DIR), f"VPV_ORT_RUNTIME_DIR missing: {ffb.VPV_ORT_RUNTIME_DIR}")
        self.assertTrue(os.path.isfile(ffb.VPV_YUNET_MODEL_PATH), f"VPV_YUNET_MODEL_PATH missing: {ffb.VPV_YUNET_MODEL_PATH}")

        # Cross-verify against live unchanged upstream header text.
        fm_txt = FOCUS_MAP_H.read_text(encoding="utf-8")
        self.assertIn(f"kUnitVersion = {ffb.FOCUS_MAP_UNIT_VERSION}", fm_txt)
        self.assertIn(f"kBytesPerBlock = {ffb.FOCUS_MAP_BYTES_PER_BLOCK}", fm_txt)
        self.assertIn(f"minConfidence = {ffb.FOCUS_MAP_MIN_CONFIDENCE}", fm_txt)

        face_txt = FACE_MASK_H.read_text(encoding="utf-8")
        self.assertIn(f"kMagic = 0x{ffb.FACE_MASK_MAGIC:08X}u", face_txt)
        self.assertIn(f"kVersion = {ffb.FACE_MASK_VERSION}", face_txt)
        self.assertIn(f"kMaxFaces = {ffb.FACE_MASK_MAX_FACES}", face_txt)
        self.assertIn(f"kHeaderBytes = {ffb.FACE_MASK_HEADER_BYTES}", face_txt)
        self.assertIn(f"kBoxBytes = {ffb.FACE_MASK_BOX_BYTES}", face_txt)
        self.assertEqual(
            ffb.FACE_MASK_HEADER_BYTES + ffb.FACE_MASK_MAX_FACES * ffb.FACE_MASK_BOX_BYTES,
            ffb.FACE_MASK_FIXED_BYTES,
        )


# ---------------------------------------------------------------------------
# 3. Manifest Completeness & Disk Integrity Tests
# ---------------------------------------------------------------------------
class FocusFaceManifestAndDiskTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = _load_manifest()
        cls.places, cls.raw_count = _manifest_places_map(cls.manifest)
        cls.owner_dims = _parse_owner_list_dimensions()
        cls.stock_places = json.loads(STOCK_PLACES_JSON.read_text(encoding="utf-8"))
        cls.test_sets = json.loads(TEST_SETS_JSON.read_text(encoding="utf-8"))

    def test_exact_50_places_no_duplicates(self) -> None:
        self.assertEqual(self.raw_count, 50, "Manifest must contain all 50 places with zero duplicates")
        self.assertEqual(len(self.places), 50, "Unique place count must be 50")
        expected = set(EXPECTED_ALL_50_IDS)
        actual = set(self.places.keys())
        self.assertEqual(sorted(expected - actual), [], "Missing places in focus_face_places.json")
        self.assertEqual(sorted(actual - expected), [], "Unexpected extra places in focus_face_places.json")

    def test_sheet_places_covers_entry_34_requirements(self) -> None:
        sheet = self.manifest.get("sheet_places")
        self.assertIsInstance(sheet, list, "manifest['sheet_places'] must be a list")
        sheet_ids: List[str] = []
        for item in sheet:
            if isinstance(item, str):
                pid = item
                p = self.places[pid]
                idx = p.get("sheet_frame_idx", p.get("stored_idx", p.get("sheet_stored_idx")))
            elif isinstance(item, dict):
                pid = str(item.get("id") or item.get("name") or "")
                idx = item.get("stored_idx")
            else:
                raise AssertionError(f"Unsupported sheet_places item: {item!r}")
            self.assertIn(pid, self.places, f"sheet_places references unknown place {pid!r}")
            self.assertIsInstance(idx, int, f"sheet_places[{pid}] missing integer stored_idx")
            n_frames = int(self.places[pid].get("n", self.places[pid].get("n_frames", 0)))
            self.assertGreater(n_frames, 0, f"Place {pid} missing positive frame count")
            self.assertGreaterEqual(idx, 0, f"sheet_places[{pid}] stored_idx < 0")
            self.assertLess(idx, n_frames, f"sheet_places[{pid}] stored_idx {idx} >= n_frames {n_frames}")
            sheet_ids.append(pid)

        self.assertEqual(len(sheet_ids), len(set(sheet_ids)), f"Duplicate entries in sheet_places: {sheet_ids}")
        for req in REQUIRED_SHEET_IDS:
            self.assertIn(req, sheet_ids, f"Entry #34 required sheet place missing: {req}")

        # Must include at least one additional dark scene beyond B18.
        extra_dark = [
            pid
            for pid in sheet_ids
            if pid != "B18" and (pid in EXTRA_DARK_CANDIDATES or "dark" in str(self.places[pid].get("kind", "")).lower())
        ]
        self.assertTrue(extra_dark, f"sheet_places must include an additional dark scene beyond B18; got {sheet_ids}")

    def test_every_file_exists_divides_cleanly_and_matches_upstream_metadata(self) -> None:
        for pid in EXPECTED_ALL_50_IDS:
            p = self.places[pid]
            path = Path(_place_path(p))
            w, h = _place_wh(p)
            bits = _place_bits(p)
            self.assertTrue(path.is_file(), f"Place {pid} media file missing on disk: {path}")
            fsize = path.stat().st_size
            self.assertGreater(fsize, 0, f"Place {pid} file is empty: {path}")

            if _place_is_y4m(p):
                self.assertEqual(bits, 8, f"Y4M place {pid} expected 8-bit")
                hdr_len, yw, yh, _ = _parse_y4m_header(path)
                self.assertEqual((yw, yh), (w, h), f"Y4M header W/H mismatch for {pid}")
                self.assertIn("y4m_header_bytes", p, f"Y4M place {pid} missing y4m_header_bytes")
                self.assertEqual(int(p["y4m_header_bytes"]), hdr_len, f"Y4M y4m_header_bytes mismatch for {pid}")
                frame_stride = w * h * 3 // 2 + 6  # + len(b"FRAME\n")
                self.assertEqual(
                    (fsize - hdr_len) % frame_stride,
                    0,
                    f"Y4M file {pid} size does not divide cleanly into frames",
                )
                n_disk = (fsize - hdr_len) // frame_stride
            else:
                frame_bytes = w * h * 3 if bits == 10 else w * h * 3 // 2
                self.assertEqual(
                    fsize % frame_bytes,
                    0,
                    f"Raw YUV file {pid} size ({fsize}) not divisible by frame_bytes ({frame_bytes})",
                )
                n_disk = fsize // frame_bytes

            self.assertIn("file_bytes", p, f"Place {pid} missing file_bytes")
            self.assertEqual(int(p["file_bytes"]), fsize, f"file_bytes mismatch for {pid}")

            if "n" in p or "n_frames" in p:
                n_manifest = int(p.get("n", p.get("n_frames")))
                self.assertEqual(n_manifest, n_disk, f"Frame count mismatch for {pid}")

            # Validate dump_frames uniqueness, strict monotonicity, and bounds.
            dump_frames = p.get("dump_frames")
            self.assertIsInstance(dump_frames, list, f"Place {pid} missing dump_frames list")
            self.assertGreater(len(dump_frames), 0, f"Place {pid} has empty dump_frames")
            self.assertEqual(dump_frames, sorted(set(dump_frames)), f"Place {pid} dump_frames not strictly ascending unique: {dump_frames}")
            self.assertGreaterEqual(dump_frames[0], 0, f"Place {pid} dump_frames has negative index")
            self.assertLess(dump_frames[-1], n_disk, f"Place {pid} dump_frames out of bounds ({dump_frames[-1]} >= {n_disk})")

            if pid in self.owner_dims:
                self.assertEqual((w, h), self.owner_dims[pid], f"Owner place {pid} W/H mismatch vs list.txt")
                self.assertEqual(bits, 10, f"Owner place {pid} .yuv must be 10-bit")
            elif pid in self.stock_places:
                sp = self.stock_places[pid]
                self.assertEqual((w, h), (sp["w"], sp["h"]), f"Stock place {pid} W/H mismatch vs places.json")
                self.assertEqual(bits, sp["bits"], f"Stock place {pid} bits mismatch vs places.json")
                self.assertEqual(bool(p.get("hdr")), bool(sp["hdr"]), f"Stock place {pid} hdr mismatch vs places.json")

        # Cross-check race start_frame and crop parity against test_sets.json.
        ts_races = {str(r["id"]): r for r in self.test_sets["full"]["races"]}
        for rid in EXPECTED_RACE_IDS:
            self.assertIn(rid, ts_races, f"Missing race {rid} in test_sets.json")
            self.assertEqual(int(self.places[rid]["start_frame"]), int(ts_races[rid]["start_frame"]), f"start_frame mismatch for {rid}")
            self.assertEqual(list(self.places[rid]["crop"]), list(ts_races[rid]["crop"]), f"crop mismatch for {rid}")

    def test_large_file_byte_offsets_exceed_32bit(self) -> None:
        jockey = self.places["Jockey_247"]
        rsg = self.places["ReadySetGo_362"]
        expected_jockey = 247 * 3840 * 2160 * 3
        expected_rsg = 362 * 3840 * 2160 * 3
        self.assertEqual(expected_jockey, 6_146_150_400)
        self.assertGreater(expected_jockey, 2**32 - 1)
        self.assertEqual(ffb.frame_byte_offset(jockey, 247), expected_jockey)
        self.assertEqual(ffb.frame_byte_offset(rsg, 362), expected_rsg)
        self.assertGreater(expected_rsg, 2**33)

        # Y4M offset MUST point to the Y-plane start (past header + FRAME\n marker, never onto b"FRAME\n").
        crowd = self.places["crowd_run_203"]
        hdr_len, cw, ch, _ = _parse_y4m_header(Path(_place_path(crowd)))
        frame_payload = cw * ch * 3 // 2
        expected_crowd = hdr_len + 203 * (frame_payload + 6) + 6
        actual_crowd = ffb.frame_byte_offset(crowd, 203)
        self.assertEqual(
            actual_crowd,
            expected_crowd,
            f"Y4M offset for crowd_run_203 frame 203 must point past b'FRAME\\n': expected {expected_crowd}, got {actual_crowd}",
        )

        # Negative control: 32-bit unsigned truncation corrupts Jockey_247 offset.
        self.assertNotEqual(expected_jockey & 0xFFFFFFFF, expected_jockey)


# ---------------------------------------------------------------------------
# 4. RegionEvidence::BlockSizeFor Geometry Parity
# ---------------------------------------------------------------------------
class BlockSizeParityTests(unittest.TestCase):
    def test_block_size_matches_upstream_across_every_boundary_and_edge(self) -> None:
        heights = [
            -1080, -1, 0, 1, 32, 480, 720, 760, 763, 764, 765,
            800, 858, 1080, 1527, 1528, 2100, 2160, 3054, 3055, 4320, 8640,
        ]
        for h in heights:
            expected = _ref_block_size_for(h)
            actual = ffb.focus_block_size_for(h)
            self.assertEqual(actual, expected, f"BlockSizeFor({h}): expected {expected}, got {actual}")

        # Verify exact boundary transitions stated in RegionEvidence.h.
        self.assertEqual(ffb.focus_block_size_for(0), 16)
        self.assertEqual(ffb.focus_block_size_for(763), 8)
        self.assertEqual(ffb.focus_block_size_for(764), 16)
        self.assertEqual(ffb.focus_block_size_for(1527), 16)
        self.assertEqual(ffb.focus_block_size_for(1528), 32)
        self.assertEqual(ffb.focus_block_size_for(3054), 32)
        self.assertEqual(ffb.focus_block_size_for(3055), 64)
        self.assertEqual(ffb.focus_block_size_for(8640), 64)

        # Negative control: naive linear round(h/1080) * 16 disagrees at key heights.
        naive_diffs = [h for h in (764, 1528, 3055, 3240) if max(8, min(64, round(h / 1080.0) * 16)) != _ref_block_size_for(h)]
        self.assertGreaterEqual(len(naive_diffs), 3, f"Negative control must diverge from power-of-two law at >=3 heights, got {naive_diffs}")


# ---------------------------------------------------------------------------
# 5. FocusMap Binary Contract & Negative Controls
# ---------------------------------------------------------------------------
class FocusMapBinaryContractTests(unittest.TestCase):
    def test_exact_roundtrip_and_invalid_block_suppression_negative_control(self) -> None:
        w, h = 130, 70  # B=8 -> gw=17, gh=9 -> 153 blocks
        b_px = _ref_block_size_for(h)
        gw = (w + b_px - 1) // b_px
        gh = (h + b_px - 1) // b_px
        n = gw * gh
        self.assertEqual((b_px, gw, gh, n), (8, 17, 9, 153))

        blocks: List[Tuple[float, float, float, int]] = [(0.5, 0.0, 0.5, FM_FLAG_VALID)] * n
        # Extreme valid cases
        blocks[0] = (0.0, -1.0, 0.0, FM_FLAG_VALID | FM_FLAG_NO_PREVIOUS)
        blocks[1] = (0.5, 0.0, 0.3, FM_FLAG_VALID | FM_FLAG_NO_SPLIT)
        blocks[2] = (1.0, 1.0, 1.0, FM_FLAG_VALID | FM_FLAG_CHANGED)
        blocks[3] = (0.25, -0.5, 0.9, FM_FLAG_VALID | FM_FLAG_CHANGED | FM_FLAG_SHARPER | FM_FLAG_CAMERA_MOTION)
        blocks[4] = (0.75, 0.5, 0.9, FM_FLAG_VALID | FM_FLAG_NO_MOTION | FM_FLAG_NO_PREVIOUS_RETAINED)
        # Same-input negative control: exact same non-zero packed bytes, kValid UNSET!
        blocks[5] = (0.75, 0.5, 0.9, 0)
        blocks[6] = (0.4, -0.2, 0.8, FM_FLAG_LOW_CONFIDENCE)

        payload = _pack_focus_map_blocks(blocks)
        self.assertEqual(len(payload), n * 8)

        out = ffb.unpack_focus_map_bin(payload, w, h)
        self.assertEqual(out["block_px"], b_px)
        self.assertEqual(out["gw"], gw)
        self.assertEqual(out["gh"], gh)

        defocus = out["defocus"].reshape(-1)
        in_focus = out["in_focus"].reshape(-1)
        delta = out["delta"].reshape(-1)
        conf = out["confidence"].reshape(-1)
        flags = out["flags"].reshape(-1)
        valid = out["valid"].reshape(-1)

        self.assertEqual(out["defocus"].shape, (gh, gw))
        self.assertEqual(out["in_focus"].shape, (gh, gw))
        self.assertEqual(out["delta"].shape, (gh, gw))
        self.assertEqual(out["confidence"].shape, (gh, gw))
        self.assertEqual(out["flags"].shape, (gh, gw))
        self.assertEqual(out["valid"].shape, (gh, gw))

        tol_u16 = 1.0 / 65535.0
        tol_i16 = 1.0 / 32767.0
        for idx, (exp_d, exp_dl, exp_c, exp_f) in ((0, blocks[0]), (1, blocks[1]), (2, blocks[2]), (3, blocks[3]), (4, blocks[4])):
            self.assertTrue(bool(valid[idx]))
            self.assertAlmostEqual(float(defocus[idx]), exp_d, delta=tol_u16)
            self.assertAlmostEqual(float(in_focus[idx]), 1.0 - exp_d, delta=tol_u16)
            self.assertAlmostEqual(float(delta[idx]), exp_dl, delta=tol_i16)
            self.assertAlmostEqual(float(conf[idx]), exp_c, delta=tol_u16)
            self.assertEqual(int(flags[idx]), exp_f)

        # Negative control check: invalid blocks MUST NOT leak non-zero in_focus or confidence!
        for bad_idx in (5, 6):
            self.assertFalse(bool(valid[bad_idx]))
            self.assertEqual(float(in_focus[bad_idx]), 0.0, "Invalid block leaked non-zero in_focus!")
            self.assertEqual(float(conf[bad_idx]), 0.0, "Invalid block leaked non-zero confidence!")

        # Contrast against valid sibling with identical packed (defocus=0.75, conf=0.90).
        self.assertGreater(float(in_focus[4]), 0.20)
        self.assertGreater(float(conf[4]), 0.85)

    def test_grid_sizes_for_real_resolutions(self) -> None:
        cases = [
            (1920, 1080, 16, 120, 68),
            (3840, 2160, 32, 120, 68),
            (1920, 800, 16, 120, 50),
            (1280, 720, 8, 160, 90),
            (2048, 858, 16, 128, 54),
        ]
        for w, h, exp_b, exp_gw, exp_gh in cases:
            payload = _pack_focus_map_blocks([(0.2, 0.0, 0.8, FM_FLAG_VALID)] * (exp_gw * exp_gh))
            out = ffb.unpack_focus_map_bin(payload, w, h)
            self.assertEqual((out["block_px"], out["gw"], out["gh"]), (exp_b, exp_gw, exp_gh))

    def test_focus_map_rejects_corrupt_lengths_and_wrong_dimensions(self) -> None:
        w, h = 128, 64  # B=8 -> 16x8 = 128 blocks = 1024 bytes
        good = _pack_focus_map_blocks([(0.1, 0.0, 0.9, FM_FLAG_VALID)] * 128)
        with self.assertRaises(ValueError):
            ffb.unpack_focus_map_bin(b"", w, h)
        with self.assertRaises(ValueError):
            ffb.unpack_focus_map_bin(good[:-1], w, h)
        with self.assertRaises(ValueError):
            ffb.unpack_focus_map_bin(good + b"\x00", w, h)
        with self.assertRaises(ValueError):
            ffb.unpack_focus_map_bin(good + b"\x00" * 8, w, h)
        with self.assertRaises(ValueError):
            ffb.unpack_focus_map_bin(good, 1920, 1080)
        # Corrupt delta == -32768 and unknown flag bit 0x0200.
        dl_min = struct.pack("<HhHH", 1000, -32768, 5000, FM_FLAG_VALID) + good[8:]
        with self.assertRaises(ValueError, msg="FocusMap must reject int16 delta == -32768"):
            ffb.unpack_focus_map_bin(dl_min, w, h)
        bad_flag = struct.pack("<HhHH", 1000, 0, 5000, FM_FLAG_VALID | 0x0200) + good[8:]
        with self.assertRaises(ValueError, msg="FocusMap must reject unknown flag bit 0x0200"):
            ffb.unpack_focus_map_bin(bad_flag, w, h)


# ---------------------------------------------------------------------------
# 6. FaceMask Binary Contract & Negative Controls
# ---------------------------------------------------------------------------
class FaceMaskBinaryContractTests(unittest.TestCase):
    def test_zero_two_and_max_32_faces_exact_roundtrip(self) -> None:
        w, h = 2048, 858  # cw=128, ch=54, sw=512, sh=215
        cw, ch, sw, sh = 128, 54, 512, 215

        # 0 faces, detector ran
        p0 = _pack_face_mask(w, h, [], flags=FACE_FLAG_DETECTOR_RAN)
        u0 = ffb.unpack_face_mask_bin(p0, w, h)
        self.assertEqual(u0["magic"], 0x45434146)
        self.assertEqual(u0["version"], 1)
        self.assertEqual(u0["cell_px"], 16)
        self.assertEqual(u0["soft_px"], 4)
        self.assertTrue(u0["detector_ran"])
        self.assertTrue(u0["soft_mask_present"])
        self.assertFalse(u0["truncated"])
        self.assertEqual((u0["cw"], u0["ch"], u0["sw"], u0["sh"]), (cw, ch, sw, sh))
        self.assertEqual(len(u0["boxes"]), 0)
        self.assertEqual(u0["cells"].shape, (ch, cw))
        self.assertEqual(u0["soft"].shape, (sh, sw))
        self.assertEqual(int(u0["cells"].max()), 0)
        self.assertEqual(int(u0["soft"].max()), 0)

        # 2 faces with exact float32 box round-trip + planted cells/soft bytes
        cells = np.zeros((ch, cw), dtype=np.uint8)
        cells[5, 7] = 213
        soft = np.zeros((sh, sw), dtype=np.uint8)
        soft[20, 28] = 187
        boxes2 = [
            (100.25, 40.5, 220.75, 190.125, 0.96875),
            (512.0, 200.0, 640.5, 360.25, 0.525),
        ]
        p2 = _pack_face_mask(w, h, boxes2, flags=FACE_FLAG_DETECTOR_RAN, cells=cells, soft=soft)
        u2 = ffb.unpack_face_mask_bin(p2, w, h)
        self.assertEqual(len(u2["boxes"]), 2)
        for got, exp in zip(u2["boxes"], boxes2):
            if isinstance(got, dict):
                vals = (got["x0"], got["y0"], got["x1"], got["y1"], got["score"])
            else:
                vals = tuple(got)
            for a, b in zip(vals, exp):
                self.assertAlmostEqual(float(a), float(b), places=6)
        self.assertTrue(np.array_equal(u2["cells"], cells))
        self.assertTrue(np.array_equal(u2["soft"], soft))

        # 33 faces input -> capped to 32 + kTruncated flag set
        boxes33 = [(float(i * 10), 10.0, float(i * 10 + 30), 50.0, 0.9 - i * 0.01) for i in range(33)]
        p32 = _pack_face_mask(w, h, boxes33, flags=FACE_FLAG_DETECTOR_RAN)
        u32 = ffb.unpack_face_mask_bin(p32, w, h)
        self.assertTrue(u32["truncated"])
        self.assertEqual(len(u32["boxes"]), 32)
        first = u32["boxes"][0]
        last = u32["boxes"][31]
        self.assertAlmostEqual(float(first["x0"] if isinstance(first, dict) else first[0]), 0.0, places=5)
        self.assertAlmostEqual(float(last["x0"] if isinstance(last, dict) else last[0]), 310.0, places=5)

        # Odd dimensions ceil rounding check: 333x199 -> cw=21, ch=13, sw=84, sh=50
        p_odd = _pack_face_mask(333, 199, [], flags=FACE_FLAG_DETECTOR_RAN)
        u_odd = ffb.unpack_face_mask_bin(p_odd, 333, 199)
        self.assertEqual((u_odd["cw"], u_odd["ch"], u_odd["sw"], u_odd["sh"]), (21, 13, 84, 50))

    def test_face_mask_rejects_bad_magic_version_grid_count_size_and_nan(self) -> None:
        w, h = 192, 128
        good = _pack_face_mask(w, h, [(10.0, 10.0, 50.0, 60.0, 0.8)])

        bad_cases = [
            ("bad_magic", _pack_face_mask(w, h, [], magic=0x45434147)),
            ("bad_version_2", _pack_face_mask(w, h, [], version=2)),
            ("bad_version_0", _pack_face_mask(w, h, [], version=0)),
            ("bad_cell_px_8", _pack_face_mask(w, h, [], cell_px=8)),
            ("bad_cell_px_32", _pack_face_mask(w, h, [], cell_px=32)),
            ("bad_soft_px_2", _pack_face_mask(w, h, [], soft_px=2)),
            ("bad_unknown_flag_0x08", _pack_face_mask(w, h, [], flags=FACE_FLAG_DETECTOR_RAN | 0x08)),
            ("bad_cw", _pack_face_mask(w, h, [], cw_override=((w + 15) >> 4) + 1)),
            ("bad_ch", _pack_face_mask(w, h, [], ch_override=((h + 15) >> 4) - 1)),
            ("face_count_33", _pack_face_mask(w, h, [], face_count_override=33)),
            ("truncated_1b", good[:-1]),
            ("oversized_1b", good + b"\x00"),
            ("nan_box_x0", _pack_face_mask(w, h, [(float("nan"), 10.0, 50.0, 60.0, 0.8)])),
            ("inf_box_score", _pack_face_mask(w, h, [(10.0, 10.0, 50.0, 60.0, float("inf"))])),
            ("zero_width_box", _pack_face_mask(w, h, [(20.0, 10.0, 20.0, 60.0, 0.8)])),
            ("inverted_box_x", _pack_face_mask(w, h, [(50.0, 10.0, 20.0, 60.0, 0.8)])),
            ("score_gt_1", _pack_face_mask(w, h, [(10.0, 10.0, 50.0, 60.0, 1.01)])),
            ("reserved_nonzero", good[:15] + b"\x01" + good[16:]),
            ("empty", b""),
        ]
        for label, payload in bad_cases:
            with self.subTest(case=label):
                with self.assertRaises(ValueError, msg=f"FaceMask decoder accepted invalid payload: {label}"):
                    ffb.unpack_face_mask_bin(payload, w, h)
        # Dimensions below FaceMask::Grid::Valid() minimum (< 32).
        tiny = _pack_face_mask(16, 16, [])
        with self.assertRaises(ValueError, msg="FaceMask decoder accepted width/height < 32"):
            ffb.unpack_face_mask_bin(tiny, 16, 16)


# ---------------------------------------------------------------------------
# 7. Exact Bit-Depth & Native Reader Law Tests
# ---------------------------------------------------------------------------
class BitDepthAndNativeReaderTests(unittest.TestCase):
    def test_synthetic_8bit_and_10bit_exact_scaling_with_negative_control(self) -> None:
        w, h = 64, 48
        with tempfile.TemporaryDirectory() as td:
            # 8-bit limited-range synthetic file (16, 128, 235)
            y8 = np.full((h, w), 128, dtype=np.uint8)
            y8[:16, :] = 16
            y8[32:, :] = 235
            u8 = np.full((h // 2, w // 2), 16, dtype=np.uint8)
            v8 = np.full((h // 2, w // 2), 240, dtype=np.uint8)
            p8 = Path(td) / "s8.yuv"
            _write_raw_yuv420(p8, [y8], [u8], [v8], bits=8)
            place8 = {
                "id": "s8",
                "path": str(p8),
                "width": w,
                "height": h,
                "bits": 8,
                "hdr": False,
                "is_y4m": False,
                "y4m_header_bytes": 0,
                "n_frames": 1,
            }

            Y10, UV10 = ffb.read_native_yuv420_frame(place8, 0)
            U10, V10 = _normalize_uv10(UV10, h, w)
            self.assertEqual(Y10.shape, (h, w))
            self.assertTrue(np.all(Y10[:16, :] == 64.0), "8-bit 16 must map to exact 64.0")
            self.assertTrue(np.all(Y10[16:32, :] == 512.0), "8-bit 128 must map to exact 512.0")
            self.assertTrue(np.all(Y10[32:, :] == 940.0), "8-bit 235 must map to exact 940.0")
            self.assertTrue(np.all(U10 == 64.0))
            self.assertTrue(np.all(V10 == 960.0))

            # Same-input negative control: wrong 1023/255 scaling deviates by > 2.5 codes at white!
            wrong_white = 235.0 * (1023.0 / 255.0)
            self.assertGreater(abs(wrong_white - 940.0), 2.5)
            self.assertGreater(abs(wrong_white - float(Y10[40, 10])), 2.5)

            # 10-bit synthetic file (including BTB=0/40 and WTW=980/1023 kept untouched)
            y10_f0 = np.full((h, w), 512, dtype=np.uint16)
            y10_f2 = np.array(
                np.broadcast_to(np.array([0, 40, 64, 512, 940, 980, 1023, 257], dtype=np.uint16)[None, :], (h, 8)),
                dtype=np.uint16,
            )
            y10_f2 = np.tile(y10_f2, (1, w // 8))
            uv10_a = np.full((h // 2, w // 2), 64, dtype=np.uint16)
            uv10_b = np.full((h // 2, w // 2), 960, dtype=np.uint16)
            p10 = Path(td) / "s10.yuv"
            _write_raw_yuv420(p10, [y10_f0, y10_f0, y10_f2], [uv10_a] * 3, [uv10_b] * 3, bits=10)
            place10 = {
                "id": "s10",
                "path": str(p10),
                "width": w,
                "height": h,
                "bits": 10,
                "hdr": False,
                "is_y4m": False,
                "y4m_header_bytes": 0,
                "n_frames": 3,
            }

            rY, rUV = ffb.read_native_yuv420_frame(place10, 2)
            rU, rV = _normalize_uv10(rUV, h, w)
            self.assertTrue(np.array_equal(rY, y10_f2.astype(rY.dtype)))
            self.assertTrue(np.all(rU == 64.0))
            self.assertTrue(np.all(rV == 960.0))

            # Synthetic 8-bit Y4M file with distinct frame 0 vs frame 1
            y4m_f0 = np.full((h, w), 16, dtype=np.uint8)
            y4m_f1 = np.full((h, w), 235, dtype=np.uint8)
            py4m = Path(td) / "s.y4m"
            hdr_len = _write_y4m_8bit(py4m, [y4m_f0, y4m_f1], [u8, u8], [v8, v8])
            place_y4m = {
                "id": "sy4m",
                "path": str(py4m),
                "width": w,
                "height": h,
                "bits": 8,
                "hdr": False,
                "is_y4m": True,
                "y4m_header_bytes": hdr_len,
                "n_frames": 2,
            }
            mY, mUV = ffb.read_native_yuv420_frame(place_y4m, 1)
            mU, mV = _normalize_uv10(mUV, h, w)
            self.assertTrue(np.all(mY == 940.0), "Y4M reader must seek past header + FRAME\\n and apply exact *4")
            self.assertTrue(np.all(mU == 64.0))
            self.assertTrue(np.all(mV == 960.0))

    def test_y4m_corrupt_header_and_frame_marker_raise_value_error(self) -> None:
        w, h = 64, 48
        with tempfile.TemporaryDirectory() as td:
            f0 = np.full((h, w), 16, dtype=np.uint8)
            f1 = np.full((h, w), 235, dtype=np.uint8)
            u = np.full((h // 2, w // 2), 128, dtype=np.uint8)
            v = np.full((h // 2, w // 2), 128, dtype=np.uint8)
            py4m = Path(td) / "corrupt.y4m"
            hdr_len = _write_y4m_8bit(py4m, [f0, f1], [u, u], [v, v])

            # Negative control 1: off-by-one y4m_header_bytes must raise ValueError.
            bad_hdr_place = {
                "id": "bad_hdr",
                "path": str(py4m),
                "width": w,
                "height": h,
                "bits": 8,
                "hdr": False,
                "is_y4m": True,
                "y4m_header_bytes": hdr_len + 1,
                "n_frames": 2,
            }
            with self.assertRaises(ValueError, msg="Wrong y4m_header_bytes must raise ValueError"):
                ffb.read_native_yuv420_frame(bad_hdr_place, 0)

            # Negative control 2: corrupted b"FRAME\n" marker on frame 1 must raise ValueError.
            good_place = dict(bad_hdr_place, y4m_header_bytes=hdr_len)
            f0_y, _ = ffb.read_native_yuv420_frame(good_place, 0)
            self.assertTrue(np.all(f0_y == 64.0))
            raw = bytearray(py4m.read_bytes())
            frame1_tag_off = hdr_len + (w * h * 3 // 2 + 6)
            self.assertEqual(bytes(raw[frame1_tag_off : frame1_tag_off + 6]), b"FRAME\n")
            raw[frame1_tag_off : frame1_tag_off + 6] = b"BAD!!x"
            py4m.write_bytes(bytes(raw))
            with self.assertRaises(ValueError, msg="Corrupt Y4M FRAME marker must raise ValueError"):
                ffb.read_native_yuv420_frame(good_place, 1)

    def test_real_frames_b21_o04_and_jockey_gt_4gib(self) -> None:
        places, _ = _manifest_places_map(_load_manifest())
        for pid, idx, expect_mult4 in [("B21", 4, True), ("O04", 8, False), ("Jockey_247", 247, False)]:
            p = places[pid]
            w, h = _place_wh(p)
            Y10, UV10 = ffb.read_native_yuv420_frame(p, idx)
            U10, V10 = _normalize_uv10(UV10, h, w)
            self.assertEqual(Y10.shape, (h, w), f"Bad Y10 shape for {pid}")
            self.assertTrue(np.all(np.isfinite(Y10)) and np.all(np.isfinite(U10)) and np.all(np.isfinite(V10)))
            self.assertGreaterEqual(float(Y10.min()), 0.0)
            self.assertLessEqual(float(Y10.max()), 1023.0)
            self.assertGreater(float(np.std(Y10)), 5.0, f"Real frame {pid}[{idx}] unexpectedly flat!")
            if expect_mult4:
                self.assertTrue(np.all((Y10 % 4.0) == 0.0), f"8-bit {pid} Y10 samples must be exact multiples of 4")
                self.assertTrue(np.all((U10 % 4.0) == 0.0), f"8-bit {pid} U10 samples must be exact multiples of 4")
                self.assertTrue(np.all((V10 % 4.0) == 0.0), f"8-bit {pid} V10 samples must be exact multiples of 4")

    def test_yuv10_to_bgr8_sdr_and_hdr_monotonic_brightening(self) -> None:
        codes = np.array([64, 150, 250, 400, 600, 940], dtype=np.float32)
        Y = np.repeat(codes[None, :], 16, axis=0)
        Y = np.repeat(Y, 8, axis=1)  # (16, 48)
        UV = np.full((2, 8, 24), 512.0, dtype=np.float32)

        sdr = ffb.yuv10_to_bgr8(Y, UV, hdr=False)
        hdr = ffb.yuv10_to_bgr8(Y, UV, hdr=True)

        for img, name in ((sdr, "sdr"), (hdr, "hdr")):
            self.assertEqual(img.shape, (16, 48, 3), f"Bad {name} shape")
            self.assertEqual(img.dtype, np.uint8, f"Bad {name} dtype")

        # Sample center pixel of each vertical stripe along row 8.
        sdr_l = [int(sdr[8, i * 8 + 4, 1]) for i in range(len(codes))]
        hdr_l = [int(hdr[8, i * 8 + 4, 1]) for i in range(len(codes))]

        self.assertLessEqual(sdr_l[0], 5)
        self.assertGreaterEqual(sdr_l[-1], 248)
        for a, b in zip(sdr_l, sdr_l[1:]):
            self.assertLessEqual(a, b, f"SDR ramp not monotonic: {sdr_l}")
        for a, b in zip(hdr_l, hdr_l[1:]):
            self.assertLessEqual(a, b, f"HDR ramp not monotonic: {hdr_l}")
        # HDR viewing brightening must lift dark PQ code 250 relative to raw SDR.
        self.assertGreater(
            hdr_l[2],
            sdr_l[2],
            f"HDR viewing conversion did not brighten dark PQ code 250 (hdr={hdr_l[2]}, sdr={sdr_l[2]})",
        )


# ---------------------------------------------------------------------------
# 8. Side-by-Side Sheet Renderer Synthetic Verification
# ---------------------------------------------------------------------------
def _load_sheet_module():
    import focus_face_sheet as ffs  # type: ignore
    return ffs


def _find_metrics_value(obj: Any, candidate_keys: Sequence[str]) -> Optional[float]:
    if isinstance(obj, dict):
        for k in candidate_keys:
            if k in obj and isinstance(obj[k], (int, float)):
                return float(obj[k])
        for v in obj.values():
            found = _find_metrics_value(v, candidate_keys)
            if found is not None:
                return found
    elif isinstance(obj, list):
        for item in obj:
            found = _find_metrics_value(item, candidate_keys)
            if found is not None:
                return found
    return None


def _run_sheet_renderer(
    ffs_mod: Any,
    place: Dict[str, Any],
    stored_idx: int,
    focus_bin_path: Path,
    face_bin_path: Path,
    out_png: Path,
    out_json: Path,
) -> Dict[str, Any]:
    """Invoke focus_face_sheet.build_sheets_and_metrics directly on a temp manifest & product .bin tree."""
    fn = getattr(ffs_mod, "build_sheets_and_metrics", None)
    if not callable(fn):
        available = [n for n, v in vars(ffs_mod).items() if callable(v) and not n.startswith("_")]
        raise AssertionError(
            f"focus_face_sheet.py missing build_sheets_and_metrics entrypoint; available callables: {available}"
        )

    pid = str(place["id"])
    base_dir = out_png.parent / f"_sheet_run_{out_png.stem}"
    fm_dir = base_dir / "focus_maps" / pid
    fc_dir = base_dir / "face_masks" / pid
    fm_dir.mkdir(parents=True, exist_ok=True)
    fc_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(focus_bin_path, fm_dir / f"frame_{stored_idx:04d}.bin")
    shutil.copy2(face_bin_path, fc_dir / f"frame_{stored_idx:04d}.bin")

    manifest = {
        "schema_version": 1,
        "sheet_places": [pid],
        "sheet_notes": {pid: "synthetic verification"},
        "places": [
            {
                "id": pid,
                "group": "synthetic",
                "path": str(place["path"]),
                "width": int(place["width"]),
                "height": int(place["height"]),
                "bits": int(place["bits"]),
                "hdr": bool(place.get("hdr", False)),
                "is_y4m": bool(place.get("is_y4m", False)),
                "y4m_header_bytes": int(place.get("y4m_header_bytes", 0)),
                "n_frames": int(place.get("n_frames", 1)),
                "sheet_frame_idx": int(stored_idx),
            }
        ],
    }
    manifest_path = base_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    detail_png = out_png.with_name(out_png.stem + "_detail.png")

    fn(
        manifest_path=str(manifest_path),
        base_dir=str(base_dir),
        out_png=str(out_png),
        out_detail_png=str(detail_png),
        out_metrics=str(out_json),
    )
    return json.loads(out_json.read_text(encoding="utf-8"))


class SheetRendererSyntheticTests(unittest.TestCase):
    def test_sheet_renders_planted_sharp_vs_soft_and_flips_on_inverted_negative_control(self) -> None:
        self.assertTrue(SHEET_PY.is_file(), f"Missing sheet renderer: {SHEET_PY}")
        ffs_mod = _load_sheet_module()

        w, h = 320, 192  # B=8 -> gw=40, gh=24
        b_px = _ref_block_size_for(h)
        gw, gh = w // b_px, h // b_px
        self.assertEqual((b_px, gw, gh), (8, 40, 24))

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            # Synthetic YUV: left half textured brightness 600/700, right half flat 350.
            y = np.full((h, w), 350, dtype=np.uint16)
            y[:, : w // 2] = 620
            y[:, : w // 2 : 8] = 740
            u = np.full((h // 2, w // 2), 512, dtype=np.uint16)
            v = np.full((h // 2, w // 2), 512, dtype=np.uint16)
            yuv_path = td_p / "syn.yuv"
            _write_raw_yuv420(yuv_path, [y], [u], [v], bits=10)
            place = {
                "id": "SYN",
                "path": str(yuv_path),
                "width": w,
                "height": h,
                "bits": 10,
                "hdr": False,
                "is_y4m": False,
                "y4m_header_bytes": 0,
                "n_frames": 1,
            }

            # Face box strictly inside top-left sharp quadrant: [32, 16, 128, 80]
            face_box = (32.0, 16.0, 128.0, 80.0, 0.92)
            cw, ch = (w + 15) >> 4, (h + 15) >> 4
            sw, sh = (w + 3) >> 2, (h + 3) >> 2
            cells = np.zeros((ch, cw), dtype=np.uint8)
            cells[1:5, 2:8] = 235
            soft = np.zeros((sh, sw), dtype=np.uint8)
            soft[4:20, 8:32] = 235
            face_bin = td_p / "syn_face.bin"
            face_bin.write_bytes(_pack_face_mask(w, h, [face_box], flags=FACE_FLAG_DETECTOR_RAN, cells=cells, soft=soft))

            def make_focus(inverted: bool, out_path: Path) -> None:
                blocks: List[Tuple[float, float, float, int]] = []
                for by in range(gh):
                    for bx in range(gw):
                        is_left = bx < (gw // 2)
                        is_top = by < (gh // 2)
                        sharp = (not is_left) if inverted else is_left
                        in_foc = 0.95 if sharp else 0.10
                        conf = 0.90 if is_top else 0.15
                        blocks.append((1.0 - in_foc, 0.0, conf, FM_FLAG_VALID))
                out_path.write_bytes(_pack_focus_map_blocks(blocks))

            foc_normal = td_p / "syn_focus_normal.bin"
            foc_invert = td_p / "syn_focus_invert.bin"
            make_focus(False, foc_normal)
            make_focus(True, foc_invert)

            png_norm = td_p / "sheet_normal.png"
            json_norm = td_p / "sheet_normal.json"
            metrics_norm = _run_sheet_renderer(ffs_mod, place, 0, foc_normal, face_bin, png_norm, json_norm)

            png_inv = td_p / "sheet_invert.png"
            json_inv = td_p / "sheet_invert.json"
            metrics_inv = _run_sheet_renderer(ffs_mod, place, 0, foc_invert, face_bin, png_inv, json_inv)

            self.assertTrue(png_norm.is_file(), "Renderer did not write output PNG")
            self.assertTrue(json_norm.is_file(), "Renderer did not write output metrics JSON")
            detail_norm = png_norm.with_name(png_norm.stem + "_detail.png")
            self.assertTrue(detail_norm.is_file(), "Renderer did not write detail PNG")
            img_norm = cv2.imread(str(png_norm), cv2.IMREAD_COLOR)
            img_inv = cv2.imread(str(png_inv), cv2.IMREAD_COLOR)
            img_detail = cv2.imread(str(detail_norm), cv2.IMREAD_COLOR)
            self.assertIsNotNone(img_norm, "Rendered PNG failed cv2.imread decode")
            self.assertIsNotNone(img_inv, "Inverted control PNG failed cv2.imread decode")
            self.assertIsNotNone(img_detail, "Detail PNG failed cv2.imread decode")
            self.assertGreater(img_norm.shape[0], 100, "Rendered PNG height unexpectedly tiny")
            self.assertGreater(img_norm.shape[1], 300, "Rendered PNG width unexpectedly tiny")
            self.assertLessEqual(metrics_norm["sheet_shape"][1], 1800, "sheet_shape width exceeds 1800 px cap")
            self.assertLessEqual(img_norm.shape[1], 1800, "Rendered PNG width exceeds 1800 px cap")

            # Visual contrast proof: normal vs inverted sheet images MUST differ substantially!
            mean_abs_diff = float(np.mean(np.abs(img_norm.astype(np.float32) - img_inv.astype(np.float32))))
            self.assertGreater(
                mean_abs_diff,
                2.0,
                f"Rendered sheet did not visibly reflect inverted focus map (MAD={mean_abs_diff:.3f})",
            )

            # Metrics contract checks (exact keys emitted by focus_face_sheet.py).
            syn_norm_fm = metrics_norm["places"]["SYN"]["focus_map"]
            syn_inv_fm = metrics_inv["places"]["SYN"]["focus_map"]
            spread = syn_norm_fm["confident_spatial_contrast_p90_minus_p10"]
            self.assertIsNotNone(spread, f"Metrics JSON missing p90 - p10 focus spread: {syn_norm_fm}")
            self.assertGreater(spread, 0.7, f"Expected p90 - p10 > 0.7 on planted bimodal map, got {spread}")

            roi_norm = syn_norm_fm["face_roi_focus_stats"]
            roi_inv = syn_inv_fm["face_roi_focus_stats"]
            in_norm = roi_norm["mean_in_focus_inside_face"]
            out_norm = roi_norm["mean_in_focus_outside_face"]
            in_inv = roi_inv["mean_in_focus_inside_face"]
            out_inv = roi_inv["mean_in_focus_outside_face"]
            self.assertIsNotNone(in_norm, f"Metrics JSON missing mean_in_focus_inside_face: {roi_norm}")
            self.assertIsNotNone(out_norm, f"Metrics JSON missing mean_in_focus_outside_face: {roi_norm}")
            self.assertIsNotNone(in_inv, f"Inverted metrics JSON missing mean_in_focus_inside_face: {roi_inv}")
            self.assertIsNotNone(out_inv, f"Inverted metrics JSON missing mean_in_focus_outside_face: {roi_inv}")

            self.assertGreater(in_norm, 0.85, f"Planted sharp face should read > 0.85, got {in_norm}")
            self.assertLess(in_inv, 0.25, f"Inverted blurred face should read < 0.25, got {in_inv}")
            diff_norm = in_norm - out_norm
            diff_inv = in_inv - out_inv
            self.assertGreater(diff_norm, 0.3, f"Expected inside - outside > +0.3, got {diff_norm}")
            self.assertLess(diff_inv, -0.3, f"Negative control expected inside - outside < -0.3, got {diff_inv}")

    def test_crop_grid_view_partial_edge_block_alignment(self) -> None:
        """HIGH-1 pin: on non-multiple-of-B frames, pixel y MUST map to floor(y / B), NOT floor(y * gh / full_h)."""
        ffs_mod = _load_sheet_module()
        full_w, full_h = 256, 270  # B=8 -> gh=ceil(270/8)=34, bottom block is 6 px tall (264..269)
        b_px = _ref_block_size_for(full_h)
        gw = (full_w + b_px - 1) // b_px
        gh = (full_h + b_px - 1) // b_px
        self.assertEqual((b_px, gw, gh), (8, 32, 34))

        # Encode exact row index into red channel so misalignment shows immediately.
        grid_img = np.zeros((gh, gw, 3), dtype=np.uint8)
        for by in range(gh):
            grid_img[by, :, 2] = by

        crop = (0, 260, 128, 10)  # rows 260..269 -> block 32 (260..263), block 33 (264..269)
        panel_w, panel_h = 128, 10
        out = ffs_mod._crop_grid_view(grid_img, full_w, full_h, crop, panel_w, panel_h, b_px)
        got_rows = [int(out[r, 0, 2]) for r in range(panel_h)]
        # Exact pixel centers 260.5..269.5 divided by B=8:
        expected_rows = [min(gh - 1, int(math.floor((260 + 0.5 + r) / b_px))) for r in range(panel_h)]
        naive_rows = [min(gh - 1, int(math.floor((260 + 0.5 + r) * (gh / float(full_h))))) for r in range(panel_h)]
        # Negative control: naive scaling genuinely diverges on row y=263 (maps to 33 instead of 32)!
        self.assertNotEqual(naive_rows, expected_rows, "Negative control must diverge on partial edge row")
        self.assertEqual(
            got_rows,
            expected_rows,
            f"_crop_grid_view misaligned partial edge block rows: got={got_rows}, expected={expected_rows}, naive={naive_rows}",
        )

        # Also verify cell_px=4 (quarter-res soft mask grid) on partial edge height 270 -> sh=68 (bottom cell 2 px tall).
        sh = (full_h + 3) // 4
        sw = (full_w + 3) // 4
        soft_grid = np.zeros((sh, sw, 3), dtype=np.uint8)
        for sy in range(sh):
            soft_grid[sy, :, 1] = sy
        soft_crop = (0, 264, 64, 6)  # rows 264..269 -> cell 66 (264..267), cell 67 (268..269)
        soft_out = ffs_mod._crop_grid_view(soft_grid, full_w, full_h, soft_crop, 64, 6, 4)
        got_soft_rows = [int(soft_out[r, 0, 1]) for r in range(6)]
        exp_soft_rows = [min(sh - 1, int(math.floor((264 + 0.5 + r) / 4.0))) for r in range(6)]
        self.assertEqual(got_soft_rows, exp_soft_rows, f"_crop_grid_view(cell_px=4) misaligned: {got_soft_rows} vs {exp_soft_rows}")

        # Also verify B=32 (4K 3840x2160 -> gw=120, gh=68, bottom block 16 px tall) on ReadySetGo crop + bottom edge.
        fw4k, fh4k, b4k = 3840, 2160, 32
        gw4k, gh4k = (fw4k + b4k - 1) // b4k, (fh4k + b4k - 1) // b4k
        self.assertEqual((gw4k, gh4k), (120, 68))
        grid4k = np.zeros((gh4k, gw4k, 3), dtype=np.uint8)
        for by in range(gh4k):
            for bx in range(gw4k):
                grid4k[by, bx, 0] = bx
                grid4k[by, bx, 2] = by
        out4k = ffs_mod._crop_grid_view(grid4k, fw4k, fh4k, (0, 400, 1920, 1088), 436, 247, b4k)
        px4k = 0.0 + (np.arange(436, dtype=np.float64) + 0.5) * (1920.0 / 436.0)
        py4k = 400.0 + (np.arange(247, dtype=np.float64) + 0.5) * (1088.0 / 247.0)
        self.assertTrue(np.array_equal(out4k[:, 0, 2], np.clip(np.floor(py4k / 32.0).astype(np.int64), 0, gh4k - 1)))
        self.assertTrue(np.array_equal(out4k[0, :, 0], np.clip(np.floor(px4k / 32.0).astype(np.int64), 0, gw4k - 1)))
        # Bottom partial edge row y=2143 maps to block 66 (NOT 67).
        out4k_bot = ffs_mod._crop_grid_view(grid4k, fw4k, fh4k, (0, 2128, 320, 32), 320, 32, b4k)
        self.assertEqual(int(out4k_bot[2143 - 2128, 0, 2]), 66)
        self.assertEqual(int(out4k_bot[2144 - 2128, 0, 2]), 67)

        # Horizontal partial edge: 260x128 with B=16 -> gw=17 (right block 4 px wide: cols 256..259).
        hw_w, hw_h, hw_b = 260, 128, 16
        hw_gw, hw_gh = (hw_w + hw_b - 1) // hw_b, (hw_h + hw_b - 1) // hw_b
        self.assertEqual((hw_gw, hw_gh), (17, 8))
        grid_h = np.zeros((hw_gh, hw_gw, 3), dtype=np.uint8)
        for bx in range(hw_gw):
            grid_h[:, bx, 0] = bx
        out_h = ffs_mod._crop_grid_view(grid_h, hw_w, hw_h, (252, 0, 8, 32), 8, 32, hw_b)
        got_cols = [int(out_h[0, c, 0]) for c in range(8)]
        exp_cols = [min(hw_gw - 1, int(math.floor((252 + 0.5 + c) / hw_b))) for c in range(8)]
        naive_cols = [min(hw_gw - 1, int(math.floor((252 + 0.5 + c) * (hw_gw / float(hw_w))))) for c in range(8)]
        self.assertNotEqual(naive_cols, exp_cols, "Horizontal negative control must diverge on partial edge col")
        self.assertEqual(got_cols, exp_cols, f"Horizontal partial edge misaligned: {got_cols} vs {exp_cols}")

    def test_no_pycache_left_under_tests_dir(self) -> None:
        tests_dir = Path(__file__).resolve().parent
        proc = subprocess.run(
            ["git", "ls-files", "--", "."],
            cwd=str(tests_dir),
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode == 0:
            tracked = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
            bad_tracked = [p for p in tracked if "__pycache__" in Path(p).parts or p.endswith(".pyc")]
            self.assertEqual(bad_tracked, [], f"Found tracked __pycache__/.pyc files: {bad_tracked}")
        else:
            # Non-git fallback: check filesystem directly (run with PYTHONDONTWRITEBYTECODE=1 or -B).
            caches = list(tests_dir.rglob("__pycache__"))
            pycs = list(tests_dir.rglob("*.pyc"))
            self.assertEqual(caches, [], f"Found forbidden __pycache__ directories: {caches}")
            self.assertEqual(pycs, [], f"Found forbidden .pyc files: {pycs}")


# ---------------------------------------------------------------------------
# 9. focus_face_dump.py Unit Tests (_frame_complete, warm-up scheduling, _select_place_frames)
# ---------------------------------------------------------------------------
class FocusFaceDumpUnitTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        import focus_face_dump as ffd  # type: ignore
        cls.ffd = ffd

    def _seed_complete_frame(
        self,
        base_dir: Path,
        place: Dict[str, Any],
        stored_idx: int,
        prev_idx: Optional[int],
        bridge_sig: str,
        model_sha: str,
    ) -> None:
        pid = place["id"]
        w, h = int(place["width"]), int(place["height"])
        block_px = ffb.focus_block_size_for(h)
        gw = (w + block_px - 1) // block_px
        gh = (h + block_px - 1) // block_px
        cw = (w + ffb.FACE_MASK_CELL_PX - 1) // ffb.FACE_MASK_CELL_PX
        ch = (h + ffb.FACE_MASK_CELL_PX - 1) // ffb.FACE_MASK_CELL_PX
        sw = (w + ffb.FACE_MASK_SOFT_PX - 1) // ffb.FACE_MASK_SOFT_PX
        sh = (h + ffb.FACE_MASK_SOFT_PX - 1) // ffb.FACE_MASK_SOFT_PX

        f_bin, f_npy, f_meta = self.ffd._focus_paths(str(base_dir), pid, stored_idx)
        m_bin, m_cells, m_soft, m_meta = self.ffd._face_paths(str(base_dir), pid, stored_idx)
        for p in (f_bin, f_npy, f_meta, m_bin, m_cells, m_soft, m_meta):
            Path(p).parent.mkdir(parents=True, exist_ok=True)
            Path(p).write_bytes(b"ok")
        Path(f_bin).write_bytes(b"\x00" * (gw * gh * ffb.FOCUS_MAP_BYTES_PER_BLOCK))
        Path(m_bin).write_bytes(b"\x00" * (ffb.FACE_MASK_FIXED_BYTES + cw * ch + sw * sh))
        byte_off = ffb.frame_byte_offset(place, stored_idx)
        step_gap = (int(stored_idx) - int(prev_idx)) if prev_idx is not None else None
        Path(f_meta).write_text(
            json.dumps(
                {
                    "product_commit": ffb.VPV_PRODUCT_COMMIT,
                    "unit_version": ffb.FOCUS_MAP_UNIT_VERSION,
                    "bridge_sig": bridge_sig,
                    "prev_stored_idx": prev_idx,
                    "frame_step_gap": step_gap,
                    "p2_p7_provided": False,
                    "no_motion_blocks": gw * gh,
                    "width": w,
                    "height": h,
                    "bits": int(place["bits"]),
                    "hdr": bool(place["hdr"]),
                    "byte_offset": byte_off,
                    "source_file": str(place["path"]),
                    "produced_by": "vpv_product_cpp",
                }
            ),
            encoding="utf-8",
        )
        Path(m_meta).write_text(
            json.dumps(
                {
                    "product_commit": ffb.VPV_PRODUCT_COMMIT,
                    "unit_version": ffb.FACE_MASK_UNIT_VERSION,
                    "bridge_sig": bridge_sig,
                    "model_sha256": model_sha,
                    "width": w,
                    "height": h,
                    "bits": int(place["bits"]),
                    "byte_offset": byte_off,
                    "source_file": str(place["path"]),
                    "produced_by": "vpv_product_cpp",
                }
            ),
            encoding="utf-8",
        )

    def test_frame_complete_invalidates_on_changed_byte_offset_or_bits(self) -> None:
        place = {
            "id": "P1",
            "path": r"D:\fake\p1.yuv",
            "width": 64,
            "height": 64,
            "bits": 10,
            "hdr": False,
            "is_y4m": False,
            "y4m_header_bytes": 0,
            "n_frames": 4,
            "dump_frames": [0, 1, 2, 3],
        }
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            self._seed_complete_frame(td_p, place, 1, 0, "sig123", "mod123")
            self.assertTrue(self.ffd._frame_complete(str(td_p), place, 1, 0, "sig123", "mod123"))

            # Changing manifest bits (10 -> 8) changes byte_offset AND bits -> MUST invalidate!
            place_bits_changed = dict(place, bits=8)
            self.assertFalse(
                self.ffd._frame_complete(str(td_p), place_bits_changed, 1, 0, "sig123", "mod123"),
                "_frame_complete failed to invalidate when manifest bits/byte_offset changed!",
            )
            # Changing manifest y4m_header_bytes shifts byte_offset while keeping bits=10 -> MUST invalidate!
            place_off_changed = dict(place, is_y4m=True, y4m_header_bytes=36)
            self.assertFalse(
                self.ffd._frame_complete(str(td_p), place_off_changed, 1, 0, "sig123", "mod123"),
                "_frame_complete failed to invalidate when manifest byte_offset changed!",
            )
            # Changing hdr flag -> MUST invalidate!
            place_hdr_changed = dict(place, hdr=True)
            self.assertFalse(
                self.ffd._frame_complete(str(td_p), place_hdr_changed, 1, 0, "sig123", "mod123"),
                "_frame_complete failed to invalidate when manifest hdr changed!",
            )
            # Changing frame_step_gap / prev_stored_idx -> MUST invalidate!
            self.assertFalse(
                self.ffd._frame_complete(str(td_p), place, 1, None, "sig123", "mod123"),
                "_frame_complete failed to invalidate when frame_step_gap/prev_stored_idx changed!",
            )
            # Truncated .bin size -> MUST invalidate!
            f_bin, _, _ = self.ffd._focus_paths(str(td_p), "P1", 1)
            Path(f_bin).write_bytes(b"\x00" * 10)
            self.assertFalse(
                self.ffd._frame_complete(str(td_p), place, 1, 0, "sig123", "mod123"),
                "_frame_complete failed to invalidate on truncated focus .bin!",
            )

    def test_select_place_frames_subsets(self) -> None:
        p_a = {"id": "A", "group": "owner_faces", "width": 64, "height": 64, "bits": 10, "hdr": False, "path": "a.yuv", "is_y4m": False, "y4m_header_bytes": 0, "n_frames": 5, "sheet_frame_idx": 3, "dump_frames": [1, 3, 4]}
        p_b = {"id": "B", "group": "stock_places", "width": 64, "height": 64, "bits": 8, "hdr": False, "path": "b.yuv", "is_y4m": False, "y4m_header_bytes": 0, "n_frames": 5, "sheet_frame_idx": 1, "dump_frames": [1, 2]}
        manifest = {"sheet_places": ["A"], "places": [p_a, p_b]}
        by_id = {"A": p_a, "B": p_b}

        sel_all = self.ffd._select_place_frames(manifest, by_id, "all")
        self.assertEqual([(p["id"], fr) for p, fr in sel_all], [("A", [1, 3, 4]), ("B", [1, 2])])

        sel_sheet = self.ffd._select_place_frames(manifest, by_id, "sheet")
        self.assertEqual([(p["id"], fr) for p, fr in sel_sheet], [("A", [1, 3])])

        sel_sheet_all = self.ffd._select_place_frames(manifest, by_id, "sheet", sheet_all_frames=True)
        self.assertEqual([(p["id"], fr) for p, fr in sel_sheet_all], [("A", [1, 3, 4])])

        sel_place = self.ffd._select_place_frames(manifest, by_id, "place:B")
        self.assertEqual([(p["id"], fr) for p, fr in sel_place], [("B", [1, 2])])

        with self.assertRaises(ValueError):
            self.ffd._select_place_frames(manifest, by_id, "place:NOPE")
        with self.assertRaises(ValueError):
            self.ffd._select_place_frames(manifest, by_id, "bogus")

    def test_warmup_row_scheduled_when_skipping_completed_predecessor(self) -> None:
        place = {
            "id": "W1",
            "group": "owner_faces",
            "path": r"D:\fake\w1.yuv",
            "width": 64,
            "height": 64,
            "bits": 10,
            "hdr": False,
            "is_y4m": False,
            "y4m_header_bytes": 0,
            "n_frames": 3,
            "sheet_frame_idx": 1,
            "dump_frames": [0, 1, 2],
        }
        manifest = {"sheet_places": ["W1"], "places": [place]}
        captured_plans: List[Any] = []

        def fake_worker(worker_id, exe, runtime_dir, model_path, model_sha256, bridge_sig, base_dir, assignments):
            captured_plans.extend(assignments)
            return {"worker_id": worker_id, "places": {}, "materialized_frames": 0, "focus_ms_total": 0.0, "face_ms_total": 0.0, "wall_s": 0.0}

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            manifest_path = td_p / "manifest.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            fake_model = td_p / "yunet.onnx"
            fake_model.write_bytes(b"fake-model")
            model_sha = self.ffd._sha256_file(str(fake_model))
            # Seed frame 0 as complete; leave frame 1 and 2 missing.
            self._seed_complete_frame(td_p, place, 0, None, "sig-test", model_sha)

            with (
                mock.patch.object(ffb, "ensure_focus_face_bridge_exe", return_value="fake.exe"),
                mock.patch.object(ffb, "bridge_source_signature", return_value="sig-test"),
                mock.patch.object(self.ffd, "_run_self_check", return_value=None),
                mock.patch.object(self.ffd, "_run_worker_batch", side_effect=fake_worker),
            ):
                self.ffd.dump_products(
                    subset="all",
                    workers=1,
                    skip_existing=True,
                    manifest_path=str(manifest_path),
                    out_dir=str(td_p),
                    runtime_dir=str(td_p),
                    model_path=str(fake_model),
                )

        self.assertEqual(len(captured_plans), 1)
        _, plan = captured_plans[0]
        # Frame 0 MUST be scheduled as focus-only warm-up (materialize=False) before frame 1 (materialize=True).
        self.assertEqual(plan, [(0, None, False), (1, 0, True), (2, 1, True)])

    def test_dump_products_rejects_corrupt_and_bad_schema_index_json(self) -> None:
        place = {
            "id": "IDX1",
            "group": "owner_faces",
            "path": r"D:\fake\idx1.yuv",
            "width": 64,
            "height": 64,
            "bits": 10,
            "hdr": False,
            "is_y4m": False,
            "y4m_header_bytes": 0,
            "n_frames": 1,
            "sheet_frame_idx": 0,
            "dump_frames": [0],
        }
        manifest = {"sheet_places": ["IDX1"], "places": [place]}
        for label, bad_text in (
            ("malformed_json", "{not valid json"),
            ("bad_schema_missing_places", json.dumps({"schema_version": 1, "wrong": []})),
            ("bad_schema_places_list", json.dumps({"schema_version": 1, "places": []})),
        ):
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    td_p = Path(td)
                    mp = td_p / "manifest.json"
                    mp.write_text(json.dumps(manifest), encoding="utf-8")
                    fake_model = td_p / "yunet.onnx"
                    fake_model.write_bytes(b"fake-model")
                    (td_p / "focus_face_dump_index.json").write_text(bad_text, encoding="utf-8")
                    with (
                        mock.patch.object(ffb, "ensure_focus_face_bridge_exe", return_value="fake.exe"),
                        mock.patch.object(ffb, "bridge_source_signature", return_value="sig-test"),
                        mock.patch.object(self.ffd, "_run_self_check", return_value=None),
                        mock.patch.object(
                            self.ffd,
                            "_run_worker_batch",
                            return_value={"worker_id": 0, "places": {}, "materialized_frames": 0, "focus_ms_total": 0.0, "face_ms_total": 0.0, "wall_s": 0.0},
                        ),
                    ):
                        with self.assertRaises(ValueError, msg=f"dump_products accepted corrupt index ({label})"):
                            self.ffd.dump_products(
                                subset="all",
                                workers=1,
                                manifest_path=str(mp),
                                out_dir=str(td_p),
                                runtime_dir=str(td_p),
                                model_path=str(fake_model),
                            )

    def test_run_worker_batch_rejects_corrupt_y4m_frame_tag_before_bridge(self) -> None:
        w, h = 64, 48
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            py4m = td_p / "bad_tag.y4m"
            hdr_len = _write_y4m_8bit(
                py4m,
                [np.full((h, w), 128, dtype=np.uint8)],
                [np.full((h // 2, w // 2), 128, dtype=np.uint8)],
                [np.full((h // 2, w // 2), 128, dtype=np.uint8)],
            )
            raw = bytearray(py4m.read_bytes())
            raw[hdr_len : hdr_len + 6] = b"BAD!!x"
            py4m.write_bytes(bytes(raw))
            place = {
                "id": "Y4MBAD",
                "group": "races",
                "path": str(py4m),
                "width": w,
                "height": h,
                "bits": 8,
                "hdr": False,
                "is_y4m": True,
                "y4m_header_bytes": hdr_len,
                "n_frames": 1,
                "dump_frames": [0],
            }
            with mock.patch.object(subprocess, "run", side_effect=AssertionError("Bridge MUST NOT spawn on corrupt Y4M FRAME tag!")):
                with self.assertRaises(ValueError):
                    self.ffd._run_worker_batch(
                        worker_id=0,
                        exe="fake.exe",
                        runtime_dir=str(td_p),
                        model_path=str(td_p / "m.onnx"),
                        model_sha256="0" * 64,
                        bridge_sig="sig",
                        base_dir=str(td_p),
                        assignments=[(place, [(0, None, True)])],
                    )


# ---------------------------------------------------------------------------
# 10. Owner-Map Motion-Blur Probe Unit Tests (NaN exclusion, shape guard, q nearest)
# ---------------------------------------------------------------------------
class OwnerMapMotionBlurProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.ffs = _load_sheet_module()

    def _make_fm(self, full_w: int, full_h: int, block_px: int = 8) -> Dict[str, Any]:
        gw = (full_w + block_px - 1) // block_px
        gh = (full_h + block_px - 1) // block_px
        return {
            "block_px": block_px,
            "gw": gw,
            "gh": gh,
            "in_focus": np.zeros((gh, gw), dtype=np.float32),
            "confidence": np.zeros((gh, gw), dtype=np.float32),
            "valid": np.ones((gh, gw), dtype=bool),
        }

    def test_nan_block_excluded_from_bg_and_fg_negative_control(self) -> None:
        full_w, full_h, b_px = 128, 64, 8  # half-res 64x32, hb=4 -> 1 focus block == 1 q cell
        hh, hw = full_h // 2, full_w // 2
        fm = self._make_fm(full_w, full_h, b_px)

        # Plant 3 confident blocks: (2,2)=NaN(in_focus=0.05), (2,4)=bg(0.20), (2,6)=fg(0.90)
        fm["confidence"][2, 2] = 0.90
        fm["in_focus"][2, 2] = 0.05
        fm["confidence"][2, 4] = 0.90
        fm["in_focus"][2, 4] = 0.20
        fm["confidence"][2, 6] = 0.90
        fm["in_focus"][2, 6] = 0.90

        va = np.full((2, hh, hw), 10.0, dtype=np.float32)
        vb = np.full((2, hh, hw), 10.0, dtype=np.float32)
        wa = np.full((2, hh // 4, hw // 4), 10.0, dtype=np.float32)
        wb = np.full((2, hh // 4, hw // 4), 10.0, dtype=np.float32)
        q = np.ones((hh // 4, hw // 4), dtype=np.float32)

        # Block (2, 2) -> half-res rows 8..12, cols 8..12: 100% NaN!
        va[:, 8:12, 8:12] = np.nan
        # Block (2, 6) -> half-res rows 8..12, cols 24..28: clear foreground motion + faster wa=80.
        # Also make >50% of the (low-confidence) frame foreground with wa=80 so the naive median over
        # ALL finite pixels would jump from 28.28 to 226.27 unless foreground pixels are excluded!
        wa[:, 4:, :] = 80.0
        va[0, 16:, :] = 200.0
        vb[0, 16:, :] = 200.0
        wa[:, 3, 10:] = 80.0
        va[0, 12:16, 40:] = 200.0
        vb[0, 12:16, 40:] = 200.0
        wa[:, 2, 6] = 80.0
        va[0, 8:12, 24:28] = 200.0
        vb[0, 8:12, 24:28] = 200.0
        # Keep block (2, 4) -> half-res rows 8..12, cols 16..20 firmly in pure wa=10 background.
        # (All coarse cells surrounding (2,4) remain wa=10, wb=10, va=10, vb=10.)
        wa[:, 2, 4] = 10.0
        va[:, 8:12, 16:20] = 10.0
        vb[:, 8:12, 16:20] = 10.0

        fake_om = {"va": va, "vb": vb, "wa": wa, "wb": wb, "q": q}
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "TEST_0.pt").write_bytes(b"stub")
            with mock.patch.object(self.ffs, "_load_pt_numpy", return_value=fake_om):
                res = self.ffs._compute_motion_blur_leakage_probe(
                    "TEST", full_w, full_h, fm, owner_maps_dir=str(td_p), repair_fld_dir=str(td_p), frame_idx=0
                )

        om = res["owner_map_v5"]
        self.assertEqual(om["status"], "ok")
        self.assertEqual(om["fg_confident_blocks"], 1)
        self.assertEqual(om["bg_confident_blocks"], 1, f"NaN block leaked into bg_blk: {om}")
        self.assertEqual(om["excluded_nonfinite_blocks"], 1, f"Expected excluded_nonfinite_blocks == 1, got {om}")
        self.assertAlmostEqual(om["fg_mean_in_focus"], 0.90, places=4)
        self.assertAlmostEqual(om["bg_mean_in_focus"], 0.20, places=4, msg=f"NaN block diluted bg_mean_in_focus: {om}")
        # Background pan speed must equal 2 * sqrt(10^2 + 10^2) = 28.28 (strictly excluding >50% fg wa=80!).
        self.assertAlmostEqual(om["bg_camera_pan_speed_4k_px_per_step"], round(2.0 * math.hypot(10.0, 10.0), 2), places=2)

    def test_shape_mismatch_fails_closed_for_va_wa_wb_and_q(self) -> None:
        full_w, full_h, b_px = 128, 64, 8
        hh, hw = full_h // 2, full_w // 2
        fm = self._make_fm(full_w, full_h, b_px)

        def good_om() -> Dict[str, np.ndarray]:
            return {
                "va": np.zeros((2, hh, hw), dtype=np.float32),
                "vb": np.zeros((2, hh, hw), dtype=np.float32),
                "wa": np.zeros((2, hh // 4, hw // 4), dtype=np.float32),
                "wb": np.zeros((2, hh // 4, hw // 4), dtype=np.float32),
                "q": np.ones((hh // 4, hw // 4), dtype=np.float32),
            }

        bad_cases = [
            ("va_cropped", lambda d: d.__setitem__("va", np.zeros((2, hh - 4, hw), dtype=np.float32))),
            ("vb_cropped", lambda d: d.__setitem__("vb", np.zeros((2, hh, hw - 4), dtype=np.float32))),
            ("wa_wrong_shape", lambda d: d.__setitem__("wa", np.zeros((2, hh // 4 + 1, hw // 4), dtype=np.float32))),
            ("wb_wrong_shape", lambda d: d.__setitem__("wb", np.zeros((2, hh // 4, hw // 4 - 1), dtype=np.float32))),
            ("q_wrong_shape", lambda d: d.__setitem__("q", np.ones((hh // 4 + 1, hw // 4), dtype=np.float32))),
        ]
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "SHP_0.pt").write_bytes(b"stub")
            for label, mutate in bad_cases:
                with self.subTest(case=label):
                    om = good_om()
                    mutate(om)
                    with mock.patch.object(self.ffs, "_load_pt_numpy", return_value=om):
                        res = self.ffs._compute_motion_blur_leakage_probe(
                            "SHP", full_w, full_h, fm, owner_maps_dir=str(td_p), repair_fld_dir=str(td_p), frame_idx=0
                        )
                    st = str(res["owner_map_v5"].get("status", ""))
                    self.assertTrue(
                        st.startswith("shape_mismatch"),
                        f"{label}: expected status starting with 'shape_mismatch', got {st!r}",
                    )

    def test_q_nearest_neighbor_no_bilinear_bleed_into_zero_q_cell(self) -> None:
        full_w, full_h, b_px = 128, 64, 8  # half-res 64x32, q=(8,16), 1 q cell == 4x4 half-res px == 1 focus block
        hh, hw = full_h // 2, full_w // 2
        fm = self._make_fm(full_w, full_h, b_px)

        # Block (2, 5) has q=1.0 (in_focus=0.90), adjacent block (2, 4) has q=0.0 (in_focus=0.15).
        fm["confidence"][2, 5] = 0.90
        fm["in_focus"][2, 5] = 0.90
        fm["confidence"][2, 4] = 0.90
        fm["in_focus"][2, 4] = 0.15

        va = np.full((2, hh, hw), 50.0, dtype=np.float32)
        vb = np.full((2, hh, hw), 50.0, dtype=np.float32)
        wa = np.full((2, hh // 4, hw // 4), 10.0, dtype=np.float32)
        wb = np.full((2, hh // 4, hw // 4), 10.0, dtype=np.float32)
        q = np.zeros((hh // 4, hw // 4), dtype=np.float32)
        q[2, 5] = 1.0  # strictly block (2, 5) only!

        fake_om = {"va": va, "vb": vb, "wa": wa, "wb": wb, "q": q}
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "QNN_0.pt").write_bytes(b"stub")
            with mock.patch.object(self.ffs, "_load_pt_numpy", return_value=fake_om):
                res = self.ffs._compute_motion_blur_leakage_probe(
                    "QNN", full_w, full_h, fm, owner_maps_dir=str(td_p), repair_fld_dir=str(td_p), frame_idx=0
                )

        om = res["owner_map_v5"]
        self.assertEqual(om["status"], "ok")
        self.assertEqual(om["fg_confident_blocks"], 1)
        self.assertEqual(om["bg_confident_blocks"], 1, f"Bilinear q bled into zero-q neighbor block (2,4): {om}")
        self.assertAlmostEqual(om["fg_mean_in_focus"], 0.90, places=4)
        self.assertAlmostEqual(om["bg_mean_in_focus"], 0.15, places=4)

    def test_omitting_frame_idx_and_place_raises_value_error(self) -> None:
        full_w, full_h, b_px = 128, 64, 8
        fm = self._make_fm(full_w, full_h, b_px)
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaisesRegex(ValueError, "requires frame_idx or place"):
                self.ffs._compute_motion_blur_leakage_probe(
                    "NEG", full_w, full_h, fm, owner_maps_dir=td, repair_fld_dir=td
                )


if __name__ == "__main__":
    unittest.main(verbosity=2)
