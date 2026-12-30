"""bridge_live_verify.py: Post-compile adversarial verifier for vpv_focus_face_bridge.exe.

Runs ONLY after the C++ bridge is compiled (ZERO skips once executed!).
Exercises the REAL unchanged VP-V C++ FocusMap, BusyEdge, RegionEvidence, GrainSplit,
and FaceMask/YuNet (CPU EP) implementations on:
  1. --self-check (runtime DLLs + YuNet model sanity)
  2. FocusMap physical invariants & grain invariance (synthetic sharp vs blurred + grain + rack focus)
  3. Directional 1D motion-blur leakage probe (honest measurement & report)
  4. 8-bit vs 10-bit bit-exact equivalence (both FocusMap and FaceMask .bin bytes identical)
  5. Real YuNet CPU face detection positive controls (O04, O05) + uniform-gray negative control
  6. >4 GiB HFR large-file seek integrity (Jockey_247 frame 247, offset 6,146,150,400 > 2^32)

Run with:
  python -I -B D:\\codex\\reviews-scratch\\dj-base\\inputs\\tests\\bridge_live_verify.py
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np

INPUTS_DIR = Path(__file__).resolve().parent.parent
if str(INPUTS_DIR) not in sys.path:
    sys.path.insert(0, str(INPUTS_DIR))

import focus_face_bridge as ffb  # noqa: E402

MANIFEST_JSON = INPUTS_DIR / "focus_face_places.json"
BRIDGE_CPP = INPUTS_DIR / "cpp" / "vpv_focus_face_bridge.cpp"

FM_FLAG_VALID = 1
FM_FLAG_NO_PREVIOUS = 16
FM_FLAG_CHANGED = 32
FM_FLAG_SHARPER = 64
FM_FLAG_LOW_CONFIDENCE = 128


def _load_places() -> Dict[str, Dict[str, Any]]:
    data = json.loads(MANIFEST_JSON.read_text(encoding="utf-8"))
    raw = data["places"]
    if isinstance(raw, dict):
        return {str(k): {**v, "id": str(k)} for k, v in raw.items()}
    return {str(item["id"]): dict(item) for item in raw}


def _write_raw_yuv420(
    path: Path,
    frames_y: Sequence[np.ndarray],
    frames_u: Sequence[np.ndarray],
    frames_v: Sequence[np.ndarray],
    bits: int,
) -> None:
    dtype = np.uint8 if bits == 8 else np.dtype("<u2")
    with path.open("wb") as f:
        for y, u, v in zip(frames_y, frames_u, frames_v):
            f.write(np.asarray(y, dtype=dtype).tobytes())
            f.write(np.asarray(u, dtype=dtype).tobytes())
            f.write(np.asarray(v, dtype=dtype).tobytes())


def _run_bridge_batch(exe: str, jobs: Sequence[Dict[str, Any]], work_dir: Path) -> None:
    """Invoke vpv_focus_face_bridge.exe --run-batch using its exact 11-column TSV schema:
      place_id\\tstored_idx\\tsrc_path\\tbyte_offset\\twidth\\theight\\tbits\\tis_hdr\\treset_prev\\tout_focus_bin\\tout_face_bin
    """
    lines = []
    for j in jobs:
        lines.append(
            "\t".join(
                [
                    str(j.get("place_id", "SYN")),
                    str(int(j.get("stored_idx", 0))),
                    str(j["path"]),
                    str(int(j["byte_offset"])),
                    str(int(j["width"])),
                    str(int(j["height"])),
                    str(int(j["bits"])),
                    str(int(bool(j.get("is_hdr", False)))),
                    str(int(j["reset_prev"])),
                    str(j["focus_out"]),
                    str(j["face_out"]),
                ]
            )
        )
    tsv_path = work_dir / "batch.tsv"
    tsv_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    proc = subprocess.run(
        [exe, "--run-batch", str(tsv_path), str(ffb.VPV_ORT_RUNTIME_DIR), str(ffb.VPV_YUNET_MODEL_PATH)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"Bridge --run-batch failed (rc={proc.returncode})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )


def _make_vertical_bars(w: int, h: int, lo: float = 400.0, hi: float = 600.0, period: int = 32) -> np.ndarray:
    """Crisp 1-px vertical step edges alternating between lo and hi."""
    xs = np.arange(w)
    row = np.where((xs % period) < (period // 2), lo, hi).astype(np.float32)
    return np.repeat(row[None, :], h, axis=0)


class BridgeLiveCppTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.exe = ffb.ensure_focus_face_bridge_exe(
            repo_root=str(ffb.VPV_REPO_ROOT),
            allow_compile=True,
        )
        cls.places = _load_places()
        if not os.path.isfile(cls.exe):
            raise AssertionError(f"Compiled bridge executable missing: {cls.exe}")

    def test_01_self_check(self) -> None:
        proc = subprocess.run(
            [self.exe, "--self-check", str(ffb.VPV_ORT_RUNTIME_DIR), str(ffb.VPV_YUNET_MODEL_PATH)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"--self-check failed (rc={proc.returncode})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        self.assertIn("SELF_CHECK_OK", proc.stdout, f"Missing SELF_CHECK_OK token in stdout: {proc.stdout!r}")

    def test_02_focus_map_sharp_vs_blurred_grain_invariance_and_rack_focus(self) -> None:
        # Use real 4K block scale: BlockSizeFor(1536) == 32 (scale=2.0, sigmaLow=12.0 px)
        # so GrainSplit's low band properly spans optical defocus (matching 800..2160p real footage).
        # Use dense period=32 bars with realistic 4K optical defocus sigma=6.0 px (~3 px at 1080p)
        # so total band energy is NOT diluted by sparse flat interiors.
        w, h = 768, 1536  # B=32 -> gw=24, gh=48
        rng = np.random.default_rng(20261230)
        sharp = _make_vertical_bars(w, h, 400.0, 600.0, period=32)
        blurred = cv2.GaussianBlur(sharp, (0, 0), sigmaX=6.0, sigmaY=6.0, borderType=cv2.BORDER_REPLICATE)

        noise0 = rng.normal(0.0, 5.0, size=(h, w)).astype(np.float32)
        noise1 = rng.normal(0.0, 5.0, size=(h, w)).astype(np.float32)

        # Negative control check: planted grain truly carries ~25 codes^2 variance!
        measured_noise_var = float(np.var(noise0))
        self.assertGreater(measured_noise_var, 20.0)
        self.assertLess(measured_noise_var, 30.0)

        f0 = np.empty((h, w), dtype=np.float32)
        f0[:, : w // 2] = sharp[:, : w // 2]
        f0[:, w // 2 :] = blurred[:, w // 2 :]
        f0 = np.clip(np.rint(f0 + noise0), 64, 940).astype(np.uint16)

        # Frame 1: rack focus (left becomes blurred, right becomes sharp)
        f1 = np.empty((h, w), dtype=np.float32)
        f1[:, : w // 2] = blurred[:, : w // 2]
        f1[:, w // 2 :] = sharp[:, w // 2 :]
        f1 = np.clip(np.rint(f1 + noise1), 64, 940).astype(np.uint16)

        u = np.full((h // 2, w // 2), 512, dtype=np.uint16)
        v = np.full((h // 2, w // 2), 512, dtype=np.uint16)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            yuv_path = td_p / "rack_10bit.yuv"
            _write_raw_yuv420(yuv_path, [f0, f1], [u, u], [v, v], bits=10)
            frame_bytes = w * h * 3

            fm0_out, face0_out = td_p / "f0_focus.bin", td_p / "f0_face.bin"
            fm1_out, face1_out = td_p / "f1_focus.bin", td_p / "f1_face.bin"
            _run_bridge_batch(
                self.exe,
                [
                    {
                        "place_id": "RACK",
                        "stored_idx": 0,
                        "path": yuv_path,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": False,
                        "byte_offset": 0,
                        "reset_prev": 1,
                        "focus_out": fm0_out,
                        "face_out": face0_out,
                    },
                    {
                        "place_id": "RACK",
                        "stored_idx": 1,
                        "path": yuv_path,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": False,
                        "byte_offset": frame_bytes,
                        "reset_prev": 0,
                        "focus_out": fm1_out,
                        "face_out": face1_out,
                    },
                ],
                td_p,
            )

            m0 = ffb.unpack_focus_map_bin(fm0_out.read_bytes(), w, h)
            m1 = ffb.unpack_focus_map_bin(fm1_out.read_bytes(), w, h)
            self.assertEqual((m0["block_px"], m0["gw"], m0["gh"]), (32, 24, 48))

            # Exclude outer border and center seam (columns 10..13) so Sobel sees pure half.
            left_cols = slice(2, 10)
            right_cols = slice(14, 22)
            rows = slice(4, 44)

            conf0_l = m0["valid"][rows, left_cols] & (m0["confidence"][rows, left_cols] >= 0.3)
            conf0_r = m0["valid"][rows, right_cols] & (m0["confidence"][rows, right_cols] >= 0.3)
            self.assertGreater(int(conf0_l.sum()), 20, "Frame 0 left sharp half needs confident edge blocks")
            self.assertGreater(int(conf0_r.sum()), 20, "Frame 0 right blurred half needs confident edge blocks")

            med_l0 = float(np.median(m0["in_focus"][rows, left_cols][conf0_l]))
            med_r0 = float(np.median(m0["in_focus"][rows, right_cols][conf0_r]))
            print(f"[rack_f0] left_sharp_med={med_l0:.3f} (n={int(conf0_l.sum())}), right_blur_grain_med={med_r0:.3f} (n={int(conf0_r.sum())})")
            self.assertGreater(med_l0, 0.75, f"Sharp blocks + grain must read in_focus > 0.75, got {med_l0:.3f}")
            self.assertLess(med_r0, 0.25, f"Blurred blocks + grain must read in_focus < 0.25, got {med_r0:.3f}")

            # Frame 1 rack focus: both halves must flag kChanged on shared edge blocks,
            # left (sharp -> blurred) MUST have kSharper UNSET, right (blurred -> sharp) MUST have kSharper SET.
            common_l = conf0_l & m1["valid"][rows, left_cols] & (m1["confidence"][rows, left_cols] >= 0.3)
            common_r = conf0_r & m1["valid"][rows, right_cols] & (m1["confidence"][rows, right_cols] >= 0.3)
            self.assertGreater(int(common_l.sum()), 20)
            self.assertGreater(int(common_r.sum()), 20)

            flags_l1 = m1["flags"][rows, left_cols][common_l]
            flags_r1 = m1["flags"][rows, right_cols][common_r]
            changed_l = (flags_l1 & FM_FLAG_CHANGED) != 0
            changed_r = (flags_r1 & FM_FLAG_CHANGED) != 0
            sharper_l = (flags_l1 & FM_FLAG_SHARPER) != 0
            sharper_r = (flags_r1 & FM_FLAG_SHARPER) != 0

            self.assertGreater(float(changed_l.mean()), 0.80, "Left half rack-focus should flag kChanged")
            self.assertGreater(float(changed_r.mean()), 0.80, "Right half rack-focus should flag kChanged")
            self.assertEqual(int(sharper_l.sum()), 0, "Left half became SOFTER so kSharper must be UNSET")
            self.assertGreater(float(sharper_r[changed_r].mean()), 0.95, "Right half became SHARPER so kSharper must be SET")

            # Verify P10 GrainSplit ran (kNoSplit MUST be unset on valid blocks).
            self.assertEqual(
                int(((m0["flags"][rows, left_cols][conf0_l]) & 2).sum()),
                0,
                "kNoSplit flag must be unset (P10 GrainSplit must populate N)",
            )
            self.assertEqual(
                int(((m0["flags"][rows, right_cols][conf0_r]) & 2).sum()),
                0,
                "kNoSplit flag must be unset on blurred+grain half",
            )

            # Also confirm Frame 0 carried kNoPrevious (since reset_prev=1).
            self.assertTrue(np.all((m0["flags"][rows, left_cols][conf0_l] & FM_FLAG_NO_PREVIOUS) != 0))

            # Re-run sequence 0 -> 1 -> 2 (frame 2 exact duplicate of frame 1) in one batch:
            # kChanged MUST be 0 on unchanged confident blocks and kNoPrevious MUST be 0.
            fm0b, fm1b, fm2b = td_p / "seq0_focus.bin", td_p / "seq1_focus.bin", td_p / "seq2_focus.bin"
            _run_bridge_batch(
                self.exe,
                [
                    {"place_id": "RACK", "stored_idx": 0, "path": yuv_path, "width": w, "height": h, "bits": 10, "is_hdr": False, "byte_offset": 0, "reset_prev": 1, "focus_out": fm0b, "face_out": "-"},
                    {"place_id": "RACK", "stored_idx": 1, "path": yuv_path, "width": w, "height": h, "bits": 10, "is_hdr": False, "byte_offset": frame_bytes, "reset_prev": 0, "focus_out": fm1b, "face_out": "-"},
                    {"place_id": "RACK", "stored_idx": 2, "path": yuv_path, "width": w, "height": h, "bits": 10, "is_hdr": False, "byte_offset": frame_bytes, "reset_prev": 0, "focus_out": fm2b, "face_out": "-"},
                ],
                td_p,
            )
            m2 = ffb.unpack_focus_map_bin(fm2b.read_bytes(), w, h)
            both_conf = m2["valid"][rows, :] & (m2["confidence"][rows, :] >= 0.3)
            self.assertGreater(int(both_conf.sum()), 40)
            self.assertEqual(
                int(((m2["flags"][rows, :][both_conf]) & FM_FLAG_CHANGED).sum()),
                0,
                "Duplicate unchanged frame MUST report zero kChanged flags",
            )
            self.assertEqual(
                int(((m2["flags"][rows, :][both_conf]) & FM_FLAG_NO_PREVIOUS).sum()),
                0,
                "Duplicate frame with reset_prev=0 MUST NOT set kNoPrevious",
            )

    def test_03_motion_blur_leakage_probe(self) -> None:
        # Use real 4K block scale: BlockSizeFor(1536) == 32 (scale=2.0, sigmaLow=12.0 px)
        # matching the 800..2160p real dj-base scenes.
        # Top half: vertical bars (sharp left vs 1D 24-px horizontal camera-pan smear right;
        #   realistic 4K pan blur — milder than Jockey_247's 533 px/5-frame-step pan).
        # Bottom half: orthogonal control — horizontal bars smeared horizontally (parallel to edge)
        #   must stay sharp under isotropic Sobel!
        w, h = 768, 1536  # B=32 -> gw=24, gh=48
        v_bars = _make_vertical_bars(w, h, 400.0, 600.0, period=64)
        ys = np.arange(h)
        h_bars = np.repeat(np.where((ys % 64) < 32, 400.0, 600.0).astype(np.float32)[:, None], w, axis=1)
        # 1D horizontal box blur of length 24 px simulating horizontal camera-pan motion blur
        kernel = np.ones((1, 24), dtype=np.float32) / 24.0
        v_mblur = cv2.filter2D(v_bars, -1, kernel, borderType=cv2.BORDER_REPLICATE)
        h_mblur = cv2.filter2D(h_bars, -1, kernel, borderType=cv2.BORDER_REPLICATE)

        frame = np.empty((h, w), dtype=np.float32)
        frame[: h // 2, : w // 2] = v_bars[: h // 2, : w // 2]
        frame[: h // 2, w // 2 :] = v_mblur[: h // 2, w // 2 :]
        frame[h // 2 :, : w // 2] = h_bars[h // 2 :, : w // 2]
        frame[h // 2 :, w // 2 :] = h_mblur[h // 2 :, w // 2 :]
        f_u16 = np.clip(np.rint(frame), 64, 940).astype(np.uint16)
        u = np.full((h // 2, w // 2), 512, dtype=np.uint16)
        v = np.full((h // 2, w // 2), 512, dtype=np.uint16)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            yuv_path = td_p / "motion_blur.yuv"
            _write_raw_yuv420(yuv_path, [f_u16], [u], [v], bits=10)
            fm_out, face_out = td_p / "mb_focus.bin", td_p / "mb_face.bin"
            _run_bridge_batch(
                self.exe,
                [
                    {
                        "place_id": "MBLUR",
                        "stored_idx": 0,
                        "path": yuv_path,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": False,
                        "byte_offset": 0,
                        "reset_prev": 1,
                        "focus_out": fm_out,
                        "face_out": face_out,
                    }
                ],
                td_p,
            )
            m = ffb.unpack_focus_map_bin(fm_out.read_bytes(), w, h)
            self.assertEqual((m["block_px"], m["gw"], m["gh"]), (32, 24, 48))
            top_rows = slice(4, 20)
            bot_rows = slice(28, 44)
            conf_l = m["valid"][top_rows, 2:10] & (m["confidence"][top_rows, 2:10] >= 0.3)
            conf_r = m["valid"][top_rows, 14:22] & (m["confidence"][top_rows, 14:22] >= 0.3)
            conf_orth = m["valid"][bot_rows, 14:22] & (m["confidence"][bot_rows, 14:22] >= 0.3)
            self.assertGreater(int(conf_l.sum()), 10)
            self.assertGreater(int(conf_r.sum()), 10)
            self.assertGreater(int(conf_orth.sum()), 10)
            med_sharp = float(np.median(m["in_focus"][top_rows, 2:10][conf_l]))
            med_mblur = float(np.median(m["in_focus"][top_rows, 14:22][conf_r]))
            med_orth = float(np.median(m["in_focus"][bot_rows, 14:22][conf_orth]))
            leaks = med_mblur < 0.35
            print(
                f"[motion_blur_probe] sharp_med={med_sharp:.3f}, 1d_box24_perp_med={med_mblur:.3f}, "
                f"1d_box24_parallel_ctrl_med={med_orth:.3f}, MOTION_BLUR_LEAKS={leaks}"
            )
            # Sharp reference AND parallel-to-edge orthogonal control MUST read clearly sharp;
            # perpendicular 1D motion blur MUST drop in_focus strongly (proving motion blur leaks into FocusMap v2).
            self.assertGreater(med_sharp, 0.75)
            self.assertGreater(med_orth, 0.75, "Parallel-to-edge 1D smear control must remain sharp")
            self.assertLess(med_mblur, med_sharp - 0.30, "1D 24-px perpendicular motion blur must noticeably drop Sobel edge ratio")

    def test_04_bit_depth_equivalence_8bit_vs_10bit_bit_identical(self) -> None:
        w, h = 512, 256
        rng = np.random.default_rng(77)
        base = _make_vertical_bars(w, h, 70.0, 200.0, period=32)
        base[:, w // 2 :] = cv2.GaussianBlur(base[:, w // 2 :], (0, 0), sigmaX=3.5, sigmaY=3.5)
        grad = np.linspace(0.0, 30.0, w, dtype=np.float32)[None, :]
        y8 = np.clip(np.rint(base + grad + rng.normal(0.0, 1.5, size=(h, w))), 16, 235).astype(np.uint8)
        u8 = np.full((h // 2, w // 2), 128, dtype=np.uint8)
        v8 = np.full((h // 2, w // 2), 128, dtype=np.uint8)

        y10 = (y8.astype(np.uint16) << 2)
        u10 = (u8.astype(np.uint16) << 2)
        v10 = (v8.astype(np.uint16) << 2)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            p8 = td_p / "eq8.yuv"
            p10 = td_p / "eq10.yuv"
            _write_raw_yuv420(p8, [y8], [u8], [v8], bits=8)
            _write_raw_yuv420(p10, [y10], [u10], [v10], bits=10)

            y10_bad = np.rint(y8.astype(np.float64) * (1023.0 / 255.0)).astype(np.uint16)
            u10_bad = np.rint(u8.astype(np.float64) * (1023.0 / 255.0)).astype(np.uint16)
            v10_bad = np.rint(v8.astype(np.float64) * (1023.0 / 255.0)).astype(np.uint16)
            p10_bad = td_p / "eq10_bad_scale.yuv"
            _write_raw_yuv420(p10_bad, [y10_bad], [u10_bad], [v10_bad], bits=10)

            fm8, fc8 = td_p / "fm8.bin", td_p / "fc8.bin"
            fm10, fc10 = td_p / "fm10.bin", td_p / "fc10.bin"
            fm_bad, fc_bad = td_p / "fm_bad.bin", td_p / "fc_bad.bin"
            _run_bridge_batch(
                self.exe,
                [
                    {"place_id": "EQ8", "stored_idx": 0, "path": p8, "width": w, "height": h, "bits": 8, "is_hdr": False, "byte_offset": 0, "reset_prev": 1, "focus_out": fm8, "face_out": fc8},
                    {"place_id": "EQ10", "stored_idx": 0, "path": p10, "width": w, "height": h, "bits": 10, "is_hdr": False, "byte_offset": 0, "reset_prev": 1, "focus_out": fm10, "face_out": fc10},
                    {"place_id": "EQBAD", "stored_idx": 0, "path": p10_bad, "width": w, "height": h, "bits": 10, "is_hdr": False, "byte_offset": 0, "reset_prev": 1, "focus_out": fm_bad, "face_out": fc_bad},
                ],
                td_p,
            )
            b_fm8 = fm8.read_bytes()
            b_fm10 = fm10.read_bytes()
            b_fm_bad = fm_bad.read_bytes()
            self.assertEqual(b_fm8, b_fm10, "FocusMap .bin MUST be 100% bit-identical for y8 vs y8<<2!")
            self.assertEqual(fc8.read_bytes(), fc10.read_bytes(), "FaceMask .bin MUST be 100% bit-identical for y8 vs y8<<2!")
            # Same-input negative control: wrong 1023/255 scaling MUST diverge from exact << 2!
            self.assertNotEqual(
                b_fm8,
                b_fm_bad,
                "Negative control failed: 1023/255 scaling produced identical FocusMap bytes to exact << 2!",
            )

    def test_05_yunet_cpu_face_detection_positive_and_uniform_negative_controls(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            # Negative control: uniform gray 640x360
            w0, h0 = 640, 360
            gray_p = td_p / "uniform_gray.yuv"
            _write_raw_yuv420(
                gray_p,
                [np.full((h0, w0), 512, dtype=np.uint16)],
                [np.full((h0 // 2, w0 // 2), 512, dtype=np.uint16)],
                [np.full((h0 // 2, w0 // 2), 512, dtype=np.uint16)],
                bits=10,
            )

            jobs = [
                {
                    "place_id": "GRAY",
                    "stored_idx": 0,
                    "path": gray_p,
                    "width": w0,
                    "height": h0,
                    "bits": 10,
                    "is_hdr": False,
                    "byte_offset": 0,
                    "reset_prev": 1,
                    "focus_out": td_p / "gray_fm.bin",
                    "face_out": td_p / "gray_fc.bin",
                }
            ]
            # Positive controls: O04 stored 8 (3840x2160) & O05 stored 4 (1920x800)
            pos_specs = [("O04", 8), ("O05", 4)]
            for pid, idx in pos_specs:
                p = self.places[pid]
                jobs.append(
                    {
                        "place_id": pid,
                        "stored_idx": idx,
                        "path": p.get("file") or p.get("path"),
                        "width": p.get("w", p.get("width")),
                        "height": p.get("h", p.get("height")),
                        "bits": p.get("bits", p.get("bit_depth")),
                        "is_hdr": bool(p.get("hdr", False)),
                        "byte_offset": ffb.frame_byte_offset(p, idx),
                        "reset_prev": 1,
                        "focus_out": td_p / f"{pid}_fm.bin",
                        "face_out": td_p / f"{pid}_fc.bin",
                    }
                )
            _run_bridge_batch(self.exe, jobs, td_p)

            # Assert uniform gray negative control: ran, 0 faces, zero cells & soft.
            g_fc = ffb.unpack_face_mask_bin((td_p / "gray_fc.bin").read_bytes(), w0, h0)
            self.assertTrue(g_fc["detector_ran"])
            self.assertEqual(len(g_fc["boxes"]), 0)
            self.assertEqual(int(g_fc["cells"].max()), 0)
            self.assertEqual(int(g_fc["soft"].max()), 0)

            # Assert real face positive controls.
            for pid, _ in pos_specs:
                p = self.places[pid]
                pw = int(p.get("w", p.get("width")))
                ph = int(p.get("h", p.get("height")))
                fc = ffb.unpack_face_mask_bin((td_p / f"{pid}_fc.bin").read_bytes(), pw, ph)
                self.assertTrue(fc["detector_ran"], f"{pid}: detector did not run")
                self.assertGreaterEqual(len(fc["boxes"]), 1, f"{pid}: expected >= 1 detected face")
                self.assertGreaterEqual(int(fc["cells"].max()), 128, f"{pid}: cells max must be >= 128")

                top = fc["boxes"][0]
                x0, y0, x1, y1, score = (
                    (top["x0"], top["y0"], top["x1"], top["y1"], top["score"])
                    if isinstance(top, dict)
                    else tuple(top)
                )
                print(f"[yunet_pos] {pid}: n={len(fc['boxes'])}, top=({x0:.1f},{y0:.1f},{x1:.1f},{y1:.1f}) score={score:.3f}")
                self.assertGreaterEqual(float(score), 0.5)
                for b in fc["boxes"]:
                    bx0, by0, bx1, by1, _ = (
                        (b["x0"], b["y0"], b["x1"], b["y1"], b["score"]) if isinstance(b, dict) else tuple(b)
                    )
                    self.assertGreaterEqual(float(bx0), 0.0)
                    self.assertGreaterEqual(float(by0), 0.0)
                    self.assertLessEqual(float(bx1), float(pw))
                    self.assertLessEqual(float(by1), float(ph))
                    self.assertGreater(float(bx1), float(bx0))
                    self.assertGreater(float(by1), float(by0))

                # Spatial alignment: cells & soft inside top box must be substantially higher than outside.
                cx0, cy0 = max(0, int(x0) // 16), max(0, int(y0) // 16)
                cx1, cy1 = min(fc["cw"], max(cx0 + 1, int(np.ceil(x1 / 16.0)))), min(fc["ch"], max(cy0 + 1, int(np.ceil(y1 / 16.0))))
                inside_c = float(fc["cells"][cy0:cy1, cx0:cx1].mean())
                mask_c = np.ones_like(fc["cells"], dtype=bool)
                mask_c[cy0:cy1, cx0:cx1] = False
                outside_c = float(fc["cells"][mask_c].mean())
                self.assertGreater(inside_c, outside_c + 64.0, f"{pid}: cells not aligned with top box")

                sx0, sy0 = max(0, int(x0) // 4), max(0, int(y0) // 4)
                sx1, sy1 = min(fc["sw"], max(sx0 + 1, int(np.ceil(x1 / 4.0)))), min(fc["sh"], max(sy0 + 1, int(np.ceil(y1 / 4.0))))
                inside_s = float(fc["soft"][sy0:sy1, sx0:sx1].mean())
                mask_s = np.ones_like(fc["soft"], dtype=bool)
                mask_s[sy0:sy1, sx0:sx1] = False
                outside_s = float(fc["soft"][mask_s].mean())
                self.assertGreater(
                    inside_s,
                    outside_s + 64.0,
                    f"{pid}: soft mask not spatially aligned with top box (in={inside_s:.1f}, out={outside_s:.1f})",
                )

    def test_06_large_file_seek_jockey_247_gt_4gib(self) -> None:
        j = self.places["Jockey_247"]
        w, h = int(j.get("w", j.get("width"))), int(j.get("h", j.get("height")))
        src_path = str(j.get("file") or j.get("path"))
        offset_247 = ffb.frame_byte_offset(j, 247)
        frame_bytes = w * h * 3
        self.assertEqual(offset_247, 6_146_150_400)
        self.assertGreater(offset_247, 2**32 - 1)
        # 32-bit unsigned truncation lands inside frame 74 (1,851,183,104).
        offset_74 = ffb.frame_byte_offset(j, 74)
        self.assertLess(abs((offset_247 & 0xFFFFFFFF) - offset_74), frame_bytes)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            # Independent ground truth: read frame 247 via Python 64-bit seek into offset-0 single-frame file.
            single_yuv = td_p / "j247_single.yuv"
            with open(src_path, "rb") as src_f:
                src_f.seek(offset_247)
                raw_247 = src_f.read(frame_bytes)
            self.assertEqual(len(raw_247), frame_bytes)
            single_yuv.write_bytes(raw_247)

            fm_big, fc_big = td_p / "j247_big_fm.bin", td_p / "j247_big_fc.bin"
            fm_ref, fc_ref = td_p / "j247_ref_fm.bin", td_p / "j247_ref_fc.bin"
            fm_f74, fc_f74 = td_p / "j74_fm.bin", td_p / "j74_fc.bin"
            _run_bridge_batch(
                self.exe,
                [
                    {
                        "place_id": "Jockey_247",
                        "stored_idx": 247,
                        "path": src_path,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": bool(j.get("hdr", False)),
                        "byte_offset": offset_247,
                        "reset_prev": 1,
                        "focus_out": fm_big,
                        "face_out": fc_big,
                    },
                    {
                        "place_id": "Jockey_247_ref",
                        "stored_idx": 0,
                        "path": single_yuv,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": bool(j.get("hdr", False)),
                        "byte_offset": 0,
                        "reset_prev": 1,
                        "focus_out": fm_ref,
                        "face_out": fc_ref,
                    },
                    {
                        "place_id": "Jockey_74_ctrl",
                        "stored_idx": 74,
                        "path": src_path,
                        "width": w,
                        "height": h,
                        "bits": 10,
                        "is_hdr": bool(j.get("hdr", False)),
                        "byte_offset": offset_74,
                        "reset_prev": 1,
                        "focus_out": fm_f74,
                        "face_out": fc_f74,
                    },
                ],
                td_p,
            )
            big_fm_bytes = fm_big.read_bytes()
            ref_fm_bytes = fm_ref.read_bytes()
            big_fc_bytes = fc_big.read_bytes()
            ref_fc_bytes = fc_ref.read_bytes()

            # 100% BYTE-EXACT match proves the bridge truly read frame 247 (>4 GiB), NOT a truncated 32-bit offset!
            self.assertEqual(big_fm_bytes, ref_fm_bytes, "Jockey_247 >4 GiB FocusMap differs from offset-0 reference frame 247!")
            self.assertEqual(big_fc_bytes, ref_fc_bytes, "Jockey_247 >4 GiB FaceMask differs from offset-0 reference frame 247!")

            # Same-input negative control: frame 74 (near 32-bit wrapped offset) MUST differ from frame 247!
            self.assertNotEqual(
                big_fm_bytes,
                fm_f74.read_bytes(),
                "Negative control failed: frame 74 FocusMap unexpectedly matched frame 247!",
            )

            fm = ffb.unpack_focus_map_bin(big_fm_bytes, w, h)
            fc = ffb.unpack_face_mask_bin(big_fc_bytes, w, h)
            self.assertEqual((fm["block_px"], fm["gw"], fm["gh"]), (32, 120, 68))
            self.assertEqual((fc["cw"], fc["ch"]), (240, 135))
            self.assertTrue(fc["detector_ran"])
            conf = fm["valid"] & (fm["confidence"] >= ffb.FOCUS_MAP_MIN_CONFIDENCE)
            n_conf = int(conf.sum())
            print(f"[jockey_247] confident_blocks={n_conf}, faces={len(fc['boxes'])}")
            self.assertGreater(n_conf, 100, "Jockey_247 (>4 GiB seek) returned too few confident blocks")

    def test_07_y4m_end_to_end_and_warmup_isolation(self) -> None:
        crowd = self.places["crowd_run_203"]
        cw, ch = int(crowd["width"]), int(crowd["height"])
        c_off = ffb.frame_byte_offset(crowd, 203)

        o04 = self.places["O04"]
        ow, oh = int(o04["width"]), int(o04["height"])
        o_off7 = ffb.frame_byte_offset(o04, 7)
        o_off8 = ffb.frame_byte_offset(o04, 8)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            # 1) Standalone crowd_run_203 (real 8-bit .y4m, >2.5 GiB offset)
            crowd_solo_fm, crowd_solo_fc = td_p / "crowd_solo_fm.bin", td_p / "crowd_solo_fc.bin"
            # 2) Cross-place isolation: O04[8] -> crowd_run_203[203] with reset_prev=1
            o04_iso_fm, o04_iso_fc = td_p / "o04_iso_fm.bin", td_p / "o04_iso_fc.bin"
            crowd_iso_fm, crowd_iso_fc = td_p / "crowd_iso_fm.bin", td_p / "crowd_iso_fc.bin"
            # 3) Warm-up row with out_face_bin == "-" (O04[7] warm-up -> O04[8] real)
            o04_w_fm = td_p / "o04_warmup7_fm.bin"
            o04_after_w_fm, o04_after_w_fc = td_p / "o04_after_w_fm.bin", td_p / "o04_after_w_fc.bin"
            # 4) Reference full O04[7] -> O04[8] (both with face detection enabled)
            o04_ref7_fm, o04_ref7_fc = td_p / "o04_ref7_fm.bin", td_p / "o04_ref7_fc.bin"
            o04_ref8_fm, o04_ref8_fc = td_p / "o04_ref8_fm.bin", td_p / "o04_ref8_fc.bin"

            _run_bridge_batch(
                self.exe,
                [
                    {"place_id": "crowd_run_203", "stored_idx": 203, "path": crowd["path"], "width": cw, "height": ch, "bits": 8, "is_hdr": bool(crowd["hdr"]), "byte_offset": c_off, "reset_prev": 1, "focus_out": crowd_solo_fm, "face_out": crowd_solo_fc},
                    {"place_id": "O04", "stored_idx": 8, "path": o04["path"], "width": ow, "height": oh, "bits": 10, "is_hdr": bool(o04["hdr"]), "byte_offset": o_off8, "reset_prev": 1, "focus_out": o04_iso_fm, "face_out": o04_iso_fc},
                    {"place_id": "crowd_run_203", "stored_idx": 203, "path": crowd["path"], "width": cw, "height": ch, "bits": 8, "is_hdr": bool(crowd["hdr"]), "byte_offset": c_off, "reset_prev": 1, "focus_out": crowd_iso_fm, "face_out": crowd_iso_fc},
                    {"place_id": "O04", "stored_idx": 7, "path": o04["path"], "width": ow, "height": oh, "bits": 10, "is_hdr": bool(o04["hdr"]), "byte_offset": o_off7, "reset_prev": 1, "focus_out": o04_w_fm, "face_out": "-"},
                    {"place_id": "O04", "stored_idx": 8, "path": o04["path"], "width": ow, "height": oh, "bits": 10, "is_hdr": bool(o04["hdr"]), "byte_offset": o_off8, "reset_prev": 0, "focus_out": o04_after_w_fm, "face_out": o04_after_w_fc},
                    {"place_id": "O04", "stored_idx": 7, "path": o04["path"], "width": ow, "height": oh, "bits": 10, "is_hdr": bool(o04["hdr"]), "byte_offset": o_off7, "reset_prev": 1, "focus_out": o04_ref7_fm, "face_out": o04_ref7_fc},
                    {"place_id": "O04", "stored_idx": 8, "path": o04["path"], "width": ow, "height": oh, "bits": 10, "is_hdr": bool(o04["hdr"]), "byte_offset": o_off8, "reset_prev": 0, "focus_out": o04_ref8_fm, "face_out": o04_ref8_fc},
                ],
                td_p,
            )

            # Real Y4M sanity & exact cross-place reset_prev=1 isolation.
            self.assertEqual(crowd_solo_fm.read_bytes(), crowd_iso_fm.read_bytes(), "Cross-place reset_prev=1 leaked previous frame state into crowd_run_203!")
            self.assertEqual(crowd_solo_fc.read_bytes(), crowd_iso_fc.read_bytes(), "Cross-place crowd_run_203 FaceMask mismatch!")
            cfm = ffb.unpack_focus_map_bin(crowd_solo_fm.read_bytes(), cw, ch)
            cfc = ffb.unpack_face_mask_bin(crowd_solo_fc.read_bytes(), cw, ch)
            self.assertTrue(cfc["detector_ran"])
            self.assertGreater(int((cfm["valid"] & (cfm["confidence"] >= ffb.FOCUS_MAP_MIN_CONFIDENCE)).sum()), 100)
            self.assertTrue(np.all((cfm["flags"][cfm["valid"]] & FM_FLAG_NO_PREVIOUS) != 0))

            # Warm-up row with out_face_bin == "-" must leave no "-" artifact and yield bit-identical successor outputs.
            self.assertFalse((td_p / "-").exists(), "Bridge mistakenly created a literal '-' file!")
            self.assertEqual(o04_after_w_fm.read_bytes(), o04_ref8_fm.read_bytes(), "Warm-up FocusMap predecessor differed from full run!")
            self.assertEqual(o04_after_w_fc.read_bytes(), o04_ref8_fc.read_bytes(), "Warm-up FaceMask differed from full run!")
            ofm8 = ffb.unpack_focus_map_bin(o04_after_w_fm.read_bytes(), ow, oh)
            self.assertEqual(int((ofm8["flags"][ofm8["valid"]] & FM_FLAG_NO_PREVIOUS).sum()), 0, "O04[8] after warm-up O04[7] must have kNoPrevious unset")

    def test_08_fail_closed_invalid_inputs(self) -> None:
        w, h = 64, 64
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            bad_y = np.full((h, w), 512, dtype=np.uint16)
            bad_y[10, 10] = 1024  # strictly outside 10-bit [0..1023]
            u = np.full((h // 2, w // 2), 512, dtype=np.uint16)
            v = np.full((h // 2, w // 2), 512, dtype=np.uint16)
            bad_yuv = td_p / "bad_1024.yuv"
            _write_raw_yuv420(bad_yuv, [bad_y], [u], [v], bits=10)

            good_yuv = td_p / "good.yuv"
            _write_raw_yuv420(good_yuv, [np.full((h, w), 512, dtype=np.uint16)], [u], [v], bits=10)

            def _run_expect_fail(label: str, row_cols: Sequence[str]) -> None:
                tsv = td_p / f"bad_{label}.tsv"
                tsv.write_text("\t".join(row_cols) + "\n", encoding="utf-8")
                proc = subprocess.run(
                    [self.exe, "--run-batch", str(tsv), str(ffb.VPV_ORT_RUNTIME_DIR), str(ffb.VPV_YUNET_MODEL_PATH)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(proc.returncode, 0, f"{label}: bridge unexpectedly exited 0!")
                self.assertTrue(proc.stderr.strip(), f"{label}: bridge failed without visible stderr message!")

            _run_expect_fail(
                "sample_1024",
                ["BAD10", "0", str(bad_yuv), "0", str(w), str(h), "10", "0", "1", str(td_p / "o1.bin"), "-"],
            )
            _run_expect_fail(
                "neg_offset",
                ["NEGOFF", "0", str(good_yuv), "-1", str(w), str(h), "10", "0", "1", str(td_p / "o2.bin"), "-"],
            )
            _run_expect_fail(
                "neg_idx",
                ["NEGIDX", "-1", str(good_yuv), "0", str(w), str(h), "10", "0", "1", str(td_p / "o3.bin"), "-"],
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)
