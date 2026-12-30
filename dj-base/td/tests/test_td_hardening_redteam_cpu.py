"""test_td_hardening_redteam_cpu.py: Cross-Model Independent Red-Team Adversarial Test Suite for TD Hardening.

HARD SAFETY & SEPARATION CONSTRAINTS (Rule 3 & Rule 8):
  - Pure CPU ONLY: forces `CUDA_VISIBLE_DEVICES='-1'`, `OMP_NUM_THREADS='2'`, `MKL_NUM_THREADS='2'`,
    `cv2.setNumThreads(1)`, `torch.set_num_threads(2)`, and asserts `not torch.cuda.is_available()`.
  - Calls ONLY real production seams across `td/` and `stations/` (zero mocked physics, zero oracle-only
    ground truth, zero self-referenced truth).
  - Every protection, separation, steadiness, or quality test includes an explicit in-test naive or
    unprotected NEGATIVE CONTROL on the exact same input data proving the hazard is real.
  - Cleans up all temporary directories and verifies ZERO stray files are written into `td/cache/`.
"""
from __future__ import annotations

import copy
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Mapping
from typing import Any, Dict, List, Optional, Sequence, Tuple
from unittest import mock

_TESTS_DIR = os.path.dirname(os.path.abspath(__file__))
_TD_DIR = os.path.dirname(_TESTS_DIR)
_TD_PARENT = os.path.dirname(_TD_DIR)
if _TD_PARENT not in sys.path:
    sys.path.insert(0, _TD_PARENT)
_DJ_BASE = os.environ.get("DJ_BASE_DIR", r"D:\codex\reviews-scratch\dj-base")
if os.path.isdir(_DJ_BASE) and _DJ_BASE not in sys.path:
    sys.path.insert(0, _DJ_BASE)

import cv2
import numpy as np
import torch

from stations.blur_width import compute_blur_width
from stations.frame_fetch import fetch_frame_place as REAL_FETCH_FRAME_PLACE

from td.contracts_td import (
    AlignedDonorView,
    GrainSplitFrame,
    MissingSharedProductError,
    ShownPictureSample,
    T1FramesOutput,
    T2AlignOutput,
    T3WeightsOutput,
    load_grain_split_files,
    save_grain_split_files,
)
from td.engine_bridge import run_vp_td_engine_unchanged
from td.inputs_td import (
    SHARED_INPUT_CONTRACTS,
    SHARED_INPUT_ORDER,
    SLOT_REQUIRED_INPUTS,
    VPV_MULTIFRAME_SEPARATOR_COMMIT,
    VPV_MULTIFRAME_SPLIT_LAW_TAG,
    assert_multiframe_grain_split,
    load_inputs_contract_manifest,
)
from td.material import (
    MaterialTdSource,
    ShiftedExactMotionSource,
    _gaussian_blur_2d,
    generate_banding_gradient_sequence,
    generate_exact_motion_sequence,
    load_real_film_grain_plate,
    load_td_material_manifest,
    spoil_banding_sequence,
    spoil_exact_sequence,
    validate_build_fresh_disjoint,
)
from td.metrics_td import (
    MOTION_ERROR_SHIFT_PX,
    TD_SHEET_MAX_W,
    build_banding_contact_sheet,
    build_td_contact_sheet,
    build_ten_frame_row_sheet,
    measure_colour_apart,
    measure_grain_kept,
    measure_real_vs_invented_per_band,
    measure_shown_row_steadiness,
    plain_sharpen_matched_strength,
)
from td.pipeline_td import TdPipeline
from td.run_td import (
    build_first_table_configs,
    measure_motion_error_curve,
    run_first_table,
    run_part_a_evaluation,
    run_part_b_evaluation,
    run_single_slot_ablation,
)
from td.settings_td import load_td_registry
from td.slots_td import (
    AfterResult,
    BandLimitMap,
    CarryResult,
    CarryState,
    ChromaGridSpec,
    ChromaResult,
    EmptySlotError,
    PulseResult,
    SLOT_ORDER,
    SLOT_SPECS,
    clear_slot_handlers,
    temporary_slot_handler,
)
from td.t1_frames import run_station_t1_frames
from td.t2_align import run_station_t2_align
from td.t3_weights import run_station_t3_weights
from td.t4_detail import run_station_t4_detail
from td.t5_guards import clear_t5_guards

CPU = torch.device("cpu")
VPV_BUILD_REPO_ROOT = os.environ.get("VPV_BUILD_REPO_ROOT", r"C:\dev\vp-train2-build")


def _read_git_head_prefix(repo_root: str, length: int = 9) -> str:
    """Read short commit SHA directly from `.git` (supports normal repos and git worktrees)."""
    git_entry = os.path.join(repo_root, ".git")
    if os.path.isfile(git_entry):
        with open(git_entry, "r", encoding="utf-8") as fh:
            line = fh.read().strip()
        if not line.startswith("gitdir:"):
            raise RuntimeError(f"Unexpected .git pointer format in {git_entry}: {line!r}")
        raw_gd = line.split(":", 1)[1].strip()
        git_dir = raw_gd if os.path.isabs(raw_gd) else os.path.normpath(os.path.join(repo_root, raw_gd))
    else:
        git_dir = git_entry

    with open(os.path.join(git_dir, "HEAD"), "r", encoding="utf-8") as fh:
        ref = fh.read().strip()
    if ref.startswith("ref:"):
        rel = ref.split(":", 1)[1].strip()
        search_dirs = [git_dir]
        commondir_file = os.path.join(git_dir, "commondir")
        if os.path.isfile(commondir_file):
            with open(commondir_file, "r", encoding="utf-8") as fh:
                cd_rel = fh.read().strip()
            search_dirs.append(cd_rel if os.path.isabs(cd_rel) else os.path.normpath(os.path.join(git_dir, cd_rel)))
        for sdir in search_dirs:
            ref_file = os.path.join(sdir, *rel.split("/"))
            if os.path.isfile(ref_file):
                with open(ref_file, "r", encoding="utf-8") as fh:
                    return fh.read().strip()[:length]
            packed = os.path.join(sdir, "packed-refs")
            if os.path.isfile(packed):
                with open(packed, "r", encoding="utf-8") as fh:
                    for ln in fh:
                        if not ln.startswith("#") and ln.strip().endswith(rel):
                            return ln.split()[0][:length]
    return ref[:length]


def _list_default_td_cache_files() -> List[str]:
    default_cache_dir = os.path.join(_TD_DIR, "cache")
    found: List[str] = []
    if os.path.isdir(default_cache_dir):
        for dp, _, fns in os.walk(default_cache_dir):
            for fn in fns:
                found.append(os.path.join(dp, fn))
    found.sort()
    return found


class TestTdHardeningRedTeamCpu(unittest.TestCase):
    """Adversarial pure-CPU Red-Team tests for TD Hardening items 1..20."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._saved_env = {
            k: os.environ.get(k)
            for k in ("CUDA_VISIBLE_DEVICES", "OMP_NUM_THREADS", "MKL_NUM_THREADS")
        }
        cls._saved_cv2_threads = cv2.getNumThreads()
        cls._saved_torch_threads = torch.get_num_threads()
        cls._saved_grad_enabled = torch.is_grad_enabled()
        os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
        os.environ["OMP_NUM_THREADS"] = "2"
        os.environ["MKL_NUM_THREADS"] = "2"
        cv2.setNumThreads(1)
        torch.set_num_threads(2)
        torch.set_grad_enabled(False)

    @classmethod
    def tearDownClass(cls) -> None:
        for k, v in cls._saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        cv2.setNumThreads(cls._saved_cv2_threads)
        torch.set_num_threads(cls._saved_torch_threads)
        torch.set_grad_enabled(cls._saved_grad_enabled)

    def setUp(self) -> None:
        self.assertFalse(torch.cuda.is_available(), "CUDA must remain disabled during pure-CPU TD Red-Team tests")
        clear_t5_guards()
        clear_slot_handlers()
        self._cache_before = _list_default_td_cache_files()

    def tearDown(self) -> None:
        clear_t5_guards()
        clear_slot_handlers()
        cache_after = _list_default_td_cache_files()
        self.assertEqual(
            cache_after,
            self._cache_before,
            f"Tests must write ZERO files into default td/cache/; new files: {set(cache_after) - set(self._cache_before)}",
        )

    # ------------------------------------------------------------------
    # 1. [B1 / P0-1] Entry #23: Chroma untouched (0.0 ULP) + sheet banner stamp
    # ------------------------------------------------------------------
    def test_r01_entry23_chroma_untouched_zero_ulp_and_sheet_stamp(self) -> None:
        reg = load_td_registry()
        self.assertFalse(
            bool(reg.rules["chroma_detail"].default),
            "Entry #23: load_td_registry() default chroma_detail must be False",
        )
        _, sw_core = reg.resolve_preset("CORE")
        _, sw_eng = reg.resolve_preset("ENGINE")
        self.assertFalse(bool(sw_core["chroma_detail"]), "Entry #23: CORE preset chroma_detail must be False")
        self.assertFalse(bool(sw_eng["chroma_detail"]), "Entry #23: ENGINE preset chroma_detail must be False")

        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=15,
            seed=4101,
            params={"dx_4k": 0.45, "dy_4k": 0.25},
        )
        b_known = spoil_exact_sequence(
            seq, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0
        )
        cur_idx = 8
        film_uv_known = b_known.split_frames[cur_idx].film_uv.to(CPU)

        # Negative control: 1-LSB chroma mutation MUST be caught by torch.equal!
        mutated_uv = film_uv_known.clone()
        mutated_uv[0, 10, 10] += 1.0
        self.assertFalse(
            torch.equal(mutated_uv, film_uv_known),
            "Negative control failed: 1-LSB chroma mutation must violate bit-exact torch.equal",
        )

        # Fail-closed guard: chroma_detail=True with luma-only split (clean_uv=None) MUST raise MissingSharedProductError
        # (forbidding raw unseparated film_uv fallback blending in t2_align.py / t4_detail.py).
        b_luma_only = copy.deepcopy(b_known)
        for sf in b_luma_only.split_frames:
            sf.clean_uv = None
            sf.grain_uv = None
        src_luma_only = MaterialTdSource(b_luma_only, device=CPU)
        pipe = TdPipeline(registry=reg, device=CPU)
        with self.assertRaises(MissingSharedProductError):
            pipe.run(
                src_luma_only,
                cur_idx,
                preset="CORE",
                overrides={"chroma_detail": True, "motion_source": "exact"},
            )

        # Contact sheets MUST visibly stamp "colour not processed" in the PNG banner AND return colour_note metadata!
        with tempfile.TemporaryDirectory(prefix="td_r01_sheets_") as tmpd:
            orig_y, orig_uv = seq.orig_frames[cur_idx]
            sp_y = b_known.split_frames[cur_idx].film_y
            sp_uv = b_known.split_frames[cur_idx].film_uv
            out_core0 = pipe.run(src_luma_only, cur_idx, preset="CORE", overrides={"motion_source": "exact"})
            sharp_y, sharp_alpha = plain_sharpen_matched_strength(sp_y, out_core0.out_y)

            td_png_stamp = os.path.join(tmpd, "td_stamp.png")
            td_png_empty = os.path.join(tmpd, "td_empty.png")
            meta_td = build_td_contact_sheet(
                spoiled_yu=(sp_y, sp_uv),
                off_yu=(sp_y, sp_uv),
                core_yu=(out_core0.out_y, out_core0.out_uv),
                plain_sharp_yu=(sharp_y, sp_uv),
                orig_yu=(orig_y, orig_uv),
                regions=seq.regions,
                out_path=td_png_stamp,
                title="R01 TD SHEET",
                sharp_alpha=sharp_alpha,
            )
            meta_td_empty = build_td_contact_sheet(
                spoiled_yu=(sp_y, sp_uv),
                off_yu=(sp_y, sp_uv),
                core_yu=(out_core0.out_y, out_core0.out_uv),
                plain_sharp_yu=(sharp_y, sp_uv),
                orig_yu=(orig_y, orig_uv),
                regions=seq.regions,
                out_path=td_png_empty,
                title="R01 TD SHEET",
                sharp_alpha=sharp_alpha,
                colour_note="",
            )
            self.assertEqual(meta_td.get("colour_note"), "colour not processed")
            self.assertEqual(meta_td_empty.get("colour_note"), "")
            im_td = cv2.imread(td_png_stamp)
            im_td_empty = cv2.imread(td_png_empty)
            self.assertIsNotNone(im_td)
            self.assertIsNotNone(im_td_empty)
            dh_td = im_td.shape[0] - im_td_empty.shape[0]
            self.assertGreaterEqual(dh_td, 0)
            banner_td = im_td[: 95 + dh_td, :, :]
            banner_td_empty = im_td_empty[:95, :, :]
            self.assertGreater(
                int((banner_td > 80).sum()),
                int((banner_td_empty > 80).sum()) + 80,
                "build_td_contact_sheet must visibly draw 'colour not processed' text pixels in the banner!",
            )

            bd_png_stamp = os.path.join(tmpd, "bd_stamp.png")
            bd_png_empty = os.path.join(tmpd, "bd_empty.png")
            meta_bd = build_banding_contact_sheet(
                spoiled_yu=(b_known.split_frames[cur_idx].clean_y, sp_uv),
                cand_yu=(out_core0.clean_out_y, out_core0.out_uv),
                orig_yu=(orig_y, orig_uv),
                out_path=bd_png_stamp,
                title="R01 BANDING SHEET",
                source_bits=10,
            )
            meta_bd_empty = build_banding_contact_sheet(
                spoiled_yu=(b_known.split_frames[cur_idx].clean_y, sp_uv),
                cand_yu=(out_core0.clean_out_y, out_core0.out_uv),
                orig_yu=(orig_y, orig_uv),
                out_path=bd_png_empty,
                title="R01 BANDING SHEET",
                source_bits=10,
                colour_note="",
            )
            self.assertEqual(meta_bd.get("colour_note"), "colour not processed")
            self.assertEqual(meta_bd_empty.get("colour_note"), "")
            im_bd = cv2.imread(bd_png_stamp)
            im_bd_empty = cv2.imread(bd_png_empty)
            self.assertIsNotNone(im_bd)
            self.assertIsNotNone(im_bd_empty)
            dh_bd = im_bd.shape[0] - im_bd_empty.shape[0]
            self.assertGreaterEqual(dh_bd, 0)
            banner_bd = im_bd[: 85 + dh_bd, :, :]
            banner_bd_empty = im_bd_empty[:85, :, :]
            self.assertGreater(
                int((banner_bd > 80).sum()),
                int((banner_bd_empty > 80).sum()) + 80,
                "build_banding_contact_sheet must visibly draw 'colour not processed' text pixels in the banner!",
            )

        # Build real multi-frame luma-only split for MAIN column (`vpv_multiframe`) alongside `grain_known` SIDE column
        from td.grain_split_bridge import run_vpv_multiframe_grain_split

        frames_yu = [(sf.film_y, sf.film_uv) for sf in b_known.split_frames]
        mf_splits = run_vpv_multiframe_grain_split(
            frames_yu,
            seq.exact_flows_half[0],
            source_bits=10,
            source_hz=24.0,
            max_back=8,
            max_ahead=4,
        )
        b_mf = copy.deepcopy(b_known)
        b_mf.split_frames = list(mf_splits)

        src_known = MaterialTdSource(b_known, device=CPU)
        src_mf = MaterialTdSource(b_mf, device=CPU)

        # Direct 0.0 ULP checks across OFF, CORE (mean_3, mean_12, engine_3), and ENGINE on BOTH sources
        direct_cases: List[Tuple[str, str, Dict[str, Any]]] = [
            ("OFF", "OFF", {}),
            ("mean_3", "CORE", {"motion_source": "exact", "weight_mode": "mean", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
            ("mean_12", "CORE", {"motion_source": "exact", "weight_mode": "mean", "neighbour_n": 12, "max_back": 8, "max_ahead": 4}),
            ("engine_3", "CORE", {"motion_source": "exact", "weight_mode": "engine", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
            ("ENGINE", "ENGINE", {"motion_source": "exact", "max_back": 8, "max_ahead": 6, "neighbour_n": 14}),
        ]
        for col_name, src_cur in (("vpv_multiframe", src_mf), ("grain_known", src_known)):
            _, exp_film_uv, _ = src_cur.frame(cur_idx)
            for lbl, preset_name, ov in direct_cases:
                out = pipe.run(src_cur, cur_idx, preset=preset_name, overrides=ov)
                self.assertTrue(
                    torch.equal(out.out_uv, exp_film_uv),
                    f"Chroma was modified (non-zero ULP) for {lbl} on column {col_name}!",
                )
                if out.t4 is not None:
                    self.assertEqual(
                        float(out.t4.detail_delta_uv.abs().max()),
                        0.0,
                        f"t4.detail_delta_uv must be exact 0.0 for {lbl} on {col_name}",
                    )

        # Verify ALL rows & frames executed inside `run_first_table` preserve `out_uv == film_uv` (0.0 ULP)
        orig_run = TdPipeline.run
        checked_calls = 0

        def _spy_pipe_run(pipe_self: TdPipeline, source_arg: Any, cur_arg: int, *args: Any, **kwargs: Any) -> Any:
            nonlocal checked_calls
            res_out = orig_run(pipe_self, source_arg, cur_arg, *args, **kwargs)
            _, ref_uv, _ = source_arg.frame(int(cur_arg))
            self.assertTrue(
                torch.equal(res_out.out_uv, ref_uv.to(res_out.out_uv.device)),
                f"run_first_table violated 0.0 ULP chroma invariance at frame {cur_arg} (preset={res_out.preset})",
            )
            checked_calls += 1
            return res_out

        with tempfile.TemporaryDirectory(prefix="td_r01_ft_") as ft_dir:
            with mock.patch.object(TdPipeline, "run", autospec=True, side_effect=_spy_pipe_run):
                ft = run_first_table(
                    {
                        "vpv_multiframe": [{"source": src_mf, "cur_idx": cur_idx, "scene_id": "r01_pan"}],
                        "grain_known": [{"source": src_known, "cur_idx": cur_idx, "scene_id": "r01_pan"}],
                    },
                    motion_sources=("exact",),
                    include_motion_curve=False,
                    out_dir=ft_dir,
                    run_tag="r01_ft",
                    device=CPU,
                    make_sheets=False,
                    use_cache=False,
                )
            self.assertGreater(checked_calls, 0)
            orig_uv_cur = seq.orig_frames[cur_idx][1].to(CPU)
            exp_col = measure_colour_apart(film_uv_known, film_uv_known, orig_uv_cur)
            self.assertGreaterEqual(len(ft["rows"]), len(build_first_table_configs()) * 4)
            for row in ft["rows"]:
                self.assertAlmostEqual(row["chroma_U_mae"], exp_col["U"]["mae"], places=6)
                self.assertAlmostEqual(row["chroma_V_mae"], exp_col["V"]["mae"], places=6)

    # ------------------------------------------------------------------
    # 2. [B2 / P0-2] Real VP-V Multi-Frame GrainLevel.h C++ Bridge Physics & Anti-Spoof
    # ------------------------------------------------------------------
    def test_r02_real_vpv_multiframe_grainlevel_bridge_physics_and_antispoof_cpp_bridge(self) -> None:
        actual_vpv_head = _read_git_head_prefix(VPV_BUILD_REPO_ROOT, length=9)
        self.assertEqual(actual_vpv_head, "985feb71c")

        # Anti-spoof pre-check on assert_multiframe_grain_split: a relabeled known_paired or wrong-commit frame
        # MUST raise MissingSharedProductError loudly (never pass on string tag alone!).
        dummy_y = torch.full((64, 96), 512.0, dtype=torch.float32)
        dummy_uv = torch.full((2, 32, 48), 512.0, dtype=torch.float32)
        spoof_wrong_commit = GrainSplitFrame(
            frame_idx=3,
            film_y=dummy_y,
            film_uv=dummy_uv,
            clean_y=dummy_y.clone(),
            grain_y=torch.zeros_like(dummy_y),
            clean_uv=None,
            grain_uv=None,
            separator_tag="vpv_multiframe_8back_4ahead",
            split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
            separator_commit="deadbeef9",
        )
        with self.assertRaises(MissingSharedProductError):
            assert_multiframe_grain_split(spoof_wrong_commit)

        from td.grain_split_bridge import (
            VPV_PRODUCT_COMMIT,
            run_vpv_multiframe_grain_split,
            run_vpv_singleframe_grain_split_for_negative_control,
        )

        self.assertEqual(VPV_PRODUCT_COMMIT, actual_vpv_head)

        # Build 15-frame static scene (128x192 -> 96 16x16 blocks, abundant flat mid-gray tiles for NLF_s/NLF_t/PSD
        # plus static fine high-frequency sine grating + crisp lettering text, ZERO motion)
        H4, W4 = 128, 192
        H, W = H4 // 2, W4 // 2
        yy, xx = np.meshgrid(np.arange(H4, dtype=np.float32), np.arange(W4, dtype=np.float32), indexing="ij")
        gt_np = np.full((H4, W4), 512.0, dtype=np.float32)

        # Static fine high-frequency sine grating patch (amplitude comparable to 35mm grain sigma so single-frame
        # Wiener share f = clamp(1 - 2*N/e3x3) attenuates it heavily while 13-frame temporal GrainLevel preserves it)
        sy0, sy1, sx0, sx1 = 16, 64, 16, 88
        gx_p = xx[sy0:sy1, sx0:sx1]
        gy_p = yy[sy0:sy1, sx0:sx1]
        sine_patch = (
            18.0 * np.sin(2.0 * math.pi * gx_p / 3.0) * np.cos(2.0 * math.pi * gy_p / 3.5)
            + 12.0 * np.sin(2.0 * math.pi * (gx_p + gy_p) / 2.6)
        )
        gt_np[sy0:sy1, sx0:sx1] = 512.0 + sine_patch

        # Static crisp fine lettering patch
        ty0, ty1, tx0, tx1 = 16, 64, 96, 176
        txt_u8 = np.full((ty1 - ty0, tx1 - tx0), 128, dtype=np.uint8)
        cv2.putText(txt_u8, "VPV MF", (4, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.48, 146, 1, cv2.LINE_AA)
        cv2.putText(txt_u8, "012345", (4, 38), cv2.FONT_HERSHEY_SIMPLEX, 0.45, 110, 1, cv2.LINE_AA)
        gt_np[ty0:ty1, tx0:tx1] = txt_u8.astype(np.float32) * 4.0

        gt_clean_y = torch.from_numpy(gt_np.copy())
        uv_mid = torch.full((2, H, W), 512.0, dtype=torch.float32)
        struct_mask = torch.zeros((H4, W4), dtype=torch.bool)
        struct_mask[sy0:sy1, sx0:sx1] = True
        struct_mask[ty0:ty1, tx0:tx1] = True

        # Add temporally independent real 35mm film grain plates per frame (sigma=12.0 10-bit codes)
        n_frames = 15
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        grain_plates: List[torch.Tensor] = []
        for fi in range(n_frames):
            gy_i, guv_i, prov_i = load_real_film_grain_plate(
                H4, W4, sigma_10bit=12.0, frame_idx=fi, seed=6100 + fi * 137, split="build"
            )
            self.assertEqual(prov_i["kind"], "real_35mm_film_plate")
            grain_plates.append(gy_i)
            fy_i = (gt_clean_y + gy_i).clamp(0.0, 1023.0)
            fuv_i = (uv_mid + guv_i).clamp(0.0, 1023.0)
            frames_yu.append((fy_i, fuv_i))

        # Confirm temporal independence of per-frame real 35mm grain realizations
        g_a = grain_plates[7].reshape(-1)
        g_b = grain_plates[8].reshape(-1)
        corr_78 = float(((g_a - g_a.mean()) * (g_b - g_b.mean())).sum() / (g_a.norm() * g_b.norm()))
        self.assertLess(abs(corr_78), 0.20, "Adjacent frames must carry temporally independent grain plates")

        zero_flow = torch.zeros((2, H, W), dtype=torch.float32)
        zero_flows_half = {k: (zero_flow.clone(), zero_flow.clone()) for k in range(n_frames - 1)}

        mf_splits = run_vpv_multiframe_grain_split(
            frames_yu,
            zero_flows_half,
            source_bits=10,
            source_hz=24.0,
            max_back=8,
            max_ahead=4,
        )
        self.assertEqual(len(mf_splits), n_frames)

        # On a 15-frame sequence (0..14), t=8 has full 8 back (0..7) + 4 ahead (9..12) = 12 neighbours
        # (and t=7 has 7 available back 0..6 + 4 ahead 8..11 = 11 neighbours).
        for check_t, exp_nb in ((8, 12), (7, 11)):
            sp_t = mf_splits[check_t]
            self.assertIsNone(sp_t.clean_uv, "VP-V multi-frame separator must be strictly luma-only (clean_uv=None)")
            self.assertIsNone(sp_t.grain_uv, "VP-V multi-frame separator must be strictly luma-only (grain_uv=None)")
            self.assertEqual(sp_t.separator_commit, actual_vpv_head)
            self.assertEqual(sp_t.law_version, 5)
            sep_mode = str(sp_t.separator_mode)
            self.assertTrue(bool(sep_mode.strip()))
            self.assertNotIn(sep_mode.lower(), ("singleframe", "single-frame", "single_frame"))
            self.assertEqual(int(sp_t.neighbours_used), exp_nb)
            self.assertGreater(float(sp_t.mean_keff), 2.0)
            self.assertEqual(int(sp_t.nonfinite_pixels), 0)
            self.assertIsInstance(sp_t.fallback_pixels, int)
            self.assertGreaterEqual(int(sp_t.fallback_pixels), 0)
            self.assertIsInstance(sp_t.dropped_repeat, bool)
            self.assertIsInstance(sp_t.psd_white, bool)
            recon_err = float((sp_t.clean_y + sp_t.grain_y - sp_t.film_y).abs().max())
            self.assertLessEqual(recon_err, 1e-3, f"clean_y + grain_y != film_y (max err={recon_err})")
            assert_multiframe_grain_split(sp_t)

        # Real physics discrimination vs single-frame GrainSplit.h negative control on the EXACT same noisy frames
        sf_splits = run_vpv_singleframe_grain_split_for_negative_control(frames_yu, source_bits=10)
        for eval_t in (7, 8):
            sp_mf = mf_splits[eval_t]
            sp_sf = sf_splits[eval_t]

            mae_mf = float((sp_mf.clean_y - gt_clean_y).abs()[struct_mask].mean())
            mae_sf = float((sp_sf.clean_y - gt_clean_y).abs()[struct_mask].mean())
            rmse_mf = float(torch.sqrt(((sp_mf.clean_y - gt_clean_y)[struct_mask] ** 2).mean()))
            rmse_sf = float(torch.sqrt(((sp_sf.clean_y - gt_clean_y)[struct_mask] ** 2).mean()))
            self.assertLess(
                mae_mf,
                mae_sf * 0.90,
                f"Multi-frame GrainLevel.h MAE ({mae_mf:.3f}) must beat single-frame GrainSplit.h ({mae_sf:.3f})",
            )
            self.assertLess(
                rmse_mf,
                rmse_sf * 0.90,
                f"Multi-frame GrainLevel.h RMSE ({rmse_mf:.3f}) must beat single-frame GrainSplit.h ({rmse_sf:.3f})",
            )

            # Static structure leak into grain_y: correlation/projection of grain_y against true static fine pattern
            gt_struct_zero_mean = (gt_clean_y - 512.0)[struct_mask]
            leak_mf = abs(float((sp_mf.grain_y[struct_mask] * gt_struct_zero_mean).mean()))
            leak_sf = abs(float((sp_sf.grain_y[struct_mask] * gt_struct_zero_mean).mean()))
            self.assertLess(
                leak_mf,
                leak_sf * 0.85,
                f"Multi-frame static structure leak into grain_y ({leak_mf:.3f}) must be lower than single-frame ({leak_sf:.3f})",
            )

            # Single-frame output MUST be rejected loudly by assert_multiframe_grain_split AND TdPipeline.run!
            with self.assertRaises(MissingSharedProductError):
                assert_multiframe_grain_split(sp_sf)

        seq_wrap = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=H4, width=W4, n_frames=n_frames, seed=6199, params={"dx_4k": 0.0, "dy_4k": 0.0}
        )
        b_sf_wrap = spoil_exact_sequence(seq_wrap, soften_sigma_px=0.5, grain_mode="clean_only")
        b_sf_wrap.split_frames = list(sf_splits)
        with self.assertRaises(MissingSharedProductError):
            TdPipeline(device=CPU).run(
                MaterialTdSource(b_sf_wrap, device=CPU),
                8,
                preset="CORE",
                overrides={"motion_source": "exact"},
            )

        # Comprehensive anti-spoof gate tests on assert_multiframe_grain_split
        valid_sp = mf_splits[8]
        assert_multiframe_grain_split(valid_sp)

        def _mut(attr: str, val: Any) -> GrainSplitFrame:
            c = copy.deepcopy(valid_sp)
            setattr(c, attr, val)
            return c

        antispoof_invalid_cases = [
            ("wrong_commit", _mut("separator_commit", "deadbeef9")),
            ("empty_commit", _mut("separator_commit", "")),
            ("mode_SingleFrame", _mut("separator_mode", "SingleFrame")),
            ("mode_single_dash", _mut("separator_mode", "single-frame")),
            ("mode_empty", _mut("separator_mode", "")),
            ("zero_neighbours", _mut("neighbours_used", 0)),
            ("non_null_clean_uv", _mut("clean_uv", valid_sp.film_uv.clone())),
            ("non_null_grain_uv", _mut("grain_uv", torch.zeros_like(valid_sp.film_uv))),
        ]
        for case_lbl, bad_sp in antispoof_invalid_cases:
            with self.assertRaises(MissingSharedProductError, msg=f"Anti-spoof failed to reject {case_lbl}"):
                assert_multiframe_grain_split(bad_sp)

        # Relabeled known_paired without real neighbours_used > 0 / separator_mode / exact commit -> MUST reject!
        b_kp = spoil_exact_sequence(seq_wrap, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        relabeled_kp = copy.deepcopy(b_kp.split_frames[8])
        relabeled_kp.separator_tag = "vpv_multiframe_8back_4ahead"
        relabeled_kp.split_law = VPV_MULTIFRAME_SPLIT_LAW_TAG
        relabeled_kp.clean_uv = None
        relabeled_kp.grain_uv = None
        with self.assertRaises(MissingSharedProductError):
            assert_multiframe_grain_split(relabeled_kp)

        # Look-ahead configurability on center frame t=9 of the 15-frame sequence for k in (4, 2, 0)
        for k_ahead in (4, 2, 0):
            splits_k = run_vpv_multiframe_grain_split(
                frames_yu,
                zero_flows_half,
                source_bits=10,
                source_hz=24.0,
                max_back=8,
                max_ahead=k_ahead,
            )
            self.assertEqual(
                int(splits_k[9].neighbours_used),
                8 + k_ahead,
                f"Expected 8 + {k_ahead} = {8 + k_ahead} neighbours at t=9 for max_ahead={k_ahead}",
            )

        # M19: Non-zero motion (dx=1.5, dy=0.5 4K px/frame) multi-frame test beating single-frame negative control!
        dx_m, dy_m = 1.5, 0.5
        mot_gt_y: List[torch.Tensor] = []
        mot_frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for fi in range(n_frames):
            sx_m = xx - dx_m * float(fi)
            sy_m = yy - dy_m * float(fi)
            clean_m = np.full((H4, W4), 512.0, dtype=np.float32)
            # Band-limited moving texture patch that stays strictly inside the frame across all 15 frames
            pat_m = (
                18.0 * np.sin(2.0 * math.pi * sx_m / 3.2) * np.cos(2.0 * math.pi * sy_m / 3.6)
                + 12.0 * np.sin(2.0 * math.pi * (sx_m + sy_m) / 2.8)
            ).astype(np.float32)
            in_box = (sx_m >= 16.0) & (sx_m < 144.0) & (sy_m >= 16.0) & (sy_m < 104.0)
            clean_m[in_box] = 512.0 + pat_m[in_box]
            gt_t = torch.from_numpy(clean_m)
            mot_gt_y.append(gt_t)
            gy_m, guv_m, _ = load_real_film_grain_plate(
                H4, W4, sigma_10bit=12.0, frame_idx=fi, seed=6200 + fi * 137, split="build"
            )
            mot_frames_yu.append(((gt_t + gy_m).clamp(0.0, 1023.0), (uv_mid + guv_m).clamp(0.0, 1023.0)))

        fwd_m = torch.zeros((2, H, W), dtype=torch.float32)
        fwd_m[0].fill_(dx_m * 0.5)
        fwd_m[1].fill_(dy_m * 0.5)
        bwd_m = -fwd_m
        mot_flows_half = {k: (fwd_m.clone(), bwd_m.clone()) for k in range(n_frames - 1)}

        mot_mf = run_vpv_multiframe_grain_split(
            mot_frames_yu, mot_flows_half, source_bits=10, source_hz=24.0, max_back=8, max_ahead=4
        )
        mot_sf = run_vpv_singleframe_grain_split_for_negative_control(mot_frames_yu, source_bits=10)
        sp_mot_mf = mot_mf[8]
        sp_mot_sf = mot_sf[8]
        self.assertEqual(sp_mot_mf.law_version, 5)
        self.assertEqual(int(sp_mot_mf.neighbours_used), 12)
        self.assertEqual(int(sp_mot_mf.nonfinite_pixels), 0)
        self.assertGreater(float(sp_mot_mf.mean_keff), 2.0)
        sx8 = xx - dx_m * 8.0
        sy8 = yy - dy_m * 8.0
        mot_mask = torch.from_numpy((sx8 >= 24.0) & (sx8 < 136.0) & (sy8 >= 24.0) & (sy8 < 96.0))
        mae_mot_mf = float((sp_mot_mf.clean_y - mot_gt_y[8]).abs()[mot_mask].mean())
        mae_mot_sf = float((sp_mot_sf.clean_y - mot_gt_y[8]).abs()[mot_mask].mean())
        self.assertLess(
            mae_mot_mf,
            mae_mot_sf * 0.90,
            f"Non-zero motion (1.5, 0.5) multi-frame MAE ({mae_mot_mf:.3f}) must beat single-frame ({mae_mot_sf:.3f})",
        )

        # M19: TDG2 cut-reset isolation at frame 7 (cuts=[7]) prevents cross-cut temporal contamination!
        cut_frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        scene_a_clean = torch.full((H4, W4), 680.0, dtype=torch.float32) + 20.0 * torch.from_numpy(
            np.sin(2.0 * math.pi * xx / 3.0).astype(np.float32)
        )
        scene_b_clean = torch.full((H4, W4), 320.0, dtype=torch.float32) + 20.0 * torch.from_numpy(
            np.cos(2.0 * math.pi * yy / 3.0).astype(np.float32)
        )
        for fi in range(n_frames):
            base_c = scene_a_clean if fi < 7 else scene_b_clean
            gy_c, guv_c, _ = load_real_film_grain_plate(
                H4, W4, sigma_10bit=10.0, frame_idx=fi, seed=6300 + fi * 97, split="build"
            )
            cut_frames_yu.append(((base_c + gy_c).clamp(0.0, 1023.0), (uv_mid + guv_c).clamp(0.0, 1023.0)))

        splits_with_cut = run_vpv_multiframe_grain_split(
            cut_frames_yu, zero_flows_half, source_bits=10, source_hz=24.0, max_back=8, max_ahead=4, cuts=[7]
        )
        splits_no_cut = run_vpv_multiframe_grain_split(
            cut_frames_yu, zero_flows_half, source_bits=10, source_hz=24.0, max_back=8, max_ahead=4, cuts=[]
        )
        self.assertEqual(int(splits_with_cut[7].back_frames), 0, "Cut at frame 7 must reset back history (back_frames == 0)!")
        self.assertEqual(int(splits_with_cut[6].ahead_frames), 0, "Cut at frame 7 must prevent frame 6 from using ahead frames!")
        self.assertGreater(int(splits_no_cut[7].back_frames), 0, "Negative control: cuts=[] pulls pre-cut back frames at t=7")
        self.assertEqual(int(splits_with_cut[7].nonfinite_pixels), 0)
        cut_err_f7 = float((splits_with_cut[7].clean_y - scene_b_clean).abs().mean())
        nocut_err_f7 = float((splits_no_cut[7].clean_y - scene_b_clean).abs().mean())
        self.assertLess(
            cut_err_f7,
            nocut_err_f7,
            f"TDG2 cuts=[7] error at cut frame 7 ({cut_err_f7:.3f}) must beat un-isolated cuts=[] ({nocut_err_f7:.3f})",
        )

    # ------------------------------------------------------------------
    # 3. [B3 / P0-3] Stateful ENGINE Sequence Ramps & Warm H-Cells C++ Bridge
    # ------------------------------------------------------------------
    def test_r03_engine_stateful_sequence_ramps_and_warm_hcells_cpp_bridge(self) -> None:
        reg = load_td_registry()
        _, sw_eng_default = reg.resolve_preset("ENGINE")
        self.assertIn("engine_donor_ramps", reg.rules, "settings_td.json must define engine_donor_ramps")
        self.assertTrue(
            bool(sw_eng_default["engine_donor_ramps"]),
            "resolve_preset('ENGINE') must enable engine_donor_ramps == True by default!",
        )

        from td.engine_bridge import run_vp_td_engine_sequence

        # 8-frame textured panning scene spoiled with libx264 poor (gop=8 -> frame 0 is sharp I-frame peak,
        # frames 1..7 are P/B non-reference frames so donor 0 stays locked across frames 1..7 and H-cells warm up!)
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=8,
            seed=4303,
            params={"dx_4k": 0.35, "dy_4k": 0.20},
        )
        bundle = spoil_exact_sequence(
            seq,
            soften_sigma_px=0.8,
            codec="libx264",
            bitrate_tier="poor",
            gop=8,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=6.0,
        )
        qual_map: Dict[int, Dict[str, Any]] = {}
        for fi in range(8):
            if fi == 0:
                qual_map[fi] = {"role": "peak", "score": 0.96}
            else:
                qual_map[fi] = {"role": "non_reference", "score": 0.42}
        src = MaterialTdSource(bundle, frame_qualities=qual_map, device=CPU)

        _, sw_engine = reg.resolve_preset("ENGINE", overrides={"motion_source": "exact"})
        self.assertTrue(bool(sw_engine["engine_donor_ramps"]))

        seq_outs = run_vp_td_engine_sequence(src, list(range(8)), sw_engine, CPU)
        self.assertEqual(len(seq_outs), 8)

        for fi, (_oy, _ouv, _cy, diag_i) in enumerate(seq_outs):
            self.assertTrue(
                bool(diag_i["enable_donor_ramps"]),
                f"Frame {fi} diagnostics must report enable_donor_ramps == True",
            )

        # Frame 0 / 1 join cold with ramp < 1.0; late frames t=5,6,7 ramp up toward 1.0
        ramps_f0 = [float(d["ramp"]) for d in seq_outs[0][3]["chosen_donors"] if "ramp" in d]
        ramps_f1 = [float(d["ramp"]) for d in seq_outs[1][3]["chosen_donors"] if "ramp" in d]
        self.assertGreater(len(ramps_f0), 0)
        self.assertGreater(len(ramps_f1), 0)
        self.assertTrue(all(r < 1.0 for r in ramps_f0), f"Frame 0 cold join ramps must be < 1.0, got {ramps_f0}")
        max_early_ramp = max(max(ramps_f0), min(ramps_f1))
        self.assertLess(max_early_ramp, 1.0)

        for late_t in (5, 6, 7):
            diag_late = seq_outs[late_t][3]
            ramps_late = [float(d["ramp"]) for d in diag_late["chosen_donors"] if not d.get("leaving", False)]
            self.assertGreater(len(ramps_late), 0)
            self.assertGreater(
                max(ramps_late),
                max(ramps_f0),
                f"Continuous ramp at t={late_t} ({ramps_late}) must rise above frame 0 cold ramp ({ramps_f0})",
            )
            self.assertGreaterEqual(max(ramps_late), 0.99, f"Held donor ramp at t={late_t} must reach ~1.0, got {ramps_late}")
            self.assertGreater(
                int(diag_late["h_cells_with_seq"]),
                0,
                f"h_cells_with_seq must persist > 0 at t={late_t}",
            )

        # Cold single-frame negative controls at t=6 and t=7 (no prior Memory::ramps / Memory::hcells!)
        for eval_t in (6, 7):
            cold_seq = run_vp_td_engine_sequence(src, [eval_t], sw_engine, CPU)
            _, _, clean_cold_seq, diag_cold_seq = cold_seq[0]
            t1_cold = run_station_t1_frames(src, eval_t, sw_engine)
            _, _, clean_cold_single, diag_cold_single = run_vp_td_engine_unchanged(src, eval_t, t1_cold, sw_engine, CPU)

            cold_ramps_seq = [float(d["ramp"]) for d in diag_cold_seq["chosen_donors"]]
            cold_ramps_single = [float(d["ramp"]) for d in diag_cold_single["chosen_donors"]]
            self.assertGreater(len(cold_ramps_seq), 0)
            self.assertTrue(
                all(r < 1.0 for r in cold_ramps_seq),
                f"Cold single-frame [t={eval_t}] must start at 1/effectiveFadeFrames < 1.0, got {cold_ramps_seq}",
            )
            self.assertTrue(
                all(r < 1.0 for r in cold_ramps_single),
                f"Cold run_vp_td_engine_unchanged(t={eval_t}) must start cold < 1.0, got {cold_ramps_single}",
            )

            clean_warm = seq_outs[eval_t][2]
            diff_vs_cold_seq = float((clean_warm.float() - clean_cold_seq.float()).abs().mean())
            diff_vs_cold_single = float((clean_warm.float() - clean_cold_single.float()).abs().mean())
            self.assertGreater(
                diff_vs_cold_seq,
                1e-3,
                f"Stateful warm output at t={eval_t} did not differ from cold single-frame sequence run ({diff_vs_cold_seq})!",
            )
            self.assertGreater(
                diff_vs_cold_single,
                1e-3,
                f"Stateful warm output at t={eval_t} did not differ from cold single-frame run ({diff_vs_cold_single})!",
            )

        # M19: Scene cut reset (cuts=(4,)) in run_vp_td_engine_sequence resets donor ramps cold (< 1.0) right after cut!
        src_cut4 = MaterialTdSource(bundle, cuts=(4,), frame_qualities=qual_map, device=CPU)
        cut_outs = run_vp_td_engine_sequence(src_cut4, list(range(8)), sw_engine, CPU)
        diag_cut4 = cut_outs[4][3]
        diag_uncut4 = seq_outs[4][3]
        cut4_donors = list(diag_cut4["chosen_donors"])
        self.assertGreater(len(cut4_donors), 0, "Expected post-cut ahead donors at cut frame 4")
        self.assertTrue(
            all(int(d["frame_idx"]) >= 4 for d in cut4_donors),
            f"Scene cut at frame 4 must never borrow pre-cut donors, got {cut4_donors}",
        )
        ramps_cut4 = [float(d["ramp"]) for d in cut4_donors if "ramp" in d]
        ramps_uncut4 = [float(d["ramp"]) for d in diag_uncut4["chosen_donors"] if "ramp" in d]
        self.assertGreater(len(ramps_cut4), 0)
        self.assertTrue(
            all(r < 1.0 for r in ramps_cut4),
            f"Donor ramps right after scene cut at frame 4 must reset cold (< 1.0), got {ramps_cut4}",
        )
        self.assertGreater(
            max(ramps_uncut4),
            max(ramps_cut4),
            f"Continuous uncut ramp at frame 4 ({ramps_uncut4}) must exceed cut-reset ramp ({ramps_cut4})",
        )

    # ------------------------------------------------------------------
    # 4. [B6 / P0-4] Entry #28: Look-Ahead Value Sweep (4, 3, 2, 1, 0 ahead, 8 back each)
    # ------------------------------------------------------------------
    def test_r04_entry28_lookahead_value_sweep_4_3_2_1_0(self) -> None:
        cfgs = build_first_table_configs()
        cfg_by_label: Dict[str, Tuple[str, Dict[str, Any]]] = {lbl: (pr, dict(ov)) for lbl, pr, ov in cfgs}
        for req_lbl in (
            "mean_3",
            "mean_12",
            "engine_3",
            "ENGINE",
            "mean_8b_4a",
            "mean_8b_3a",
            "mean_8b_2a",
            "mean_8b_1a",
            "mean_8b_0a",
        ):
            self.assertIn(req_lbl, cfg_by_label, f"build_first_table_configs() missing required column {req_lbl!r}")

        # 15-frame sequence (0..14) with sharp keyframe ahead at frame 11 so future frames carry complementary detail
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=15,
            seed=4404,
            params={"dx_4k": 0.45, "dy_4k": 0.25},
        )
        bundle = spoil_exact_sequence(
            seq,
            soften_sigma_px=0.9,
            codec="libx264",
            bitrate_tier="poor",
            gop=11,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=5.0,
        )
        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(device=CPU)
        cur_idx = 9

        outs_by_k = {}
        for k_ahead in (4, 3, 2, 1, 0):
            lbl = f"mean_8b_{k_ahead}a"
            preset_k, ov_k = cfg_by_label[lbl]
            out_k = pipe.run(src, cur_idx, preset=preset_k, overrides={**ov_k, "motion_source": "exact"})
            outs_by_k[k_ahead] = out_k
            t1_k = out_k.t1
            self.assertIsNotNone(t1_k)
            self.assertEqual(t1_k.eff_max_back, 8)
            self.assertEqual(t1_k.eff_max_ahead, k_ahead)
            exp_set = set(range(cur_idx - 8, cur_idx)) | set(range(cur_idx + 1, cur_idx + 1 + k_ahead))
            self.assertEqual(len(t1_k.selected_donors), 8 + k_ahead)
            self.assertEqual(set(t1_k.selected_donors), exp_set)
            if k_ahead == 0:
                self.assertTrue(
                    all(d < cur_idx for d in t1_k.selected_donors),
                    f"mean_8b_0a must use ZERO future frames, got {t1_k.selected_donors}",
                )

        # Negative control: mean_8b_4a vs mean_8b_0a differ measurably in both donor sets and output luma
        self.assertNotEqual(set(outs_by_k[4].selected_donors), set(outs_by_k[0].selected_donors))
        luma_diff = float((outs_by_k[4].out_y - outs_by_k[0].out_y).abs().mean())
        self.assertGreater(luma_diff, 1e-2, f"mean_8b_4a vs mean_8b_0a failed to produce distinct luma ({luma_diff})")

    # ------------------------------------------------------------------
    # 5. [B6 / P0-5] Entries #29 & #30: Mid-Scene Tier Step (Full -> Lean) & Cut-Only Toggle Guard
    # ------------------------------------------------------------------
    def test_r05_entry29_entry30_mid_scene_tier_step_and_cut_only_toggle_guard(self) -> None:
        from td.run_td import (
            IllegalMidSceneToggleError,
            evaluate_mid_scene_tier_step,
            run_td_sequence_schedule,
            validate_td_scene_toggle_schedule,
        )

        # 23-frame smooth panning sequence (grainy, codec-spoiled!) so centered eval_indices [9..18]
        # hits ALL 12 donors (8 back + 4 ahead) on every Full frame and steps cleanly to 3 donors on Lean!
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=128,
            width=192,
            n_frames=23,
            seed=4505,
            params={"dx_4k": 0.35, "dy_4k": 0.20},
        )
        bundle = spoil_exact_sequence(
            seq,
            soften_sigma_px=0.8,
            codec="libx264",
            bitrate_tier="ordinary",
            gop=4,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=6.0,
        )
        # Provide analytic flows under both 'exact' and 'ours' so default CORE motion_source works cleanly without stand-in
        ours_exact = {k: seq.exact_flows_half[0][k] for k in range(22)}
        src = MaterialTdSource(bundle, ours_flows=ours_exact, device=CPU)

        # eval_indices = [9, 10, 11, 12, 13, 14, 15, 16, 17, 18]:
        #   - pos 0..4 (frames 9..13): >=8 back (0..8) & >=4 ahead (14..22) -> EXACTLY 12 donors!
        #   - boundary at pos 4->5 (frame 13 -> frame 14): both mid-GOP P-frames (keyframes at 0,4,8,12,16,20)
        eval_indices = list(range(9, 19))
        res = evaluate_mid_scene_tier_step(src, eval_indices, step_at_pos=5, device=CPU)
        used = list(res["frames_used_per_frame"])
        self.assertEqual(used[:5], [12, 12, 12, 12, 12], f"Full must hit ALL 12 donors (8+4) on [:5], got {used[:5]}")
        self.assertEqual(used[5:], [3, 3, 3, 3, 3], f"Lean must hit 3 donors on [5:], got {used[5:]}")
        self.assertTrue(math.isfinite(float(res["boundary_hf_jump_rel"])))
        self.assertTrue(math.isfinite(float(res["boundary_hf_jump_pct"])))
        self.assertIn("clean_boundary_hf_jump_pct", res)
        clean_step_jump_pct = float(res["clean_boundary_hf_jump_pct"])
        self.assertTrue(math.isfinite(clean_step_jump_pct))

        # Compare Full -> Lean clean boundary jump strictly against BOTH:
        #   (a) same-scene all-Full steady-state frame-to-frame clean HF variation across eval_indices (zero magic constants!)
        #   (b) illegal mid-scene CORE -> OFF clean HF jump on the EXACT same frames (eval_indices[4] -> eval_indices[5])!
        from td.metrics_td import _highpass_fine

        full_ov_ref = {"motion_source": "exact", "weight_mode": "mean", "neighbour_n": 12, "max_back": 8, "max_ahead": 4}
        all_full_outs = run_td_sequence_schedule(
            src, eval_indices, [("CORE", dict(full_ov_ref))] * len(eval_indices), device=CPU
        )
        full_clean_hf = [float(torch.sqrt((_highpass_fine(o.clean_out_y) ** 2).mean())) for o in all_full_outs]
        steady_full_clean_jumps = [
            100.0 * abs(full_clean_hf[i] - full_clean_hf[i - 1]) / max(1e-6, 0.5 * (full_clean_hf[i] + full_clean_hf[i - 1]))
            for i in range(1, len(full_clean_hf))
        ]
        same_pair_full_jump = steady_full_clean_jumps[4]  # pos 4 -> pos 5 under steady all-Full

        pipe = TdPipeline(device=CPU)
        out_f4_core = all_full_outs[4]
        _out_f5_off = pipe.run(src, eval_indices[5], preset="OFF")
        off_clean_f5 = src.grain_split(eval_indices[5]).clean_y.to(CPU)
        hf_4_core = float(torch.sqrt((_highpass_fine(out_f4_core.clean_out_y) ** 2).mean()))
        hf_5_off = float(torch.sqrt((_highpass_fine(off_clean_f5) ** 2).mean()))
        illegal_clean_jump_pct = 100.0 * abs(hf_5_off - hf_4_core) / max(1e-6, 0.5 * (hf_4_core + hf_5_off))
        step_hf_5 = float(torch.sqrt((_highpass_fine(res["outputs"][5].clean_out_y) ** 2).mean()))

        self.assertLess(
            clean_step_jump_pct,
            illegal_clean_jump_pct,
            f"Full->Lean clean jump ({clean_step_jump_pct:.2f}%) must be gentler than illegal CORE->OFF ({illegal_clean_jump_pct:.2f}%)",
        )
        self.assertLess(
            abs(clean_step_jump_pct - same_pair_full_jump),
            abs(illegal_clean_jump_pct - same_pair_full_jump),
            "Full->Lean boundary must track steady all-Full strictly closer than illegal CORE->OFF!",
        )
        self.assertGreater(
            step_hf_5,
            min(full_clean_hf[5], hf_5_off),
            f"Lean clean HF at pos 5 ({step_hf_5:.4f}) must lie strictly between Full ({full_clean_hf[5]:.4f}) and OFF ({hf_5_off:.4f})!",
        )
        self.assertLess(
            step_hf_5,
            max(full_clean_hf[5], hf_5_off),
            f"Lean clean HF at pos 5 ({step_hf_5:.4f}) must lie strictly between Full ({full_clean_hf[5]:.4f}) and OFF ({hf_5_off:.4f})!",
        )

        # Paired clean-signal + real 35mm grain (codec=None, soften_sigma_px=1.0) on the exact same panning sequence:
        # verifies Full -> Lean boundary sits strictly inside <= 1.0x same-scene steady-state max (zero invented multiplier!)
        bundle_nocodec = spoil_exact_sequence(
            seq,
            soften_sigma_px=1.0,
            codec=None,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=6.0,
        )
        src_nocodec = MaterialTdSource(bundle_nocodec, ours_flows=ours_exact, device=CPU)
        res_nc = evaluate_mid_scene_tier_step(src_nocodec, eval_indices, step_at_pos=5, device=CPU)
        used_nc = list(res_nc["frames_used_per_frame"])
        self.assertEqual(used_nc[:5], [12, 12, 12, 12, 12])
        self.assertEqual(used_nc[5:], [3, 3, 3, 3, 3])
        clean_step_jump_nc = float(res_nc["clean_boundary_hf_jump_pct"])
        all_full_nc = run_td_sequence_schedule(
            src_nocodec, eval_indices, [("CORE", dict(full_ov_ref))] * len(eval_indices), device=CPU
        )
        full_hf_nc = [float(torch.sqrt((_highpass_fine(o.clean_out_y) ** 2).mean())) for o in all_full_nc]
        steady_jumps_nc = [
            100.0 * abs(full_hf_nc[i] - full_hf_nc[i - 1]) / max(1e-6, 0.5 * (full_hf_nc[i] + full_hf_nc[i - 1]))
            for i in range(1, len(full_hf_nc))
        ]
        max_steady_nc = max(steady_jumps_nc)
        off_clean_nc5 = src_nocodec.grain_split(eval_indices[5]).clean_y.to(CPU)
        hf_4_nc = float(torch.sqrt((_highpass_fine(all_full_nc[4].clean_out_y) ** 2).mean()))
        hf_5_nc_off = float(torch.sqrt((_highpass_fine(off_clean_nc5) ** 2).mean()))
        illegal_jump_nc = 100.0 * abs(hf_5_nc_off - hf_4_nc) / max(1e-6, 0.5 * (hf_4_nc + hf_5_nc_off))
        self.assertLess(
            clean_step_jump_nc,
            illegal_jump_nc,
            f"Blur+grain Full->Lean jump ({clean_step_jump_nc:.3f}%) must be gentler than illegal CORE->OFF ({illegal_jump_nc:.3f}%)",
        )
        self.assertLessEqual(
            clean_step_jump_nc,
            max_steady_nc,
            f"Blur+grain Full->Lean jump ({clean_step_jump_nc:.3f}%) must stay <= 1.0x same-scene steady-state max ({max_steady_nc:.3f}%)",
        )

        # Also test lean_overrides={"max_ahead": 0} (zero look-ahead on Lean frames) & clean_boundary_hf_jump_pct!
        res_no_ahead = evaluate_mid_scene_tier_step(
            src, eval_indices, step_at_pos=5, lean_overrides={"max_ahead": 0}, device=CPU
        )
        self.assertEqual(list(res_no_ahead["frames_used_per_frame"][:5]), [12, 12, 12, 12, 12])
        self.assertEqual(list(res_no_ahead["frames_used_per_frame"][5:]), [3, 3, 3, 3, 3])
        self.assertIn("clean_boundary_hf_jump_pct", res_no_ahead)
        self.assertTrue(math.isfinite(float(res_no_ahead["clean_boundary_hf_jump_pct"])))
        for fi_lean, o_lean in zip(eval_indices[5:], res_no_ahead["outputs"][5:]):
            self.assertTrue(
                all(d < fi_lean for d in o_lean.selected_donors),
                f"lean_overrides={{max_ahead: 0}} must use ZERO future donors at frame {fi_lean}, got {o_lean.selected_donors}",
            )

        f10 = list(range(10))
        sched_mid_off = [("CORE", {"motion_source": "exact"})] * 5 + [("OFF", {})] * 5
        sched_alt = [("CORE", {"motion_source": "exact"}) if (i % 2 == 0) else ("OFF", {}) for i in range(10)]
        sched_full_lean = (
            [("CORE", {"motion_source": "exact", "neighbour_n": 12, "max_back": 8, "max_ahead": 4})] * 5
            + [("CORE", {"motion_source": "exact", "neighbour_n": 3, "max_back": 8, "max_ahead": 4})] * 5
        )
        # M16: Override-based effective OFF schedules mid-scene without a cut MUST ALSO raise IllegalMidSceneToggleError!
        override_off_cases = [
            ("detail_apply_false", {"motion_source": "exact", "detail_apply": False}),
            ("band_max_zero", {"motion_source": "exact", "band_max": {"H": 0.0, "M": 0.0, "L": 0.0}}),
            ("neighbour_n_zero", {"motion_source": "exact", "neighbour_n": 0}),
        ]

        # 1. Mid-scene CORE -> OFF (explicit, alternating, AND override-based effective OFF) with NO cut -> IllegalMidSceneToggleError!
        for bad_sched in (sched_mid_off, sched_alt):
            with self.assertRaises(IllegalMidSceneToggleError):
                validate_td_scene_toggle_schedule(f10, bad_sched, cuts=())
            with self.assertRaises(IllegalMidSceneToggleError):
                run_td_sequence_schedule(src, f10, bad_sched, device=CPU)

        for eff_lbl, eff_ov in override_off_cases:
            sched_eff_off = [("CORE", {"motion_source": "exact"})] * 5 + [("CORE", eff_ov)] * 5
            with self.assertRaises(
                IllegalMidSceneToggleError,
                msg=f"validate_td_scene_toggle_schedule failed to reject mid-scene effective OFF ({eff_lbl})!",
            ):
                validate_td_scene_toggle_schedule(f10, sched_eff_off, cuts=())
            with self.assertRaises(
                IllegalMidSceneToggleError,
                msg=f"run_td_sequence_schedule failed to reject mid-scene effective OFF ({eff_lbl})!",
            ):
                run_td_sequence_schedule(src, f10, sched_eff_off, device=CPU)
            # Placing a scene cut at frame 5 permits the effective-OFF transition cleanly!
            validate_td_scene_toggle_schedule(f10, sched_eff_off, cuts=(5,))

        # 2. Placing a scene cut AT frame 5 (cuts=(5,)) allows CORE on 0..4 -> OFF on 5..9 cleanly!
        validate_td_scene_toggle_schedule(f10, sched_mid_off, cuts=(5,))
        src_with_cut5 = MaterialTdSource(bundle, cuts=(5,), ours_flows=ours_exact, device=CPU)
        outs_cut5 = run_td_sequence_schedule(src_with_cut5, f10, sched_mid_off, device=CPU)
        self.assertEqual(len(outs_cut5), 10)

        # 3. Mid-scene Full -> Lean (both active "CORE") with NO cut at frame 5 succeeds cleanly!
        validate_td_scene_toggle_schedule(f10, sched_full_lean, cuts=())
        outs_fl = run_td_sequence_schedule(src, f10, sched_full_lean, device=CPU)
        self.assertEqual(len(outs_fl), 10)

    # ------------------------------------------------------------------
    # 6. [B4 / P1-1] BandLimitMap match_tighten & h_mode T3 Wiring + thing_sizes_px 4x Scaling
    # ------------------------------------------------------------------
    def test_r06_band_limit_match_tighten_h_mode_t3_wiring_and_thing_sizes_4x(self) -> None:
        pipe = TdPipeline(device=CPU)

        # Part A: thing_sizes_px 4x full-res pixel scaling check on two_things_crossing (96x144 full-res -> 48x72 half-res)
        seq_cross = generate_exact_motion_sequence("two_things_crossing", height=96, width=144, n_frames=6, seed=4601)
        b_cross = spoil_exact_sequence(seq_cross, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=5.0)
        src_cross = MaterialTdSource(b_cross, device=CPU)
        captured_sizes: Dict[int, int] = {}

        def _capture_obj_speed(ctx: Any) -> BandLimitMap:
            captured_sizes.update(ctx.thing_sizes_px)
            return BandLimitMap(cap=torch.ones((3, 96, 144), dtype=torch.float32), source_name="motion_dial:object_speed")

        with temporary_slot_handler("motion_dial", "object_speed", _capture_obj_speed):
            pipe.run(src_cross, 3, preset="CORE", overrides={"motion_source": "exact", "motion_dial": "object_speed"})

        self.assertEqual(
            sum(captured_sizes.values()),
            96 * 144,
            f"thing_sizes_px must sum to full-res pixels {96 * 144} (NOT half-res {48 * 72}), got {captured_sizes}",
        )
        tl_half = seq_cross.thing_labels_half[3]
        for tid in (0, 1, 2):
            self.assertEqual(
                captured_sizes[tid],
                4 * int((tl_half == tid).sum()),
                f"thing_sizes_px[{tid}] must equal 4 * half-res count!",
            )

        # Part B: match_tighten & h_mode wired into T3 DonorEvidence(amountCap, matchTighten) and DecideHBand
        H4, W4 = 64, 96
        ch, cw = (H4 + 15) // 16, (W4 + 15) // 16
        seq_u = generate_exact_motion_sequence("slow_part_pixel_pan", height=H4, width=W4, n_frames=6, seed=4603)
        b_u = spoil_exact_sequence(
            seq_u,
            soften_sigma_px=0.9,
            codec="libx264",
            bitrate_tier="poor",
            gop=3,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=5.0,
        )
        # Give synthetic two-region half-res thing_numbers + face_mask so certainty+object_speed + protect_face all have shared inputs
        th_map = torch.zeros((H4 // 2, W4 // 2), dtype=torch.long)
        th_map[:, (W4 // 4) :] = 1
        face_mask = torch.full((ch, cw), 0.9, dtype=torch.float32)
        ours_flows = {k: seq_u.exact_flows_half[0][k] for k in range(5)}

        # Case B1: moderate uncertainty_px = 0.45 (between uncFullPx=0.25 and uncZeroPx=1.0:
        # tighten=0.95 -> 0.45/0.95=0.474 -> t>0.5; tighten=0.30 -> 0.45/0.30=1.50 > 1.0 -> t==0.0!)
        unc_045 = {
            k: (torch.full((ch, cw), 0.45, dtype=torch.float32), torch.full((ch, cw), 0.45, dtype=torch.float32))
            for k in range(5)
        }
        src_045 = MaterialTdSource(
            b_u,
            ours_flows=ours_flows,
            ours_uncertainties=unc_045,
            shared_inputs={"thing_numbers": th_map, "face_mask": face_mask},
            device=CPU,
        )

        def _mk_cap(c_l: float, c_m: float, c_h: float) -> torch.Tensor:
            t = torch.empty((3, H4, W4), dtype=torch.float32)
            t[0].fill_(c_l)
            t[1].fill_(c_m)
            t[2].fill_(c_h)
            return t

        cap_cert = _mk_cap(0.9, 0.8, 0.7)
        cap_obj = _mk_cap(0.5, 0.9, 0.6)
        cap_face = _mk_cap(0.8, 0.4, 0.8)
        cap_min = torch.minimum(torch.minimum(cap_cert, cap_obj), cap_face)  # (0.5, 0.4, 0.6)
        cap_max = torch.maximum(torch.maximum(cap_cert, cap_obj), cap_face)  # (0.9, 0.9, 0.8)

        t_cert = torch.full((H4, W4), 0.95, dtype=torch.float32)
        t_obj = torch.full((H4, W4), 0.60, dtype=torch.float32)
        t_face = torch.full((H4, W4), 0.30, dtype=torch.float32)

        with temporary_slot_handler(
            "motion_dial",
            "certainty",
            lambda ctx: BandLimitMap(cap=cap_cert, match_tighten=t_cert, h_mode="blend", source_name="motion_dial:certainty"),
        ), temporary_slot_handler(
            "motion_dial",
            "object_speed",
            lambda ctx: BandLimitMap(cap=cap_obj, match_tighten=t_obj, h_mode="blend", source_name="motion_dial:object_speed"),
        ), temporary_slot_handler(
            "protect",
            "protect_face",
            lambda ctx: BandLimitMap(cap=cap_face, match_tighten=t_face, h_mode="one", source_name="protect_face"),
        ):
            out_3way_045 = pipe.run(
                src_045,
                2,
                preset="CORE",
                overrides={
                    "motion_source": "ours",
                    "same_thing_only": False,
                    "neighbour_n": 2,
                    "weight_mode": "engine",
                    "motion_dial": "certainty+object_speed",
                    "protect_face": True,
                },
            )

        summary = out_3way_045.t5.combined_limit_summary
        self.assertAlmostEqual(float(summary["mean_match_tighten"]), 0.30, places=4)
        self.assertEqual(summary["h_mode"], "one")
        self.assertEqual(
            float(out_3way_045.t3.weights_band.abs().max()),
            0.0,
            "min(match_tighten)=0.30 at uncertainty_px=0.45 (0.45/0.30=1.5 > 1.0) must drive T3 weights_band to 0.0!",
        )

        # Negative control (match_tighten min vs max): single handler fed min(caps) & max(tightens)=0.95 -> strictly positive weights (> 0.05)!
        with temporary_slot_handler(
            "protect",
            "protect_face",
            lambda ctx: BandLimitMap(cap=cap_min, match_tighten=t_cert, h_mode="one", source_name="protect_face"),
        ):
            out_max_tight = pipe.run(
                src_045,
                2,
                preset="CORE",
                overrides={
                    "motion_source": "ours",
                    "same_thing_only": False,
                    "neighbour_n": 2,
                    "weight_mode": "engine",
                    "protect_face": True,
                },
            )
        self.assertGreater(
            float(out_max_tight.t3.weights_band.sum(dim=1).mean()),
            0.05,
            "Negative control failed: max(match_tighten)=0.95 at uncertainty_px=0.45 must produce > 0.05 weights!",
        )

        # Case B2: non-zero weight regime (uncertainty_px = 0.05 so 0.05/0.30 = 0.167 < uncFullPx=0.20 -> t == 1.0)
        # Proves 3-way combined matches single-handler min(caps)+min(tightens)+min(h_modes) bit-for-bit (<= 1e-6) on NON-ZERO weights,
        # AND differs measurably from max(caps)+min(tightens) with strictly lower total weights!
        unc_005 = {
            k: (torch.full((ch, cw), 0.05, dtype=torch.float32), torch.full((ch, cw), 0.05, dtype=torch.float32))
            for k in range(5)
        }
        src_005 = MaterialTdSource(
            b_u,
            ours_flows=ours_flows,
            ours_uncertainties=unc_005,
            shared_inputs={"thing_numbers": th_map, "face_mask": face_mask},
            device=CPU,
        )
        with temporary_slot_handler(
            "motion_dial",
            "certainty",
            lambda ctx: BandLimitMap(cap=cap_cert, match_tighten=t_cert, h_mode="blend", source_name="motion_dial:certainty"),
        ), temporary_slot_handler(
            "motion_dial",
            "object_speed",
            lambda ctx: BandLimitMap(cap=cap_obj, match_tighten=t_obj, h_mode="blend", source_name="motion_dial:object_speed"),
        ), temporary_slot_handler(
            "protect",
            "protect_face",
            lambda ctx: BandLimitMap(cap=cap_face, match_tighten=t_face, h_mode="one", source_name="protect_face"),
        ):
            out_3way_005 = pipe.run(
                src_005,
                2,
                preset="CORE",
                overrides={
                    "motion_source": "ours",
                    "same_thing_only": False,
                    "neighbour_n": 2,
                    "weight_mode": "engine",
                    "motion_dial": "certainty+object_speed",
                    "protect_face": True,
                },
            )

        with temporary_slot_handler(
            "protect",
            "protect_face",
            lambda ctx: BandLimitMap(cap=cap_min, match_tighten=t_face, h_mode="one", source_name="protect_face"),
        ):
            out_single_min = pipe.run(
                src_005,
                2,
                preset="CORE",
                overrides={
                    "motion_source": "ours",
                    "same_thing_only": False,
                    "neighbour_n": 2,
                    "weight_mode": "engine",
                    "protect_face": True,
                },
            )

        with temporary_slot_handler(
            "protect",
            "protect_face",
            lambda ctx: BandLimitMap(cap=cap_max, match_tighten=t_face, h_mode="one", source_name="protect_face"),
        ):
            out_single_max_cap = pipe.run(
                src_005,
                2,
                preset="CORE",
                overrides={
                    "motion_source": "ours",
                    "same_thing_only": False,
                    "neighbour_n": 2,
                    "weight_mode": "engine",
                    "protect_face": True,
                },
            )

        self.assertGreater(float(out_3way_005.t3.weights_band.mean()), 0.02)
        self.assertLessEqual(float((out_3way_005.t3.weights_band - out_single_min.t3.weights_band).abs().max()), 1e-6)
        self.assertLessEqual(float((out_3way_005.out_y - out_single_min.out_y).abs().max()), 1e-5)
        self.assertLess(
            float(out_3way_005.t3.weights_band.sum()),
            float(out_single_max_cap.t3.weights_band.sum()) * 0.85,
            "min(caps) must yield strictly lower total T3 weights than max(caps)!",
        )

        # Part C: h_mode == "none" zeroes H-band completely even when cap[2] == 1.0, while L and M remain non-zero
        bw_valid = torch.zeros((ch, cw, 2), dtype=torch.float32)
        bw_valid[:, :, 0] = 2.5
        bw_valid[:, :, 1] = 0.85
        src_focus = MaterialTdSource(
            b_u,
            shared_inputs={"blur_width": bw_valid},
            device=CPU,
        )
        ones_cap = torch.ones((3, H4, W4), dtype=torch.float32)
        with temporary_slot_handler(
            "protect",
            "protect_focus",
            lambda ctx: BandLimitMap(cap=ones_cap, h_mode="none", source_name="protect_focus"),
        ):
            out_h_none = pipe.run(
                src_focus,
                2,
                preset="CORE",
                overrides={"motion_source": "exact", "neighbour_n": 2, "weight_mode": "engine", "protect_focus": True},
            )
        self.assertEqual(float(out_h_none.t3.weights_band[2].abs().max()), 0.0)
        self.assertEqual(float(out_h_none.t4.detail_delta_bands_y[2].abs().max()), 0.0)
        self.assertGreater(float(out_h_none.t3.weights_band[0].abs().max()), 1e-3)
        self.assertGreater(float(out_h_none.t3.weights_band[1].abs().max()), 1e-3)
        self.assertGreater(float(out_h_none.t4.detail_delta_bands_y[0].abs().max()), 1e-3)
        self.assertGreater(float(out_h_none.t4.detail_delta_bands_y[1].abs().max()), 1e-3)

        # Negative control: same run with h_mode="blend" has strictly non-zero H-band weights and H-band delta
        with temporary_slot_handler(
            "protect",
            "protect_focus",
            lambda ctx: BandLimitMap(cap=ones_cap, h_mode="blend", source_name="protect_focus"),
        ):
            out_h_blend = pipe.run(
                src_focus,
                2,
                preset="CORE",
                overrides={"motion_source": "exact", "neighbour_n": 2, "weight_mode": "engine", "protect_focus": True},
            )
        self.assertGreater(float(out_h_blend.t3.weights_band[2].abs().max()), 1e-3)
        self.assertGreater(float(out_h_blend.t4.detail_delta_bands_y[2].abs().max()), 1e-3)

    # ------------------------------------------------------------------
    # 7. [B6 / P1-2] Entry #36: protect_focus -> blur_width 16px Contract & Validator
    # ------------------------------------------------------------------
    def test_r07_entry36_protect_focus_blur_width_16px_contract_and_validator(self) -> None:
        manifest = load_inputs_contract_manifest()
        self.assertIn("blur_width", SHARED_INPUT_ORDER)
        self.assertNotIn("focus_map", SHARED_INPUT_ORDER)
        self.assertIn("blur_width", SHARED_INPUT_CONTRACTS)
        self.assertEqual(SLOT_REQUIRED_INPUTS["protect"]["protect_focus"], ("blur_width",))
        self.assertEqual(manifest["slot_required_inputs"]["protect"]["protect_focus"], ["blur_width"])

        bw_spec = SHARED_INPUT_CONTRACTS["blur_width"]
        combined_doc = f"{bw_spec.form} {bw_spec.size} {bw_spec.notes}"
        self.assertIn("16", combined_doc)
        self.assertIn("confidence", combined_doc.lower())
        self.assertIn("unknown", combined_doc.lower())
        self.assertIn("TdHostLifecycle.cpp:624", combined_doc)
        self.assertIn("TdHostProductReaders.cpp:1007", combined_doc)
        self.assertIn("TdHostConnection.h:145", combined_doc)

        from td.inputs_td import validate_blur_width_cells

        # 1. Valid (CH, CW, 2) tensor & array with measured + unknown (NaN width, 0.0 confidence) cells
        valid_arr = np.full((4, 6, 2), np.nan, dtype=np.float32)
        valid_arr[:, :, 1] = 0.0
        valid_arr[1:3, 1:4, 0] = 1.75
        valid_arr[1:3, 1:4, 1] = 0.82
        validate_blur_width_cells(valid_arr)
        validate_blur_width_cells(torch.from_numpy(valid_arr.copy()))

        # 2. Valid CellBlurGrid directly from real stations.blur_width.compute_blur_width
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=4, seed=4707)
        luma_np = seq.orig_frames[0][0].numpy()
        bw_res = compute_blur_width(luma_np, sigma_noise=2.0, bits=10)
        cell_grid = bw_res.for_td_protect_focus()
        self.assertEqual(cell_grid.cell_px, 16)
        validate_blur_width_cells(cell_grid)

        # 3. Invalid inputs MUST be rejected loudly
        bad_neg_w = valid_arr.copy()
        bad_neg_w[1, 1, 0] = -0.25
        with self.assertRaises((ValueError, MissingSharedProductError)):
            validate_blur_width_cells(bad_neg_w)

        for bad_conf_val in (1.15, -0.05):
            bad_c = valid_arr.copy()
            bad_c[1, 1, 1] = bad_conf_val
            with self.assertRaises((ValueError, MissingSharedProductError)):
                validate_blur_width_cells(bad_c)

        with self.assertRaises((ValueError, TypeError, MissingSharedProductError)):
            validate_blur_width_cells(np.zeros((4, 6, 3), dtype=np.float32))
        with self.assertRaises((ValueError, TypeError, MissingSharedProductError)):
            validate_blur_width_cells(np.zeros((12,), dtype=np.float32))

        # valid=False cell masquerading as sharp finite width (or NaN width with positive confidence) -> rejected!
        masquerade_grid = copy.deepcopy(cell_grid)
        masquerade_grid.valid[0, 0] = False
        masquerade_grid.width_px[0, 0] = 0.75
        masquerade_grid.confidence[0, 0] = 0.0
        with self.assertRaises((ValueError, MissingSharedProductError)):
            validate_blur_width_cells(masquerade_grid)

        bad_nan_pos_conf = valid_arr.copy()
        bad_nan_pos_conf[0, 0, 0] = np.nan
        bad_nan_pos_conf[0, 0, 1] = 0.65
        with self.assertRaises((ValueError, MissingSharedProductError)):
            validate_blur_width_cells(bad_nan_pos_conf)

        # 4. protect_focus=True with missing blur_width raises MissingSharedProductError naming "blur_width"
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=5.0)
        src_missing_bw = MaterialTdSource(bundle, device=CPU)
        with temporary_slot_handler(
            "protect",
            "protect_focus",
            lambda ctx: BandLimitMap(cap=torch.ones((3, 64, 96), dtype=torch.float32), source_name="protect_focus"),
        ):
            with self.assertRaises(MissingSharedProductError) as merr:
                TdPipeline(device=CPU).run(
                    src_missing_bw,
                    2,
                    preset="CORE",
                    overrides={"motion_source": "exact", "protect_focus": True},
                )
            self.assertIn("blur_width", str(merr.exception))

    # ------------------------------------------------------------------
    # 8. [B5 / P1-3] Entry #13: Real TD -> De-Judder 10 Shown Pictures & Honest 0-Drawn Diagnostic
    # ------------------------------------------------------------------
    def test_r08_entry13_real_td_to_dejudder_ten_shown_pictures_and_zero_drawn_honesty(self) -> None:
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=96,
            width=144,
            n_frames=10,
            seed=4808,
            params={"dx_4k": 0.8, "dy_4k": 0.4},
        )
        bundle = spoil_exact_sequence(
            seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0
        )
        crop_box = (24, 24, 48, 40)

        # Part A: Honest 0-drawn diagnostic (NEVER fake 0.0% pulse when n_drawn == 0!)
        film_only_row = [
            ShownPictureSample(
                shown_idx=i,
                luma=bundle.split_frames[i].film_y,
                chroma=bundle.split_frames[i].film_uv,
                is_film_frame=True,
                film_idx=i,
                moment=0.0,
                thing_offset_xy=(0.8 * i, 0.4 * i),
            )
            for i in range(10)
        ]
        st_zero_drawn = measure_shown_row_steadiness(film_only_row, crop_box)
        self.assertEqual(st_zero_drawn["n_drawn"], 0)
        self.assertIsNone(st_zero_drawn["sharpness_pulse_pct"])
        self.assertIsNone(st_zero_drawn["sharpness_pulse_ratio"])
        self.assertIsNone(st_zero_drawn["mean_hf_drawn"])
        self.assertEqual(st_zero_drawn["pulse_status"], "N/A (0 drawn)")

        with tempfile.TemporaryDirectory(prefix="td_r08_row_") as tmpd:
            png_zero = os.path.join(tmpd, "row_zero_drawn.png")
            rmeta_zero = build_ten_frame_row_sheet(
                [("film_only", film_only_row)],
                crop_box=crop_box,
                out_path=png_zero,
                title="R08 HONEST ZERO-DRAWN SHEET",
            )
            self.assertTrue(os.path.isfile(png_zero))
            self.assertIsNone(rmeta_zero["rows"]["film_only"]["sharpness_pulse_pct"])

        # Part B: Real TdPipeline(CORE) -> dj-base fetch_frame_place(moment=0.5) 10-shown-picture row
        from td.run_td import build_ten_shown_pictures_td_to_dejudder

        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(device=CPU)
        half_moment_calls: List[float] = []

        def _spy_ff(*args: Any, **kwargs: Any) -> Any:
            m_val = float(kwargs.get("moment", args[2] if len(args) > 2 else 0.0))
            if abs(m_val - 0.5) < 1e-6:
                half_moment_calls.append(m_val)
            return REAL_FETCH_FRAME_PLACE(*args, **kwargs)

        with mock.patch("stations.frame_fetch.fetch_frame_place", side_effect=_spy_ff), mock.patch(
            "td.run_td.fetch_frame_place", side_effect=_spy_ff
        ):
            shown_10 = list(
                build_ten_shown_pictures_td_to_dejudder(
                    src,
                    film_indices=[1, 2, 3, 4, 5],
                    preset="CORE",
                    overrides={"motion_source": "exact", "neighbour_n": 2},
                    pipeline=pipe,
                    device=CPU,
                )
            )

        self.assertEqual(len(shown_10), 10)
        self.assertGreaterEqual(
            len(half_moment_calls),
            5,
            "build_ten_shown_pictures_td_to_dejudder must draw 5 intermediate pictures via real fetch_frame_place(moment=0.5)!",
        )
        for idx_s, smp in enumerate(shown_10):
            if idx_s % 2 == 0:
                self.assertTrue(smp.is_film_frame)
                self.assertAlmostEqual(smp.moment, 0.0, places=6)
                # M18: Verify Entry #12 own grain preserved (>= 95%) on every TD film frame!
                td_ref = pipe.run(src, smp.film_idx, preset="CORE", overrides={"motion_source": "exact", "neighbour_n": 2})
                gr_f = measure_grain_kept(smp.luma, td_ref.clean_out_y, src.grain_split(smp.film_idx).grain_y)
                self.assertGreaterEqual(
                    gr_f["grain_proj_pct"],
                    95.0,
                    f"TD film frame {smp.film_idx} dropped grain below 95%: {gr_f}",
                )
            else:
                self.assertFalse(smp.is_film_frame)
                self.assertAlmostEqual(smp.moment, 0.5, places=6)
        self.assertTrue(
            any(math.hypot(s.thing_offset_xy[0], s.thing_offset_xy[1]) > 0.2 for s in shown_10[1:]),
            "10-shown-picture panning row must populate true non-zero tracked thing_offset_xy!",
        )

        st_good = measure_shown_row_steadiness(shown_10, crop_box)
        self.assertEqual(st_good["n_shown"], 10)
        self.assertEqual(st_good["n_film"], 5)
        self.assertEqual(st_good["n_drawn"], 5)
        self.assertEqual(st_good["pulse_status"], "measured")
        self.assertGreater(st_good["min_detail_corr"], 0.85)
        self.assertIsNotNone(st_good["sharpness_pulse_pct"])
        self.assertTrue(math.isfinite(float(st_good["sharpness_pulse_pct"])))
        self.assertIn("pair_hf_dev_rms_pct", st_good)
        self.assertIn("pair_hf_dev_mae_pct", st_good)
        self.assertTrue(math.isfinite(float(st_good["pair_hf_dev_rms_pct"])))
        self.assertTrue(math.isfinite(float(st_good["pair_hf_dev_mae_pct"])))

        # M18: Sharpness-pulse negative control (blurring drawn frames) + explicit upper bound on st_good!
        pulse_row: List[ShownPictureSample] = [
            smp
            if smp.is_film_frame
            else ShownPictureSample(
                shown_idx=smp.shown_idx,
                luma=_gaussian_blur_2d(smp.luma, 1.25),
                chroma=smp.chroma,
                is_film_frame=False,
                film_idx=smp.film_idx,
                moment=smp.moment,
                thing_offset_xy=smp.thing_offset_xy,
                label=smp.label,
            )
            for smp in shown_10
        ]
        st_pulse = measure_shown_row_steadiness(pulse_row, crop_box)
        self.assertLess(float(st_good["sharpness_pulse_pct"]), 15.0)
        self.assertLess(float(st_good["sharpness_pulse_pct"]), float(st_pulse["sharpness_pulse_pct"]))
        self.assertLess(float(st_good["pair_hf_dev_rms_pct"]), float(st_pulse["pair_hf_dev_rms_pct"]))
        self.assertLess(float(st_good["pair_hf_dev_mae_pct"]), float(st_pulse["pair_hf_dev_mae_pct"]))

        # M18: Entry #12 "grain-after-warp" negative control — warping clean_out_y alone & adding grain after warp
        # differs measurably from Entry #12's grain-before-warp complete film frame!
        # Evaluate on a (3.0, 1.6) 4K-px/frame pan (half-step shift (1.5, 0.8) px > 1 grain correlation length)
        # using strict BH5-2 single-frame midpoint selection (never 50/50 A+B blend).
        import ops as _dj_ops
        from contracts import FrameFetchVisibility

        seq_e12 = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=96,
            width=144,
            n_frames=6,
            seed=4812,
            params={"dx_4k": 3.0, "dy_4k": 1.6},
        )
        b_e12 = spoil_exact_sequence(
            seq_e12, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0
        )
        src_e12 = MaterialTdSource(b_e12, device=CPU)
        shown_e12 = build_ten_shown_pictures_td_to_dejudder(
            src_e12,
            film_indices=[2],
            preset="CORE",
            overrides={"motion_source": "exact", "neighbour_n": 2},
            pipeline=pipe,
            device=CPU,
        )
        td_a = pipe.run(src_e12, 2, preset="CORE", overrides={"motion_source": "exact", "neighbour_n": 2})
        td_b = pipe.run(src_e12, 3, preset="CORE", overrides={"motion_source": "exact", "neighbour_n": 2})
        H4_g, W4_g = int(td_a.out_y.shape[-2]), int(td_a.out_y.shape[-1])
        grid_g = _dj_ops.get_grid(H4_g // 2, W4_g // 2, CPU)
        mp_23 = src_e12.motion_pair(2, "exact", thing=0)
        assert mp_23 is not None
        cut_a = src_e12.cut_state(2)
        cut_b = src_e12.cut_state(3)
        res_clean_a = REAL_FETCH_FRAME_PLACE(
            2, anchor_frame_idx=2, moment=0.5, thing=0, place=None, eff_source=None,
            cuts={2: cut_a, 3: cut_b}, fwd_motion={2: mp_23[0]}, bwd_motion={3: mp_23[1]},
            thing_labels=None, grid=grid_g, device=CPU, part_pixel=True, fetch_picture=True,
            target_frame_yu=(td_a.clean_out_y, td_a.out_uv), target_cut=cut_a,
        )
        res_clean_b = REAL_FETCH_FRAME_PLACE(
            3, anchor_frame_idx=2, moment=0.5, thing=0, place=None, eff_source=None,
            cuts={2: cut_a, 3: cut_b}, fwd_motion={2: mp_23[0]}, bwd_motion={3: mp_23[1]},
            thing_labels=None, grid=grid_g, device=CPU, part_pixel=True, fetch_picture=True,
            target_frame_yu=(td_b.clean_out_y, td_b.out_uv), target_cut=cut_b,
        )
        va_c = res_clean_a.visibility == int(FrameFetchVisibility.VISIBLE)
        vb_c = res_clean_b.visibility == int(FrameFetchVisibility.VISIBLE)
        drawn_clean_only = torch.where(va_c, res_clean_a.luma, torch.where(vb_c, res_clean_b.luma, td_a.clean_out_y))
        grain_a_e12 = src_e12.grain_split(2).grain_y.to(CPU)
        grain_after_warp = (drawn_clean_only + grain_a_e12).clamp(0.0, 1023.0)
        drawn_entry12 = shown_e12[1].luma  # midpoint between film 2 and film 3
        self.assertGreater(
            float((drawn_entry12 - grain_after_warp).abs().mean()),
            1.0,
            "Entry #12 grain-before-warp drawn frame must differ measurably from post-warp grain pasting!",
        )
        gr_e12_vs_a = measure_grain_kept(drawn_entry12, drawn_clean_only, grain_a_e12)
        gr_post_vs_a = measure_grain_kept(grain_after_warp, drawn_clean_only, grain_a_e12)
        self.assertLess(
            gr_e12_vs_a["grain_proj_pct"],
            gr_post_vs_a["grain_proj_pct"] - 25.0,
            "Entry #12 warps complete film frame (own grain included) instead of pasting unwarped post-warp grain!",
        )

        # 1-px crawling negative control on the EXACT same 10-shown-picture row
        crawl_row: List[ShownPictureSample] = []
        for smp in shown_10:
            if smp.is_film_frame:
                crawl_row.append(smp)
            else:
                crawl_row.append(
                    ShownPictureSample(
                        shown_idx=smp.shown_idx,
                        luma=torch.roll(smp.luma, shifts=1, dims=-1),
                        chroma=smp.chroma,
                        is_film_frame=False,
                        film_idx=smp.film_idx,
                        moment=smp.moment,
                        thing_offset_xy=smp.thing_offset_xy,
                        label=smp.label,
                    )
                )
        st_crawl = measure_shown_row_steadiness(crawl_row, crop_box)
        self.assertLess(st_crawl["min_detail_corr"], st_good["min_detail_corr"] - 0.10)
        self.assertGreater(st_crawl["detail_drift_rms"], st_good["detail_drift_rms"] * 1.5)

        # Part C: run_part_a_evaluation must pass non-zero tracked thing_offset_xy on panning scenes
        captured_rows_by_label: List[Any] = []

        def _spy_row_sheet(rows_by_label: Any, *args: Any, **kwargs: Any) -> Any:
            captured_rows_by_label.extend(rows_by_label)
            return build_ten_frame_row_sheet(rows_by_label, *args, **kwargs)

        with tempfile.TemporaryDirectory(prefix="td_r08_pa_") as pa_dir:
            with mock.patch("td.run_td.build_ten_frame_row_sheet", side_effect=_spy_row_sheet):
                run_part_a_evaluation(
                    configs=[("CORE_exact", "CORE", {"motion_source": "exact", "neighbour_n": 2})],
                    split="build",
                    scene_ids=["exact_pan_build"],
                    height=64,
                    width=96,
                    n_frames=8,
                    grain_mode="grain_after_spoil",
                    device=CPU,
                    out_dir=pa_dir,
                    run_tag="r08_pa",
                    use_cache=False,
                    make_sheets=True,
                )
        self.assertGreater(len(captured_rows_by_label), 0)
        for row_lbl, samples in captured_rows_by_label:
            non_zero_offsets = [
                s.thing_offset_xy for s in samples[1:] if math.hypot(s.thing_offset_xy[0], s.thing_offset_xy[1]) > 0.05
            ]
            self.assertGreater(
                len(non_zero_offsets),
                0,
                f"run_part_a_evaluation row {row_lbl!r} left thing_offset_xy at (0, 0) on panning scene!",
            )

    # ------------------------------------------------------------------
    # 9. [B7 / P1-4] Entry #19: Un-Gated Physical Motion-Error Curve (Symmetric Diagonal)
    # ------------------------------------------------------------------
    def test_r09_entry19_ungated_physical_motion_error_curve_symmetric_diagonal(self) -> None:
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=128,
            width=192,
            n_frames=8,
            seed=4909,
            params={"dx_4k": 0.40, "dy_4k": 0.25},
        )
        bundle = spoil_exact_sequence(
            seq,
            soften_sigma_px=0.8,
            codec="libx264",
            bitrate_tier="poor",
            gop=4,
            grain_mode="clean_only",
        )
        base_src = MaterialTdSource(bundle, device=CPU)

        # 1. Inspect ShiftedExactMotionSource: default diagonal (dx != 0, dy != 0, hypot == shift_px) & symmetric FB!
        s1 = ShiftedExactMotionSource(base_src, cur_idx=4, shift_px=1.0)
        f0_4, b0_4 = base_src.motion_pair(4, "exact")
        fs_4, bs_4 = s1.motion_pair(4, "exact")
        df4_x = float((fs_4[0] - f0_4[0]).mean()) * 2.0
        df4_y = float((fs_4[1] - f0_4[1]).mean()) * 2.0
        db4_x = float((bs_4[0] - b0_4[0]).mean()) * 2.0
        db4_y = float((bs_4[1] - b0_4[1]).mean()) * 2.0
        self.assertGreater(abs(df4_x), 1e-3, "Shift must have non-zero X component (diagonal)")
        self.assertGreater(abs(df4_y), 1e-3, "Shift must have non-zero Y component (diagonal)")
        self.assertAlmostEqual(math.hypot(df4_x, df4_y), 1.0, places=5)
        self.assertAlmostEqual(df4_x + db4_x, 0.0, places=5, msg="Pair cur_idx fwd/bwd shifts must be symmetric (+d / -d)")
        self.assertAlmostEqual(df4_y + db4_y, 0.0, places=5, msg="Pair cur_idx fwd/bwd shifts must be symmetric (+d / -d)")

        f0_3, b0_3 = base_src.motion_pair(3, "exact")
        fs_3, bs_3 = s1.motion_pair(3, "exact")
        df3_x = float((fs_3[0] - f0_3[0]).mean()) * 2.0
        df3_y = float((fs_3[1] - f0_3[1]).mean()) * 2.0
        db3_x = float((bs_3[0] - b0_3[0]).mean()) * 2.0
        db3_y = float((bs_3[1] - b0_3[1]).mean()) * 2.0
        self.assertAlmostEqual(math.hypot(db3_x, db3_y), 1.0, places=5)
        self.assertAlmostEqual(df3_x + db3_x, 0.0, places=5, msg="Pair cur_idx-1 fwd/bwd shifts must be symmetric")
        self.assertAlmostEqual(df3_y + db3_y, 0.0, places=5, msg="Pair cur_idx-1 fwd/bwd shifts must be symmetric")

        # Chained fb_error_px in T2 must stay < 1e-2 px even at shift_px = 2.0!
        reg = load_td_registry()
        _, sw_t2 = reg.resolve_preset("CORE", overrides={"motion_source": "exact", "neighbour_n": 4})
        s2 = ShiftedExactMotionSource(base_src, cur_idx=4, shift_px=2.0)
        t1_s2 = run_station_t1_frames(s2, 4, sw_t2)
        t2_s2 = run_station_t2_align(s2, t1_s2, sw_t2, CPU)
        for dv in t2_s2.donors:
            valid_fb = dv.fb_error_px[dv.fb_error_px >= 0.0]
            self.assertGreater(valid_fb.numel(), 0)
            self.assertLess(float(valid_fb.max()), 1e-2, "Symmetric shift must keep chained T2 fb_error_px < 1e-2 px!")

        # 2. Default measure_motion_error_curve(bundle, cur_idx=4, device=CPU) (NO overrides!)
        curve = measure_motion_error_curve(bundle, cur_idx=4, device=CPU)
        self.assertEqual(curve.get("weight_mode"), "mean", "Default motion error curve must use un-gated weight_mode='mean'")
        pts = {float(p["shift_px"]): p for p in curve["points"]}
        for s_check in (1.0, 2.0):
            self.assertGreater(
                float(pts[s_check]["mean_donor_weight_sum"]),
                0.4,
                f"Donor weights must NOT shut down at shift_px={s_check}!",
            )
        self.assertGreater(pts[0.0]["bands"]["H"]["net_mae_gain_vs_spoiled"], 0.0)
        self.assertLess(pts[2.0]["bands"]["H"]["net_mae_gain_vs_spoiled"], 0.0)
        loss_h = curve["band_loss_threshold_px"]["H"]
        loss_l = curve["band_loss_threshold_px"]["L"]
        self.assertIsNotNone(loss_h)
        self.assertTrue(loss_l is None or float(loss_h) < float(loss_l))

        # 3. Negative control: symmetric_fb=False + weight_mode="engine" -> fbZeroPx=1.0 collapses weights to 0 at >= 1.0 px!
        s_asym = ShiftedExactMotionSource(base_src, cur_idx=4, shift_px=1.5, symmetric_fb=False)
        out_asym_eng = TdPipeline(registry=reg, device=CPU).run(
            s_asym, 4, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine", "neighbour_n": 4}
        )
        for dv_a in out_asym_eng.t2.donors:
            valid_fb_a = dv_a.fb_error_px[dv_a.fb_error_px >= 0.0]
            self.assertGreaterEqual(float(valid_fb_a.mean()), 1.4)
        self.assertLessEqual(
            float(out_asym_eng.t3.weights_band.abs().max()),
            1e-6,
            "Negative control: asymmetric FB >= 1.0 px with weight_mode='engine' must collapse weights to 0 via fbZeroPx=1.0!",
        )

    # ------------------------------------------------------------------
    # 10. [B8 / P1-5] Station T4 Independent 3-Band Formula & Non-Trivial Recovery
    # ------------------------------------------------------------------
    def test_r10_t4_detail_independent_three_band_formula_and_nontrivial_recovery(self) -> None:
        # Part A: Independent pure-float64 NumPy 3-band formula test on orthogonal (L, M, H) patterns & K=2 donors
        H4, W4 = 64, 96
        H, W = H4 // 2, W4 // 2
        yy, xx = np.meshgrid(np.arange(H4, dtype=np.float64), np.arange(W4, dtype=np.float64), indexing="ij")

        cur_clean_f32 = (
            32.0 + 10.0 * np.sin(2.0 * math.pi * xx / 48.0) + 8.0 * np.cos(2.0 * math.pi * yy / 32.0)
        ).astype(np.float32)
        cur_grain_f32 = (5.0 * np.sin(2.0 * math.pi * (3.0 * xx + 2.0 * yy) / 5.0)).astype(np.float32)
        # Exercise both upper (peak=1023) and lower (0) clamp bounds via valid film_y in [0, 1023] + non-zero delta_y
        cur_clean_f32[0, 0] = np.float32(1015.0)
        cur_grain_f32[0, 0] = np.float32(5.0)
        cur_clean_f32[0, 1] = np.float32(8.0)
        cur_grain_f32[0, 1] = np.float32(-5.0)

        cur_clean_np = cur_clean_f32.astype(np.float64)
        cur_grain_np = cur_grain_f32.astype(np.float64)
        film_y_np = cur_clean_np + cur_grain_np
        film_uv_np = np.full((2, H, W), 512.0, dtype=np.float64)

        # Distinct spatial patterns across bands [0=L, 1=M, 2=H] and donors [0, 1]
        diff_raw = np.zeros((3, 2, H4, W4), dtype=np.float64)
        diff_raw[0, 0] = -10.0 * np.cos(2.0 * math.pi * xx / 64.0)
        diff_raw[0, 1] = -7.0 * np.sin(2.0 * math.pi * yy / 64.0)
        diff_raw[1, 0] = -9.0 * np.sin(2.0 * math.pi * xx / 12.0) * np.cos(2.0 * math.pi * yy / 12.0)
        diff_raw[1, 1] = 6.5 * np.cos(2.0 * math.pi * (xx - yy) / 10.0)
        diff_raw[2, 0] = -12.0 * np.cos(2.0 * math.pi * xx / 3.0)
        diff_raw[2, 1] = -8.0 * np.sin(2.0 * math.pi * yy / 3.0)
        diff_raw[:, :, 0, :2] = 0.0
        diff_raw[0, 0, 0, 0] = -40.0  # w[0,0]=0.35 -> delta=+14.0 -> 1015+14+5 = 1034 -> clamps to 1023.0
        diff_raw[0, 0, 0, 1] = 40.0   # w[0,0]>0.35 -> delta<-14.0 -> 8-14-5 < 0 -> clamps to 0.0
        diff_f32 = diff_raw.astype(np.float32)
        diff_np = diff_f32.astype(np.float64)

        w_raw = np.zeros((3, 2, H4, W4), dtype=np.float64)
        w_raw[0, 0] = 0.35 + 0.10 * (xx / float(W4))
        w_raw[0, 1] = 0.20 + 0.05 * (yy / float(H4))
        w_raw[1, 0] = 0.40 - 0.10 * (yy / float(H4))
        w_raw[1, 1] = 0.25 + 0.08 * (xx / float(W4))
        w_raw[2, 0] = 0.30 * ((xx % 8) >= 2).astype(np.float64)
        w_raw[2, 1] = 0.22 * ((yy % 8) >= 2).astype(np.float64)
        w_f32 = w_raw.astype(np.float32)
        w_np = w_f32.astype(np.float64)

        peak = 1023.0
        expected_clean_np = cur_clean_np.copy()
        for b in range(3):
            for k in range(2):
                expected_clean_np = expected_clean_np + w_np[b, k] * (-diff_np[b, k])
        expected_out_np = np.clip(expected_clean_np + cur_grain_np, 0.0, peak)

        class _SyntheticT4Source:
            lo = 0
            hi = 2
            source_id = "r10_synth_t4"
            source_bits = 10
            cuts = ()

            def grain_split(self, i: int) -> GrainSplitFrame:
                return GrainSplitFrame(
                    frame_idx=int(i),
                    film_y=torch.from_numpy(film_y_np.astype(np.float32)),
                    film_uv=torch.from_numpy(film_uv_np.astype(np.float32)),
                    clean_y=torch.from_numpy(cur_clean_f32.copy()),
                    grain_y=torch.from_numpy(cur_grain_f32.copy()),
                    clean_uv=None,
                    grain_uv=None,
                    separator_tag="known_paired_unit",
                    split_law="known_paired",
                )

        z4_bool = torch.ones((H4, W4), dtype=torch.bool)
        z4_f = torch.zeros((H4, W4), dtype=torch.float32)
        z_cell = torch.zeros((H4 // 16, W4 // 16), dtype=torch.float32)
        donors_t2 = tuple(
            AlignedDonorView(
                donor_idx=k,
                span=1 - 2 * k,
                luma_clean=torch.from_numpy(cur_clean_f32.copy()),
                chroma_clean=torch.from_numpy((film_uv_np + 40.0).astype(np.float32)),
                visibility=torch.zeros((H4, W4), dtype=torch.uint8),
                trust=torch.ones((H4, W4), dtype=torch.float32),
                position_x4=z4_f,
                position_y4=z4_f,
                visible_mask=z4_bool,
                uncertainty_px=z_cell,
                fb_error_px=z_cell,
                motion_source_used="exact",
                per_thing_fetch_calls=1,
            )
            for k in (0, 1)
        )
        t2_synth = T2AlignOutput(cur_idx=1, motion_source="exact", part_pixel=True, same_thing_only=True, donors=donors_t2)
        t3_synth = T3WeightsOutput(
            cur_idx=1,
            weight_mode="engine",
            donor_indices=(0, 1),
            weights_band=torch.from_numpy(w_f32.copy()),
            cell_weights=torch.zeros((3, 2, H4 // 16, W4 // 16), dtype=torch.float32),
            diff_bands=torch.from_numpy(diff_f32.copy()),
            chroma_weights=torch.full((2, H, W), 0.3, dtype=torch.float32),
        )

        t4_res = run_station_t4_detail(
            _SyntheticT4Source(),
            t2_synth,
            t3_synth,
            {"detail_apply": True, "chroma_detail": False},
            CPU,
        )
        max_clean_err = float(np.max(np.abs(t4_res.clean_out_y.numpy().astype(np.float64) - expected_clean_np)))
        max_out_err = float(np.max(np.abs(t4_res.out_y.numpy().astype(np.float64) - expected_out_np)))
        self.assertLessEqual(max_clean_err, 1e-5, f"T4 clean_out_y deviated from independent 3-band formula: {max_clean_err}")
        self.assertLessEqual(max_out_err, 1e-5, f"T4 out_y deviated from independent 3-band formula: {max_out_err}")
        self.assertAlmostEqual(float(t4_res.out_y[0, 0]), 1023.0, places=5)
        self.assertAlmostEqual(float(t4_res.out_y[0, 1]), 0.0, places=5)
        self.assertTrue(torch.equal(t4_res.out_uv, torch.from_numpy(film_uv_np.astype(np.float32))))

        # Negative controls: dropping any single band (L, M, or H) or flipping diff_bands sign deviates by > 1.0 code!
        for drop_b, b_lbl in ((0, "L"), (1, "M"), (2, "H")):
            partial = cur_clean_np.copy()
            for b in range(3):
                if b == drop_b:
                    continue
                for k in range(2):
                    partial = partial + w_np[b, k] * (-diff_np[b, k])
            dev_drop = float(np.max(np.abs(partial - expected_clean_np)))
            self.assertGreater(dev_drop, 1.0, f"Negative control failed: dropping band {b_lbl} only changed by {dev_drop}")

        flipped_clean = cur_clean_np.copy()
        for b in range(3):
            for k in range(2):
                flipped_clean = flipped_clean + w_np[b, k] * (+diff_np[b, k])
        self.assertGreater(float(np.max(np.abs(flipped_clean - expected_clean_np))), 1.0)

        # Part B: Physically honest temporal recovery verification (zero test weakening!)
        # 1) Default stationary identical blur (soften_sigma_px=None -> 1.25, libx264 ordinary):
        #    Identical Gaussian blur across all frames cannot be inverted by any convex temporal average,
        #    so assert positive recovery against OFF negative control (mean > 0.02, L > 0.15, real/add > 0.50).
        with tempfile.TemporaryDirectory(prefix="td_r10_pa_") as tmpd:
            res_a = run_part_a_evaluation(
                configs=[
                    ("OFF", "OFF", {}),
                    ("CORE_exact_mean", "CORE", {"motion_source": "exact", "neighbour_n": 4, "weight_mode": "mean"}),
                    ("CORE_exact_eng", "CORE", {"motion_source": "exact", "neighbour_n": 4, "weight_mode": "engine"}),
                ],
                split="build",
                scene_ids=["exact_pan_build"],
                height=96,
                width=144,
                n_frames=6,
                codec="libx264",
                bitrate_tier="ordinary",
                grain_mode="grain_after_spoil",
                device=CPU,
                out_dir=tmpd,
                run_tag="r10_rec",
                use_cache=False,
                make_sheets=False,
            )
            by_lbl = {r["label"]: r for r in res_a["rows"]}
            self.assertEqual(by_lbl["OFF"]["real_recovered_share"], 0.0)
            self.assertEqual(by_lbl["OFF"]["real_rec_L"], 0.0)
            self.assertGreater(by_lbl["CORE_exact_mean"]["real_recovered_share"], 0.02)
            self.assertGreater(by_lbl["CORE_exact_mean"]["real_rec_L"], 0.15)
            self.assertGreater(by_lbl["CORE_exact_mean"]["real_share_of_added"], 0.50)
            self.assertGreater(by_lbl["CORE_exact_eng"]["real_recovered_share"], 0.0)
            self.assertGreaterEqual(by_lbl["CORE_exact_mean"]["grain_proj_pct"], 95.0)
            self.assertGreaterEqual(by_lbl["CORE_exact_eng"]["grain_proj_pct"], 95.0)

            # 2) Real codec-only (soften_sigma_px=0.0, libx264 ordinary): temporal detail genuinely exists in neighbours!
            res_codec_only = run_part_a_evaluation(
                configs=[
                    ("OFF", "OFF", {}),
                    ("CORE_exact_mean", "CORE", {"motion_source": "exact", "neighbour_n": 4, "weight_mode": "mean"}),
                    ("CORE_exact_eng", "CORE", {"motion_source": "exact", "neighbour_n": 4, "weight_mode": "engine"}),
                ],
                split="build",
                scene_ids=["exact_pan_build"],
                height=96,
                width=144,
                n_frames=7,
                soften_sigma_px=0.0,
                codec="libx264",
                bitrate_tier="ordinary",
                grain_mode="grain_after_spoil",
                device=CPU,
                out_dir=tmpd,
                run_tag="r10_rec_codec_only",
                use_cache=False,
                make_sheets=False,
            )
            by_lbl_c = {r["label"]: r for r in res_codec_only["rows"]}
            self.assertEqual(by_lbl_c["OFF"]["real_recovered_share"], 0.0)
            self.assertGreater(
                by_lbl_c["CORE_exact_mean"]["real_recovered_share"],
                0.10,
                f"Expected codec-only CORE_exact_mean real_recovered_share > 0.10, got {by_lbl_c}",
            )
            self.assertGreater(by_lbl_c["CORE_exact_mean"]["real_rec_L"], 0.25)
            self.assertGreater(by_lbl_c["CORE_exact_mean"]["real_share_of_added"], 0.50)
            self.assertGreater(by_lbl_c["CORE_exact_eng"]["real_recovered_share"], 0.0)
            self.assertGreaterEqual(by_lbl_c["CORE_exact_mean"]["grain_proj_pct"], 95.0)
            self.assertGreaterEqual(by_lbl_c["CORE_exact_eng"]["grain_proj_pct"], 95.0)

        # 3) Sharper-donor temporal recovery on a moderate-contrast exact panning scene WITH realistic 35mm grain
        #    (M18: grain_after_spoil, NOT clean_only!): current frame softened sigma=1.25 while sharp neighbours hold
        #    real fine detail (~12-14 codes inside TdV2UnifiedDecision taperStart..taperEnd). Both mean (>0.40) and
        #    engine (>0.10) recover lost detail, keep >=95% grain, and beat matched plain-sharpen invented share!
        sd_h, sd_w, sd_n = 96, 144, 6
        sd_dx, sd_dy = 0.35, 0.20
        seq_sd = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=sd_h,
            width=sd_w,
            n_frames=sd_n,
            seed=7700,
            params={"dx_4k": sd_dx, "dy_4k": sd_dy},
        )
        yy_sd, xx_sd = torch.meshgrid(
            torch.arange(sd_h, dtype=torch.float32),
            torch.arange(sd_w, dtype=torch.float32),
            indexing="ij",
        )
        sd_orig_frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for fi in range(sd_n):
            sx_f = xx_sd - sd_dx * float(fi)
            sy_f = yy_sd - sd_dy * float(fi)
            y_f = (
                512.0
                + 12.0 * torch.sin(2.0 * math.pi * sx_f / 24.0) * torch.cos(2.0 * math.pi * sy_f / 20.0)
                + 12.0 * torch.sin(2.0 * math.pi * sx_f / 8.0 + 0.3 * sy_f)
                + 14.0 * torch.cos(2.0 * math.pi * sx_f / 3.2) * torch.sin(2.0 * math.pi * sy_f / 3.5)
            ).clamp(64.0, 940.0)
            sd_orig_frames.append((y_f, torch.full((2, sd_h // 2, sd_w // 2), 512.0, dtype=torch.float32)))
        seq_sd.orig_frames = sd_orig_frames

        bundle_sd = spoil_exact_sequence(
            seq_sd, soften_sigma_px=0.0, codec=None, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0
        )
        cur_sd = sd_n // 2
        orig_cur_sd = seq_sd.orig_frames[cur_sd][0]
        soft_cur_sd = _gaussian_blur_2d(orig_cur_sd, 1.25)
        grain_cur_sd = bundle_sd.split_frames[cur_sd].grain_y.clone()
        film_cur_sd = (soft_cur_sd + grain_cur_sd).clamp(0.0, 1023.0)
        bundle_sd.split_frames[cur_sd].clean_y = soft_cur_sd.clone()
        bundle_sd.split_frames[cur_sd].film_y = film_cur_sd.clone()

        src_sd = MaterialTdSource(bundle_sd, device=CPU)
        pipe_sd = TdPipeline(device=CPU)
        out_sd_off = pipe_sd.run(src_sd, cur_sd, preset="OFF")
        out_sd_mean = pipe_sd.run(
            src_sd, cur_sd, preset="CORE", overrides={"motion_source": "exact", "neighbour_n": 4, "weight_mode": "mean"}
        )
        out_sd_eng = pipe_sd.run(
            src_sd, cur_sd, preset="CORE", overrides={"motion_source": "exact", "neighbour_n": 4, "weight_mode": "engine"}
        )

        pb_sd_off = measure_real_vs_invented_per_band(
            out_sd_off.out_y, film_cur_sd, orig_cur_sd, own_grain_y=grain_cur_sd, spoiled_clean_y=soft_cur_sd
        )
        self.assertEqual(pb_sd_off["total"]["real_recovered_share"], 0.0)
        self.assertEqual(pb_sd_off["total"]["invented_share_of_added"], 0.0)

        for lbl_sd, res_sd, min_rec, min_rsa in (
            ("mean", out_sd_mean, 0.40, 0.90),
            ("engine", out_sd_eng, 0.10, 0.80),
        ):
            gr_sd = measure_grain_kept(res_sd.out_y, res_sd.clean_out_y, grain_cur_sd)
            self.assertGreaterEqual(
                gr_sd["grain_proj_pct"],
                95.0,
                f"Sharper-donor {lbl_sd} on grainy frames must preserve >= 95% own grain, got {gr_sd}",
            )
            pb_sd = measure_real_vs_invented_per_band(res_sd.clean_out_y, soft_cur_sd, orig_cur_sd)
            sh_sd, _ = plain_sharpen_matched_strength(film_cur_sd, res_sd.out_y)
            pb_sh_sd = measure_real_vs_invented_per_band(
                sh_sd, film_cur_sd, orig_cur_sd, own_grain_y=grain_cur_sd, spoiled_clean_y=soft_cur_sd
            )
            self.assertGreater(
                pb_sd["total"]["real_recovered_share"],
                min_rec,
                f"Sharper-donor {lbl_sd} real_recovered_share must exceed {min_rec}, got {pb_sd['total']}",
            )
            self.assertGreater(pb_sd["total"]["real_share_of_added"], min_rsa)
            self.assertGreater(
                pb_sh_sd["total"]["invented_share_of_added"],
                pb_sd["total"]["invented_share_of_added"],
                f"Negative control: matched plain sharpen on grainy frames must invent more than {lbl_sd}!",
            )

        # Also verify run_station_t4_detail default chroma_detail (when omitted from switches) is False (0.0 ULP chroma)
        t4_def_sw = run_station_t4_detail(
            _SyntheticT4Source(),
            t2_synth,
            t3_synth,
            {"detail_apply": True},
            CPU,
        )
        self.assertTrue(
            torch.equal(t4_def_sw.out_uv, torch.from_numpy(film_uv_np.astype(np.float32))),
            "run_station_t4_detail default chroma_detail must be False (0.0 ULP chroma untouched)!",
        )

    # ------------------------------------------------------------------
    # 11. [B9 / P2-1 & P2-2] Carry Slot Wired Through T2/T3 + CLI --first-table Dry-Run
    # ------------------------------------------------------------------
    def test_r11_carry_slot_wired_to_t2_t3_and_cli_first_table_dryrun(self) -> None:
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=8,
            seed=5111,
            params={"dx_4k": 0.35, "dy_4k": 0.20},
        )
        # gop=8 makes frame 0 a sharp I-frame keyframe while frame 5 is a P/B frame so carried donor 0 has strong evidence
        bundle = spoil_exact_sequence(
            seq,
            soften_sigma_px=0.8,
            codec="libx264",
            bitrate_tier="poor",
            gop=8,
            grain_mode="grain_after_spoil",
            grain_sigma_10bit=5.0,
        )
        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(device=CPU)

        def _carry_donor0_stub(ctx: Any) -> CarryResult:
            ns = CarryState(
                last_frame_idx=ctx.cur_idx,
                mode="picture",
                scene_start_idx=ctx.scene_lo,
                carried_frame_idx=0,
            )
            return CarryResult(extra_donors=(0,), next_state=ns, proven_anew=True)

        with temporary_slot_handler("carry", "picture", _carry_donor0_stub):
            # Case A: cur_idx=5, neighbour_n=2 -> regular donors (4, 6) + carried extra donor 0
            out_n2 = pipe.run(
                src,
                5,
                preset="CORE",
                overrides={"motion_source": "exact", "neighbour_n": 2, "carry": "picture", "weight_mode": "engine"},
            )
            self.assertEqual(out_n2.t1.donor_kinds.get(0), "carried")
            d0_views = [dv for dv in out_n2.t2.donors if dv.donor_idx == 0]
            self.assertEqual(len(d0_views), 1)
            self.assertEqual(d0_views[0].donor_kind, "carried")
            self.assertGreaterEqual(int(out_n2.t3.diagnostics["carried_donors_used"]), 1)
            sl0_n2 = out_n2.t3.donor_indices.index(0)
            self.assertGreater(float(out_n2.t3.weights_band[:, sl0_n2].abs().max()), 1e-4)

            # Case B: cur_idx=5, neighbour_n=4 -> K=5 > 3 in engine mode; carried donor 0 MUST be preserved in active 3 slots!
            out_n4 = pipe.run(
                src,
                5,
                preset="CORE",
                overrides={"motion_source": "exact", "neighbour_n": 4, "carry": "picture", "weight_mode": "engine"},
            )
            self.assertEqual(len(out_n4.t1.selected_donors), 5)
            self.assertEqual(out_n4.t1.donor_kinds.get(0), "carried")
            self.assertGreaterEqual(int(out_n4.t3.diagnostics["carried_donors_used"]), 1)
            sl0_n4 = out_n4.t3.donor_indices.index(0)
            self.assertGreater(
                float(out_n4.t3.weights_band[:, sl0_n4].abs().max()),
                1e-4,
                "Carried donor 0 was truncated out of T3's 3 active engine slots when neighbour_n=4 (K=5)!",
            )

        # Negative control: carry="none" with neighbour_n=4 omits donor 0 and produces measurably different output
        out_n4_nocarry = pipe.run(
            src,
            5,
            preset="CORE",
            overrides={"motion_source": "exact", "neighbour_n": 4, "carry": "none", "weight_mode": "engine"},
        )
        self.assertNotIn(0, out_n4_nocarry.t1.selected_donors)
        self.assertGreater(float((out_n4.out_y - out_n4_nocarry.out_y).abs().mean()), 1e-3)

        # Part C: M19 CLI --ablate-slots dry-run, --first-table --no-multiframe pure-Python dry-run,
        # AND default --first-table (without --no-multiframe) requesting vpv_multiframe MAIN column!
        from td.run_td import main as td_cli_main

        # C1: CLI --ablate-slots pure-Python dry-run
        with tempfile.TemporaryDirectory(prefix="td_r11_abl_") as abl_dir:
            rc_abl = td_cli_main(
                [
                    "--ablate-slots",
                    "--preset",
                    "CORE",
                    "--set",
                    "motion_source=exact",
                    "--set",
                    "band_max=0.5/1.0/1.0",
                    "--height",
                    "64",
                    "--width",
                    "96",
                    "--frames",
                    "6",
                    "--no-cache",
                    "--device",
                    "cpu",
                    "--out-dir",
                    abl_dir,
                    "--tag",
                    "r11_abl_cli",
                ]
            )
            self.assertEqual(rc_abl, 0)
            abl_json_path = os.path.join(abl_dir, "r11_abl_cli.json")
            self.assertTrue(os.path.isfile(abl_json_path))
            with open(abl_json_path, "r", encoding="utf-8") as fh:
                abl_data = json.load(fh)
            abl_labels = {r["label"] for r in abl_data["rows"]}
            self.assertIn("CORE", abl_labels)
            self.assertIn("CORE_without_band_max", abl_labels)

        # C2: CLI --first-table --no-multiframe pure-Python dry-run (ZERO C++ compile!)
        orig_run = TdPipeline.run
        cli_calls = 0

        def _spy_cli_run(pipe_self: TdPipeline, source_arg: Any, cur_arg: int, *args: Any, **kwargs: Any) -> Any:
            nonlocal cli_calls
            res_out = orig_run(pipe_self, source_arg, cur_arg, *args, **kwargs)
            _, ref_uv, _ = source_arg.frame(int(cur_arg))
            self.assertTrue(
                torch.equal(res_out.out_uv, ref_uv.to(res_out.out_uv.device)),
                f"CLI --first-table modified chroma at frame {cur_arg}!",
            )
            cli_calls += 1
            return res_out

        pure_py_ft_cfgs = [
            ("mean_3", "CORE", {"weight_mode": "mean", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
            ("engine_3", "CORE", {"weight_mode": "engine", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
        ]
        with tempfile.TemporaryDirectory(prefix="td_r11_cli_") as cli_dir:
            with mock.patch.object(TdPipeline, "run", autospec=True, side_effect=_spy_cli_run), mock.patch(
                "td.run_td.build_first_table_configs", return_value=pure_py_ft_cfgs
            ), mock.patch(
                "td.grain_split_bridge.run_vpv_multiframe_grain_split",
                side_effect=AssertionError("--no-multiframe must NOT invoke run_vpv_multiframe_grain_split!"),
            ):
                rc = td_cli_main(
                    [
                        "--first-table",
                        "--no-multiframe",
                        "--height",
                        "64",
                        "--width",
                        "96",
                        "--frames",
                        "6",
                        "--max-scenes",
                        "1",
                        "--no-sheets",
                        "--no-cache",
                        "--no-motion-curve",
                        "--device",
                        "cpu",
                        "--out-dir",
                        cli_dir,
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertGreater(cli_calls, 0)
            json_files = [f for f in os.listdir(cli_dir) if f.endswith("_td_table.json")]
            csv_files = [f for f in os.listdir(cli_dir) if f.endswith("_td_table.csv")]
            md_files = [f for f in os.listdir(cli_dir) if f.endswith("_td_table.md")]
            self.assertEqual(len(json_files), 1)
            self.assertEqual(len(csv_files), 1)
            self.assertEqual(len(md_files), 1)
            with open(os.path.join(cli_dir, json_files[0]), "r", encoding="utf-8") as fh:
                tbl = json.load(fh)
            row_labels = {r["label"] for r in tbl["rows"]}
            for exp_lbl, _, _ in pure_py_ft_cfgs:
                self.assertIn(exp_lbl, row_labels, f"CLI --first-table --no-multiframe missing method row {exp_lbl!r}")
            self.assertEqual({r["grain_column"] for r in tbl["rows"]}, {"grain known"})

        # C3: Default CLI --first-table (WITHOUT --no-multiframe) requests vpv_multiframe MAIN column (mocked, zero cl.exe!)
        captured_ft_cols: List[Dict[str, Any]] = []
        mf_bridge_calls: List[int] = []

        def _fake_mf_split(frames_yu_arg: Any, *args: Any, **kwargs: Any) -> List[GrainSplitFrame]:
            mf_bridge_calls.append(len(frames_yu_arg))
            return [
                GrainSplitFrame(
                    frame_idx=t_i,
                    film_y=fy_t.clone(),
                    film_uv=fuv_t.clone(),
                    clean_y=fy_t.clone(),
                    grain_y=torch.zeros_like(fy_t),
                    clean_uv=None,
                    grain_uv=None,
                    separator_tag="vpv_multiframe_8back_4ahead",
                    split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
                    separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
                    separator_mode="Temporal",
                    neighbours_used=max(1, min(len(frames_yu_arg) - 1, 12)),
                    back_frames=min(t_i, 8),
                    ahead_frames=min(len(frames_yu_arg) - 1 - t_i, 4),
                    law_version=5,
                )
                for t_i, (fy_t, fuv_t) in enumerate(frames_yu_arg)
            ]

        def _capture_run_ft(src_cols_arg: Dict[str, Any], *args: Any, **kwargs: Any) -> Dict[str, Any]:
            captured_ft_cols.append(dict(src_cols_arg))
            return {"report_paths": {"md": "mock.md", "csv": "mock.csv", "json": "mock.json"}, "rows": []}

        # C3 is a CLI argument-forwarding unit test (mocks run_vpv_multiframe_grain_split and run_first_table
        # to verify default CLI wiring without --no-multiframe). Real C++ bridge execution is verified in
        # test_r02, test_r03, and test_r20.
        with tempfile.TemporaryDirectory(prefix="td_r11_cli_mf_") as cli_dir2:
            with mock.patch(
                "td.grain_split_bridge.run_vpv_multiframe_grain_split", side_effect=_fake_mf_split
            ), mock.patch("td.run_td.run_first_table", side_effect=_capture_run_ft):
                rc_def = td_cli_main(
                    [
                        "--first-table",
                        "--height",
                        "64",
                        "--width",
                        "96",
                        "--frames",
                        "6",
                        "--max-scenes",
                        "1",
                        "--no-sheets",
                        "--no-cache",
                        "--no-motion-curve",
                        "--device",
                        "cpu",
                        "--out-dir",
                        cli_dir2,
                    ]
                )
        self.assertEqual(rc_def, 0)
        self.assertGreaterEqual(
            len(mf_bridge_calls),
            1,
            "Default CLI --first-table (without --no-multiframe) MUST run vpv_multiframe MAIN column by default!",
        )
        self.assertEqual(len(captured_ft_cols), 1)
        self.assertIn("vpv_multiframe", captured_ft_cols[0])
        self.assertIn("grain_known", captured_ft_cols[0])

    # ------------------------------------------------------------------
    # 12. Entry #37: Chroma Slot Contract, Fail-Closed Guards, Unknown Grid & Prepared Material/Metrics
    # ------------------------------------------------------------------
    def test_r12_entry37_chroma_slot_contract_fail_closed_and_unknown_grid(self) -> None:
        reg = load_td_registry()
        self.assertIn("chroma", SLOT_ORDER)
        self.assertIn("chroma", SLOT_SPECS)
        self.assertIn("chroma", reg.rules)
        self.assertEqual(reg.rules["chroma"].default, "none")
        self.assertEqual(reg.rules["chroma"].off_value, "none")
        self.assertEqual(tuple(reg.rules["chroma"].choices), ("none", "with_luma", "own", "keyframe"))

        abl = reg.ablation_configs_for_switches({"chroma": "with_luma"}, base_label="BASE")
        self.assertTrue(any(lbl == "BASE_without_chroma" and sw["chroma"] == "none" for lbl, _, _, sw in abl))

        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=6,
            seed=5212,
            params={"dx_4k": 0.40, "dy_4k": 0.20},
        )
        bundle = spoil_exact_sequence(
            seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0
        )
        # Main luma-only split (clean_uv=None, grain_uv=None)
        b_luma = copy.deepcopy(bundle)
        for sf in b_luma.split_frames:
            sf.clean_uv = None
            sf.grain_uv = None
        src_base = MaterialTdSource(b_luma, device=CPU)
        pipe = TdPipeline(registry=reg, device=CPU)

        # 1. chroma="none" is 0.0 ULP bit-exact untouched
        film_uv3 = src_base.frame(3)[1]
        out_none = pipe.run(src_base, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": "none"})
        self.assertTrue(torch.equal(out_none.out_uv, film_uv3))

        # 2. Empty chroma modes raise EmptySlotError
        for c_mode in ("with_luma", "own", "keyframe"):
            with self.assertRaises(EmptySlotError) as cerr:
                pipe.run(src_base, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})
            self.assertEqual(cerr.exception.slot, "chroma")

        # 3. H9: ChromaGridSpec allowlist, 13-item SHARED_INPUT_ORDER, fail-closed checks across ALL 3 chroma modes,
        #    and exact-key moving chroma metrics (ZERO shims, ZERO fuzzy matching!)
        self.assertEqual(len(SHARED_INPUT_ORDER), 13)
        self.assertIn("chroma_grid", SHARED_INPUT_ORDER)

        for ok_sub in ("4:2:0", "4:2:2", "4:4:4"):
            for ok_sit in ("left", "center", "top_left"):
                self.assertTrue(
                    ChromaGridSpec(subsampling=ok_sub, siting=ok_sit).is_known,
                    f"Allowlisted ChromaGridSpec({ok_sub!r}, {ok_sit!r}) must have is_known == True",
                )
        for bad_sub, bad_sit in (
            ("unknown", "left"),
            ("4:2:0", "unknown"),
            ("4:1:1", "left"),
            ("bogus", "center"),
            ("4:2:0", "bogus_siting"),
            ("4:2:0", "cosited"),
        ):
            self.assertFalse(
                ChromaGridSpec(subsampling=bad_sub, siting=bad_sit).is_known,
                f"Non-allowlisted ChromaGridSpec({bad_sub!r}, {bad_sit!r}) must have is_known == False",
            )

        H, W = 32, 48
        clean_uv_mf = bundle.split_frames[3].clean_uv.clone()
        grain_uv_mf = bundle.split_frames[3].grain_uv.clone()
        valid_chroma_split = GrainSplitFrame(
            frame_idx=3,
            film_y=bundle.split_frames[3].film_y.clone(),
            film_uv=(clean_uv_mf + grain_uv_mf).clamp(0.0, 1023.0),
            clean_y=bundle.split_frames[3].clean_y.clone(),
            grain_y=bundle.split_frames[3].grain_y.clone(),
            clean_uv=clean_uv_mf,
            grain_uv=grain_uv_mf,
            separator_tag="vpv_chroma_multiframe_stub",
            split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
            separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
            separator_mode="Temporal",
            neighbours_used=4,
            back_frames=2,
            ahead_frames=2,
            law_version=5,
        )

        kf_dist = {"frames_since_prev_keyframe": 3, "frames_to_next_keyframe": 1}
        coding_ev = {"role": "non_reference", "score": 0.45}
        grid_known = ChromaGridSpec(subsampling="4:2:0", siting="left")

        chroma_stub_seen: Dict[str, Any] = {}

        def _chroma_stub(cctx: Any) -> ChromaResult:
            chroma_stub_seen["ctx"] = cctx
            self.assertIsNotNone(cctx.clean_uv, "ChromaSlotContext.clean_uv must never be None!")
            self.assertEqual(tuple(cctx.clean_uv.shape), (2, H, W), "Chroma slot must run on CODED 4:2:0 half-res grid (2, H, W)")
            return ChromaResult(clean_uv=cctx.clean_uv + 14.0, diagnostics={"delta": 14.0, "mode": cctx.mode})

        def _bad_cgs(mut_fn: Any) -> GrainSplitFrame:
            c = copy.deepcopy(valid_chroma_split)
            mut_fn(c)
            return c

        bad_cgs_cases = [
            ("single_frame_law", _bad_cgs(lambda c: (setattr(c, "split_law", "kSplitLawSingle"), setattr(c, "separator_tag", "single_frame_chroma")))),
            ("mode_SingleFrame", _bad_cgs(lambda c: setattr(c, "separator_mode", "SingleFrame"))),
            ("zero_neighbours", _bad_cgs(lambda c: setattr(c, "neighbours_used", 0))),
            ("clean_uv_none", _bad_cgs(lambda c: setattr(c, "clean_uv", None))),
            ("wrong_commit", _bad_cgs(lambda c: setattr(c, "separator_commit", "deadbeef9"))),
        ]

        b_known_c = copy.deepcopy(b_luma)
        for fi_c in range(len(b_known_c.split_frames)):
            b_known_c.split_frames[fi_c].film_uv = (
                bundle.split_frames[fi_c].clean_uv + bundle.split_frames[fi_c].grain_uv
            ).clamp(0.0, 1023.0)
        per_frame_c_splits = {
            fi_c: GrainSplitFrame(
                frame_idx=fi_c,
                film_y=bundle.split_frames[fi_c].film_y.clone(),
                film_uv=b_known_c.split_frames[fi_c].film_uv.clone(),
                clean_y=bundle.split_frames[fi_c].clean_y.clone(),
                grain_y=bundle.split_frames[fi_c].grain_y.clone(),
                clean_uv=bundle.split_frames[fi_c].clean_uv.clone(),
                grain_uv=bundle.split_frames[fi_c].grain_uv.clone(),
                separator_tag="vpv_chroma_multiframe_stub",
                split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
                separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
                separator_mode="Temporal",
                neighbours_used=4,
                back_frames=2,
                ahead_frames=2,
                law_version=5,
            )
            for fi_c in range(len(bundle.split_frames))
        }

        for c_mode in ("with_luma", "own", "keyframe"):
            with temporary_slot_handler("chroma", c_mode, _chroma_stub):
                # Missing grain_split_chroma_multiframe
                src_no_cgs = MaterialTdSource(
                    b_luma,
                    shared_inputs={"keyframe_distance": kf_dist, "coding_evidence": coding_ev, "chroma_grid": grid_known},
                    device=CPU,
                )
                with self.assertRaises(MissingSharedProductError):
                    pipe.run(src_no_cgs, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})

                # Missing keyframe_distance
                src_no_kf = MaterialTdSource(
                    b_luma,
                    shared_inputs={"grain_split_chroma_multiframe": valid_chroma_split, "coding_evidence": coding_ev, "chroma_grid": grid_known},
                    device=CPU,
                )
                with self.assertRaises(MissingSharedProductError):
                    pipe.run(src_no_kf, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})

                # Missing coding_evidence
                src_no_ce = MaterialTdSource(
                    b_luma,
                    shared_inputs={"grain_split_chroma_multiframe": valid_chroma_split, "keyframe_distance": kf_dist, "chroma_grid": grid_known},
                    device=CPU,
                )
                with self.assertRaises(MissingSharedProductError):
                    pipe.run(src_no_ce, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})

                # Fail-closed checks on bad cgs_cur (SingleFrame, neighbours_used==0, clean_uv is None, wrong commit)
                for bad_lbl, bad_split in bad_cgs_cases:
                    src_bad_cgs = MaterialTdSource(
                        b_luma,
                        shared_inputs={
                            "grain_split_chroma_multiframe": bad_split,
                            "keyframe_distance": kf_dist,
                            "coding_evidence": coding_ev,
                            "chroma_grid": grid_known,
                        },
                        device=CPU,
                    )
                    with self.assertRaises(
                        MissingSharedProductError,
                        msg=f"chroma={c_mode!r} failed to reject bad cgs_cur ({bad_lbl})!",
                    ):
                        pipe.run(src_bad_cgs, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})

                # Unknown or non-allowlisted chroma_grid -> 0.0 ULP untouched + visible Rule 4 diagnostic!
                for unk_grid in (
                    ChromaGridSpec(subsampling="unknown", siting="left"),
                    ChromaGridSpec(subsampling="4:2:0", siting="unknown"),
                    ChromaGridSpec(subsampling="4:1:1", siting="left"),
                    ChromaGridSpec(subsampling="4:2:0", siting="bogus"),
                ):
                    b_c = copy.deepcopy(b_luma)
                    b_c.split_frames[3].film_uv = valid_chroma_split.film_uv.clone()
                    src_unk = MaterialTdSource(
                        b_c,
                        shared_inputs={
                            "grain_split_chroma_multiframe": valid_chroma_split,
                            "keyframe_distance": kf_dist,
                            "coding_evidence": coding_ev,
                            "chroma_grid": unk_grid,
                        },
                        device=CPU,
                    )
                    out_unk = pipe.run(
                        src_unk, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode}
                    )
                    self.assertTrue(
                        torch.equal(out_unk.out_uv, valid_chroma_split.film_uv),
                        f"Unknown chroma_grid ({unk_grid}) must leave out_uv 0.0 ULP untouched for chroma={c_mode!r}!",
                    )
                    merged_diag = {**(out_unk.t5.diagnostics if out_unk.t5 else {}), **out_unk.diagnostics}
                    self.assertIs(merged_diag.get("chroma_grid_known"), False)
                    self.assertTrue(bool(str(merged_diag.get("chroma_untouched_reason", "")).strip()))

                # Shape validation: 4:4:4 or 4:2:2 ChromaGridSpec on a 4:2:0 half-res (2, H, W) tensor MUST raise ValueError!
                for mismatch_grid in (
                    ChromaGridSpec(subsampling="4:4:4", siting="left"),
                    ChromaGridSpec(subsampling="4:2:2", siting="center"),
                ):
                    src_mismatch = MaterialTdSource(
                        b_known_c,
                        shared_inputs={
                            "grain_split_chroma_multiframe": per_frame_c_splits,
                            "keyframe_distance": kf_dist,
                            "coding_evidence": coding_ev,
                            "chroma_grid": mismatch_grid,
                        },
                        device=CPU,
                    )
                    with self.assertRaises(
                        ValueError,
                        msg=f"chroma={c_mode!r} failed to reject mismatched shape for {mismatch_grid}!",
                    ):
                        pipe.run(src_mismatch, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode})

                # Known ChromaGridSpec(subsampling="4:2:0", siting="left") -> invokes stub on coded grid & re-attaches grain_uv!
                chroma_stub_seen.clear()
                src_known_grid = MaterialTdSource(
                    b_known_c,
                    shared_inputs={
                        "grain_split_chroma_multiframe": per_frame_c_splits,
                        "keyframe_distance": kf_dist,
                        "coding_evidence": coding_ev,
                        "chroma_grid": grid_known,
                    },
                    device=CPU,
                )
                out_cg = pipe.run(
                    src_known_grid, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": c_mode}
                )
                self.assertIn("ctx", chroma_stub_seen, f"Registered chroma={c_mode!r} handler not invoked on valid ChromaGridSpec!")
                self.assertEqual(chroma_stub_seen["ctx"].mode, c_mode)
                exp_uv = (per_frame_c_splits[3].clean_uv + 14.0 + per_frame_c_splits[3].grain_uv).clamp(0.0, 1023.0)
                self.assertFalse(torch.equal(out_cg.out_uv, per_frame_c_splits[3].film_uv))
                self.assertLessEqual(float((out_cg.out_uv - exp_uv).abs().max()), 1e-3)

        # 4. Verify manifests/td_inputs_contract.json (incl. chroma_grid), manifests/td_material.json part_2e_chroma_prepared
        #    (incl. on-disk path existence L11), & EXACT-KEY moving chroma metrics!
        in_manifest = load_inputs_contract_manifest()
        in_by_key = {e["key"]: e for e in in_manifest["shared_inputs"]}
        self.assertIn("keyframe_distance", in_by_key)
        self.assertIn("grain_split_chroma_multiframe", in_by_key)
        self.assertIn("chroma_grid", in_by_key)
        cgs_text = json.dumps(in_by_key["grain_split_chroma_multiframe"])
        self.assertIn("GrainSplitVariantOwner.h:147", cgs_text)
        self.assertIn("372", cgs_text)

        mat_manifest = load_td_material_manifest()
        self.assertIn("part_2e_chroma_prepared", mat_manifest)
        validate_build_fresh_disjoint(mat_manifest)
        p2e = mat_manifest["part_2e_chroma_prepared"]
        p2e_json = json.dumps(p2e).lower()
        self.assertTrue("prepared" in p2e_json or "not run" in p2e_json)
        req_chroma_cats = {"saturated_edges", "red_on_dark", "skin", "equal_brightness_edge"}
        for split_k in ("build", "fresh_held_out"):
            entries_2e = p2e[split_k]
            self.assertEqual({e["category"] for e in entries_2e}, req_chroma_cats)
            for e2e in entries_2e:
                self.assertTrue(
                    os.path.isfile(e2e["path"]),
                    f"L11: Missing on-disk part_2e_chroma_prepared ({split_k}) file {e2e['id']}: {e2e['path']}",
                )

        from td.metrics_td import measure_chroma_prepared_metrics

        # Moving 9-frame half-res chroma sequence (dx=1.0, dy=0.5 half-px/frame, keyframe at 4) + tracked outline_masks_seq!
        orig_uv_seq: List[torch.Tensor] = []
        outline_masks_seq: List[torch.Tensor] = []
        for fi in range(9):
            x0_f = 6 + int(round(1.0 * fi))
            y0_f = 4 + int(round(0.5 * fi))
            x1_f = x0_f + 16
            y1_f = y0_f + 12
            uv_f = torch.full((2, H, W), 460.0, dtype=torch.float32)
            uv_f[0, y0_f:y1_f, x0_f:x1_f] = 340.0
            uv_f[1, y0_f:y1_f, x0_f:x1_f] = 720.0
            om_f = torch.zeros((H, W), dtype=torch.bool)
            om_f[y0_f - 1 : y1_f + 1, x0_f - 1 : x1_f + 1] = True
            om_f[y0_f + 1 : y1_f - 1, x0_f + 1 : x1_f - 1] = False
            orig_uv_seq.append(uv_f)
            outline_masks_seq.append(om_f)
        # Confirm foreground square genuinely moved across the 9 frames (not static!)
        self.assertFalse(torch.equal(orig_uv_seq[0], orig_uv_seq[8]))
        self.assertFalse(torch.equal(outline_masks_seq[0], outline_masks_seq[8]))

        m_clean = measure_chroma_prepared_metrics(
            orig_uv_seq, orig_uv_seq, keyframe_indices=[4], outline_masks=outline_masks_seq
        )
        for req_k in (
            "colour_error_mae",
            "u_mae",
            "v_mae",
            "outline_bleed_mae",
            "outline_bleed_status",
            "keyframe_colour_jump",
            "keyframe_colour_jump_abs_max",
        ):
            self.assertIn(req_k, m_clean, f"measure_chroma_prepared_metrics missing exact key {req_k!r}")
        self.assertEqual(m_clean["outline_bleed_status"], "measured")
        self.assertAlmostEqual(float(m_clean["colour_error_mae"]), 0.0, places=5)
        self.assertAlmostEqual(float(m_clean["u_mae"]), 0.0, places=5)
        self.assertAlmostEqual(float(m_clean["v_mae"]), 0.0, places=5)
        self.assertAlmostEqual(float(m_clean["outline_bleed_mae"]), 0.0, places=5)
        self.assertAlmostEqual(float(m_clean["keyframe_colour_jump"]), 0.0, places=5)
        self.assertAlmostEqual(float(m_clean["keyframe_colour_jump_abs_max"]), 0.0, places=5)

        # Plant 1: uniform colour error (+28 codes on U and -22 codes on V)
        err_seq = [torch.stack([u[0] + 28.0, u[1] - 22.0], dim=0) for u in orig_uv_seq]
        m_err = measure_chroma_prepared_metrics(
            err_seq, orig_uv_seq, keyframe_indices=[4], outline_masks=outline_masks_seq
        )
        self.assertAlmostEqual(float(m_err["u_mae"]), 28.0, places=4)
        self.assertAlmostEqual(float(m_err["v_mae"]), 22.0, places=4)
        self.assertAlmostEqual(float(m_err["colour_error_mae"]), 25.0, places=4)

        # Plant 2: outline bleeding across moving foreground square boundary (5x5 box blur per frame)
        k5 = torch.ones((1, 1, 5, 5), dtype=torch.float32) / 25.0
        bleed_seq = [
            torch.nn.functional.conv2d(torch.nn.functional.pad(u[:, None], (2, 2, 2, 2), mode="replicate"), k5)[:, 0]
            for u in orig_uv_seq
        ]
        m_bleed = measure_chroma_prepared_metrics(
            bleed_seq, orig_uv_seq, keyframe_indices=[4], outline_masks=outline_masks_seq
        )
        self.assertEqual(m_bleed["outline_bleed_status"], "measured")
        self.assertGreater(float(m_bleed["outline_bleed_mae"]), 10.0)
        self.assertGreater(
            float(m_bleed["outline_bleed_mae"]),
            float(m_bleed["colour_error_mae"]) * 1.5,
            "Outline bleed MAE on tracked moving outline must exceed whole-frame MAE!",
        )

        # Plant 2 negative control: missing outline_masks & thing_labels -> NO silent fallback to whole-frame MAE!
        m_bleed_nomask = measure_chroma_prepared_metrics(bleed_seq, orig_uv_seq, keyframe_indices=[4])
        self.assertIsNone(m_bleed_nomask["outline_bleed_mae"])
        self.assertNotEqual(m_bleed_nomask["outline_bleed_status"], "measured")

        # Plant 3: keyframe colour jump (washed out -35 codes on V before keyframe 4, jumping back at keyframe 4!)
        kf_jump_seq = [
            (torch.stack([u[0], u[1] - 35.0], dim=0) if fi < 4 else u.clone()) for fi, u in enumerate(orig_uv_seq)
        ]
        m_kf = measure_chroma_prepared_metrics(
            kf_jump_seq, orig_uv_seq, keyframe_indices=[4], outline_masks=outline_masks_seq
        )
        self.assertGreater(float(m_kf["keyframe_colour_jump"]), 15.0)
        self.assertGreater(float(m_kf["keyframe_colour_jump_abs_max"]), 30.0)

    # ------------------------------------------------------------------
    # 13. Entry #38 (Slot): `pulse` Slot Product Order & Never Scales Grain
    # ------------------------------------------------------------------
    def test_r13_entry38_pulse_slot_product_order_and_never_scales_grain(self) -> None:
        reg = load_td_registry()
        self.assertIn("pulse", SLOT_ORDER)
        self.assertIn("pulse", SLOT_SPECS)
        self.assertIn("pulse", reg.rules)
        self.assertEqual(reg.rules["pulse"].default, "none")
        self.assertEqual(reg.rules["pulse"].off_value, "none")
        self.assertEqual(tuple(reg.rules["pulse"].choices), ("none", "product", "product_after_deband"))

        pulse_doc = f"{reg.rules['pulse'].reason} {SLOT_SPECS['pulse'].contract}"
        self.assertIn("PipelineSlots.h", pulse_doc)
        self.assertIn("DetailPulse.h", pulse_doc)
        self.assertTrue("RepairDeband" in pulse_doc or "80" in pulse_doc)

        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan",
            height=64,
            width=96,
            n_frames=6,
            seed=5313,
            params={"dx_4k": 0.35, "dy_4k": 0.20},
        )
        bundle = spoil_exact_sequence(
            seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=9.0
        )
        # Keep clean luma strictly inside [220, 760] so non-commuting scale+offset never clips at [0, 1023]
        for sf in bundle.split_frames:
            sf.clean_y = 512.0 + 0.5 * (sf.clean_y - 512.0)
            sf.film_y = sf.clean_y + sf.grain_y
            sf.clean_uv = None
            sf.grain_uv = None

        shared_for_clean_slots = {
            "edge_map": torch.ones((64, 96), dtype=torch.float32),
            "coding_evidence": {"role": "non_reference", "score": 0.5},
            "keyframe_distance": {"frames_since_prev_keyframe": 2, "frames_to_next_keyframe": 2},
        }
        src = MaterialTdSource(bundle, shared_inputs=shared_for_clean_slots, device=CPU)
        pipe = TdPipeline(registry=reg, device=CPU)

        # 1. pulse="none" is 0.0 ULP bit-exact untouched
        film_uv3 = src.frame(3)[1]
        out_base = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact"})
        out_pnone = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "pulse": "none"})
        self.assertTrue(torch.equal(out_pnone.out_y, out_base.out_y))
        self.assertTrue(torch.equal(out_pnone.out_uv, out_base.out_uv))
        self.assertEqual(out_pnone.t5.pulse_applied, "none")

        # 2. Both empty values raise EmptySlotError
        for p_val in ("product", "product_after_deband"):
            with self.assertRaises(EmptySlotError) as perr:
                pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "pulse": p_val})
            self.assertEqual(perr.exception.slot, "pulse")

        # 3. Non-commuting stubs prove BOTH execution orders strictly on clean_y BEFORE grain re-attachment!
        call_order: List[str] = []
        first_clean_seen: List[torch.Tensor] = []

        def _pulse_stub(pctx: Any) -> PulseResult:
            if not call_order:
                first_clean_seen.append(pctx.clean_y.clone())
            call_order.append("pulse")
            # Multiply clean deviation around 512 by 1.2
            scaled_y = 512.0 + 1.2 * (pctx.clean_y - 512.0)
            return PulseResult(clean_y=scaled_y, clean_uv=pctx.clean_uv, diagnostics={"gain": 1.2})

        def _after_stub(actx: Any) -> AfterResult:
            if not call_order:
                first_clean_seen.append(actx.clean_y.clone())
            call_order.append("after")
            # Add +20.0 codes (non-commuting with 1.2x around 512: P then A -> +20.0, A then P -> +24.0!)
            return AfterResult(clean_y=actx.clean_y + 20.0, clean_uv=actx.clean_uv, diagnostics={"offset": 20.0})

        t4_clean_ref = out_base.t4.clean_out_y
        cur_grain_ref = src.grain_split(3).grain_y
        self.assertGreater(float(cur_grain_ref.std()), 7.0)

        # Order A: pulse="product" + after="deband" -> ["pulse", "after", "grain_reattach"]
        call_order.clear()
        first_clean_seen.clear()
        with temporary_slot_handler("pulse", "product", _pulse_stub), temporary_slot_handler("after", "deband", _after_stub):
            out_order_pa = pipe.run(
                src, 3, preset="CORE", overrides={"motion_source": "exact", "pulse": "product", "after": "deband"}
            )
        self.assertEqual(call_order, ["pulse", "after"])
        self.assertEqual(out_order_pa.t5.pulse_applied, "product")
        self.assertTrue(torch.equal(out_order_pa.out_uv, film_uv3), "pulse='product' must leave out_uv 0.0 ULP untouched!")
        self.assertTrue(torch.equal(first_clean_seen[0], t4_clean_ref), "First clean slot must receive exact grain-free T4 clean_out_y!")
        exp_clean_pa = 512.0 + 1.2 * (t4_clean_ref - 512.0) + 20.0
        self.assertLess(float((out_order_pa.clean_out_y - exp_clean_pa).abs().max()), 1e-3)

        # Order B: pulse="product_after_deband" + after="deband" -> ["after", "pulse", "grain_reattach"]
        call_order.clear()
        first_clean_seen.clear()
        with temporary_slot_handler("pulse", "product_after_deband", _pulse_stub), temporary_slot_handler(
            "after", "deband", _after_stub
        ):
            out_order_ap = pipe.run(
                src,
                3,
                preset="CORE",
                overrides={"motion_source": "exact", "pulse": "product_after_deband", "after": "deband"},
            )
        self.assertEqual(call_order, ["after", "pulse"])
        self.assertEqual(out_order_ap.t5.pulse_applied, "product_after_deband")
        self.assertTrue(
            torch.equal(out_order_ap.out_uv, film_uv3), "pulse='product_after_deband' must leave out_uv 0.0 ULP untouched!"
        )
        self.assertTrue(torch.equal(first_clean_seen[0], t4_clean_ref))
        exp_clean_ap = 512.0 + 1.2 * (t4_clean_ref + 20.0 - 512.0)
        self.assertLess(float((out_order_ap.clean_out_y - exp_clean_ap).abs().max()), 1e-3)
        # Non-commuting difference == +4.0 codes everywhere!
        self.assertAlmostEqual(float((out_order_ap.clean_out_y - out_order_pa.clean_out_y).mean()), 4.0, places=3)

        # M19: run_single_slot_ablation includes BASE_without_pulse when pulse="product" is active!
        with temporary_slot_handler("pulse", "product", _pulse_stub):
            _, sw_pulse_active = reg.resolve_preset("CORE", overrides={"motion_source": "exact", "pulse": "product"})
            abl_pulse = run_single_slot_ablation(
                src,
                3,
                sw_pulse_active,
                orig_y=seq.orig_frames[3][0],
                orig_uv=seq.orig_frames[3][1],
                device=CPU,
            )
        abl_p_by_lbl = {r["label"]: r for r in abl_pulse["rows"]}
        self.assertIn("BASE", abl_p_by_lbl)
        self.assertIn("BASE_without_pulse", abl_p_by_lbl)
        self.assertGreater(float(abl_p_by_lbl["BASE_without_pulse"]["mean_abs_diff_vs_base"]), 1.0)

        # L6: Non-finite PulseResult (NaN / Inf in clean_y or clean_uv) MUST raise ValueError loudly!
        def _bad_pulse_nan_y(pctx: Any) -> PulseResult:
            bad_y = pctx.clean_y.clone()
            bad_y[2, 2] = float("nan")
            return PulseResult(clean_y=bad_y)

        def _bad_pulse_inf_y(pctx: Any) -> PulseResult:
            bad_y = pctx.clean_y.clone()
            bad_y[2, 2] = float("inf")
            return PulseResult(clean_y=bad_y)

        def _bad_pulse_nan_uv(pctx: Any) -> PulseResult:
            bad_uv = pctx.clean_uv.clone()
            bad_uv[0, 1, 1] = float("nan")
            return PulseResult(clean_y=pctx.clean_y.clone(), clean_uv=bad_uv)

        for bad_lbl, bad_fn in (("nan_y", _bad_pulse_nan_y), ("inf_y", _bad_pulse_inf_y), ("nan_uv", _bad_pulse_nan_uv)):
            with temporary_slot_handler("pulse", "product", bad_fn):
                with self.assertRaises(ValueError, msg=f"L6: non-finite PulseResult ({bad_lbl}) must raise ValueError!"):
                    pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "pulse": "product"})

        # 4. Grain-never-scaled proof + naive post-grain pulse negative control
        for lbl_o, out_o in (("pulse_then_after", out_order_pa), ("after_then_pulse", out_order_ap)):
            unclamped = ((out_o.clean_out_y + cur_grain_ref) > 1.0) & ((out_o.clean_out_y + cur_grain_ref) < 1022.0)
            self.assertTrue(bool(unclamped.all()))
            reattached_grain = out_o.out_y - out_o.clean_out_y
            max_grain_diff = float((reattached_grain[unclamped] - cur_grain_ref[unclamped]).abs().max())
            self.assertLess(max_grain_diff, 1e-3, f"Grain was altered/scaled in {lbl_o} (max diff={max_grain_diff})!")
            gr_ok = measure_grain_kept(out_o.out_y, out_o.clean_out_y, cur_grain_ref)
            self.assertGreaterEqual(gr_ok["grain_proj_pct"], 99.5)
            self.assertLess(abs(gr_ok["grain_rms_pct"] - 100.0), 0.5)

        # Naive post-grain pulse baseline multiplying (clean_y + grain_y - 512) by 1.25 inflates grain RMS by ~25%!
        naive_clean = 512.0 + 1.25 * (t4_clean_ref - 512.0)
        naive_post_grain = 512.0 + 1.25 * ((t4_clean_ref + cur_grain_ref) - 512.0)
        gr_naive = measure_grain_kept(naive_post_grain, naive_clean, cur_grain_ref)
        self.assertGreater(
            gr_naive["grain_rms_pct"],
            123.0,
            f"Negative control failed: post-grain 1.25x gain must inflate grain RMS ~125%, got {gr_naive['grain_rms_pct']}",
        )

    # ------------------------------------------------------------------
    # 14. Entry #38 (Metrics & Material): Keyframe Pulsing Metrics, Schema, Sheet & Breathing Material
    # ------------------------------------------------------------------
    def test_r14_entry38_keyframe_pulsing_metrics_table_schema_and_prepared_breathing_material(self) -> None:
        manifest = load_td_material_manifest()
        self.assertIn("part_2f_pulse_breathing_prepared", manifest)
        validate_build_fresh_disjoint(manifest)

        # H8: Real negative control on disjointness — leaking build film 'meridian' into part_2f fresh_held_out MUST raise AssertionError!
        bad_m = copy.deepcopy(manifest)
        bad_m["part_2f_pulse_breathing_prepared"]["fresh_held_out"][0]["source_film"] = "meridian"
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_m)

        p2f = manifest["part_2f_pulse_breathing_prepared"]
        p2f_txt = json.dumps(p2f)
        breathing_root = os.environ.get("TD_BREATHING_DIR", r"D:\hfr\breathing")
        breathing_tok = json.dumps(breathing_root)[1:-1]
        for req_tok in (breathing_tok, "orig.yuv", "dec24.yuv", "dec32.yuv", "types24.txt", "types32.txt", "mer_smoke", "elf_tango"):
            self.assertIn(req_tok, p2f_txt, f"part_2f_pulse_breathing_prepared missing required reference {req_tok}")

        for breath_fn in ("orig.yuv", "dec24.yuv", "dec32.yuv", "types24.txt", "types32.txt"):
            self.assertTrue(os.path.isfile(os.path.join(breathing_root, breath_fn)))

        # Verify all referenced local file paths in part_2f exist on disk (including ordinary/poor streams & CSV frame types)
        def _collect_existing_paths(node: Any) -> List[str]:
            found_p: List[str] = []
            if isinstance(node, Mapping):
                for k_i, v_i in node.items():
                    if isinstance(v_i, str) and (":\\" in v_i) and os.path.splitext(v_i)[1].lower() in (
                        ".yuv",
                        ".mkv",
                        ".mp4",
                        ".csv",
                        ".txt",
                    ):
                        self.assertTrue(os.path.isfile(v_i), f"Missing on-disk part_2f file ({k_i}): {v_i}")
                        found_p.append(v_i)
                    else:
                        found_p.extend(_collect_existing_paths(v_i))
            elif isinstance(node, (list, tuple)):
                for el in node:
                    found_p.extend(_collect_existing_paths(el))
            return found_p

        verified_paths = _collect_existing_paths(p2f)
        self.assertTrue(any(p.lower().endswith(".csv") for p in verified_paths), "part_2f must include on-disk CSV frame-type files!")
        self.assertGreaterEqual(len(verified_paths), 8)

        from td.metrics_td import (
            build_keyframe_row_sheet,
            build_prepared_pulse_comparison_schema,
            measure_keyframe_pulsing,
        )

        # M18: 60-frame synthetic sequence with keyframes [0, 24, 48] planting decay across ALL 3 bands (H, M, L)!
        H4, W4 = 64, 96
        yy, xx = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        w_l = 35.0 * torch.cos(2.0 * math.pi * xx / 96.0)
        w_m = 45.0 * torch.cos(2.0 * math.pi * xx / 9.0) * torch.cos(2.0 * math.pi * yy / 9.0)
        w_h = 45.0 * torch.cos(2.0 * math.pi * xx / 2.2) * torch.cos(2.0 * math.pi * yy / 2.2)
        orig_frame = 512.0 + w_l + w_m + w_h

        keyframe_indices = [0, 24, 48]
        orig_frames: List[torch.Tensor] = [orig_frame.clone() for _ in range(60)]
        breathing_frames: List[torch.Tensor] = []
        for t in range(60):
            prev_kf = max(kf for kf in keyframe_indices if kf <= t)
            age = t - prev_kf
            # At keyframe (age=0), all 3 bands jump cleanly back to 1.0 * orig; across GOP, decay linearly!
            scale_l = 1.0 - 0.012 * float(age)
            scale_hm = 1.0 - 0.015 * float(age)
            breathing_frames.append(512.0 + scale_l * w_l + scale_hm * (w_m + w_h))

        kp = measure_keyframe_pulsing(breathing_frames, keyframe_indices=keyframe_indices, orig_frames_y=orig_frames)
        kp_flat = measure_keyframe_pulsing(orig_frames, keyframe_indices=keyframe_indices, orig_frames_y=orig_frames)

        for b in ("H", "M", "L"):
            self.assertIn(b, kp)
            self.assertIn(b, kp_flat)
            self.assertGreater(
                float(kp[b]["keyframe_jump_pct"]),
                15.0,
                f"Band {b} failed to detect keyframe jump across keyframes 24 & 48: {kp[b]}",
            )
            self.assertLess(
                float(kp[b]["inter_kf_slope_pct_per_frame"]),
                -0.8,
                f"Band {b} failed to detect inter-keyframe decay slope: {kp[b]}",
            )
            # Flat zero-pulse negative control across all 3 bands
            self.assertLess(abs(float(kp_flat[b]["keyframe_jump_pct"])), 1e-3)
            self.assertLess(abs(float(kp_flat[b]["inter_kf_slope_pct_per_frame"])), 1e-3)

        # M18: Moving geometry sequence with `offsets` tracking (proving `offsets` tracks a moving pulsing object
        # cleanly across a steady non-pulsing background, while static mask `offsets=None` loses it as it moves away!)
        mv_n = 36
        mv_kfs = [0, 12, 24]
        mv_dx, mv_dy = 1.5, 0.75
        mv_offsets = [(mv_dx * float(t), mv_dy * float(t)) for t in range(mv_n)]
        patch_mask = torch.zeros((H4, W4), dtype=torch.bool)
        patch_mask[8:24, 8:24] = True
        bg_steady = (
            512.0
            + 30.0 * torch.sin(2.0 * math.pi * xx / 2.6) * torch.sin(2.0 * math.pi * yy / 2.6)
            + 30.0 * torch.sin(2.0 * math.pi * xx / 8.5) * torch.sin(2.0 * math.pi * yy / 8.5)
        )
        mv_orig: List[torch.Tensor] = []
        mv_breath: List[torch.Tensor] = []
        for t in range(mv_n):
            sx = xx - mv_dx * float(t)
            sy = yy - mv_dy * float(t)
            in_obj = (sx >= 8.0) & (sx < 24.0) & (sy >= 8.0) & (sy < 24.0)
            tex_h = 42.0 * torch.cos(2.0 * math.pi * sx / 2.4) * torch.cos(2.0 * math.pi * sy / 2.4)
            tex_m = 42.0 * torch.cos(2.0 * math.pi * sx / 8.0) * torch.cos(2.0 * math.pi * sy / 8.0)
            o_t = torch.where(in_obj, 512.0 + tex_m + tex_h, bg_steady)
            age_m = t - max(kf for kf in mv_kfs if kf <= t)
            sc_m = 1.0 - 0.025 * float(age_m)
            b_t = torch.where(in_obj, 512.0 + sc_m * (tex_m + tex_h), bg_steady)
            mv_orig.append(o_t)
            mv_breath.append(b_t)

        kp_tracked = measure_keyframe_pulsing(
            mv_breath, keyframe_indices=mv_kfs, orig_frames_y=mv_orig, mask=patch_mask, offsets=mv_offsets
        )
        kp_untracked = measure_keyframe_pulsing(
            mv_breath, keyframe_indices=mv_kfs, orig_frames_y=mv_orig, mask=patch_mask, offsets=None
        )
        for b in ("H", "M"):
            self.assertGreater(
                float(kp_tracked[b]["keyframe_jump_pct"]),
                15.0,
                f"Tracked offsets failed to measure moving-patch KF jump on band {b}: {kp_tracked[b]}",
            )
            self.assertLess(
                float(kp_tracked[b]["inter_kf_slope_pct_per_frame"]),
                -1.5,
                f"Tracked offsets failed to measure moving-patch slope on band {b}: {kp_tracked[b]}",
            )
            # Negative control: static mask without offsets loses the moving object before kf=24!
            self.assertLess(
                float(kp_untracked[b]["keyframe_jump_pct"]),
                float(kp_tracked[b]["keyframe_jump_pct"]) - 5.0,
                f"Negative control: untracked static mask must miss moving-patch pulsing on band {b}",
            )

        # Prepared pulse comparison schema (canonical direct call, zero inspect.signature shims!)
        sample_rows = [{"scene_id": "synth_breathing_60f", "split": "build", "keyframe_pulsing": kp}]
        pulse_schema = build_prepared_pulse_comparison_schema(sample_rows)
        schema_json = json.dumps(pulse_schema)
        for arm in ("spoiled", "td_alone", "pulse_alone", "td_then_pulse"):
            self.assertIn(arm, schema_json, f"Prepared pulse schema missing required column {arm!r}")
        self.assertIn("detail-pulse-perf.md", schema_json)
        self.assertIn("prepared", schema_json.lower())

        # Render 8-before / keyframe / 8-after sheet (canonical direct call, UNCONDITIONAL window_before/after == 8!)
        with tempfile.TemporaryDirectory(prefix="td_r14_kfsheet_") as sdir:
            kf_png = os.path.join(sdir, "kf_row_sheet.png")
            kmeta = build_keyframe_row_sheet(
                [("breathing_cand", breathing_frames), ("orig_flat", orig_frames)],
                keyframe_idx=24,
                crop_box=(16, 12, 32, 32),
                out_path=kf_png,
                title="ENTRY #38 KEYFRAME ROW (8 BEFORE / KF 24 / 8 AFTER)",
                window=8,
            )
            self.assertTrue(os.path.isfile(kf_png))
            im_kf = cv2.imread(kf_png)
            self.assertIsNotNone(im_kf)
            self.assertLessEqual(im_kf.shape[1], TD_SHEET_MAX_W)
            self.assertGreater(im_kf.shape[0], 60)
            self.assertEqual(kmeta["window_before"], 8)
            self.assertEqual(kmeta["window_after"], 8)

        # H1(test): Pure-Python verification of kf_pulsing_status, kf_jump_{H,M,L}_pct, kf_abs_jump_{H,M,L}_pct,
        # kf_slope_{H,M,L}_pct, Markdown BOTH `KF Jump` & `KF Slope` columns, AND `build_keyframe_row_sheet` emission
        # across run_part_a_evaluation, run_part_b_evaluation, AND run_first_table (ZERO cl.exe!)
        def _assert_kf_row_contract(rows_arg: Sequence[Dict[str, Any]], *, expect_measured: bool) -> None:
            self.assertGreater(len(rows_arg), 0)
            for row_i in rows_arg:
                if expect_measured:
                    self.assertEqual(row_i["kf_pulsing_status"], "measured")
                else:
                    self.assertEqual(row_i["kf_pulsing_status"], "N/A (<2 keyframes)")
                for bk in ("H", "M", "L"):
                    for k_pat in (f"kf_jump_{bk}_pct", f"kf_abs_jump_{bk}_pct", f"kf_slope_{bk}_pct"):
                        self.assertIn(k_pat, row_i, f"Missing exact key {k_pat!r} in row {row_i.get('label')}")
                        if expect_measured:
                            self.assertIsNotNone(row_i[k_pat], f"Expected numeric {k_pat!r} when measured")
                            self.assertTrue(math.isfinite(float(row_i[k_pat])))
                        else:
                            self.assertIsNone(row_i[k_pat], f"Expected None {k_pat!r} when N/A (<2 keyframes)")
                    # Row dicts currently carry mean kf_abs_jump_*; direct measure_keyframe_pulsing(...) assertions below check max_abs_jump_pct >= mean_abs_jump_pct unconditionally.
                    if expect_measured and f"kf_max_abs_jump_{bk}_pct" in row_i and row_i[f"kf_max_abs_jump_{bk}_pct"] is not None:
                        max_j = float(row_i[f"kf_max_abs_jump_{bk}_pct"])
                        self.assertTrue(math.isfinite(max_j))
                        self.assertGreaterEqual(max_j, float(row_i[f"kf_abs_jump_{bk}_pct"]))

        def _assert_kf_md_table(md_text: str, rows_arg: Sequence[Dict[str, Any]]) -> None:
            self.assertIn("KF Jump", md_text)
            self.assertIn("KF Abs Jump H/M/L", md_text)
            self.assertIn("KF Slope", md_text)
            hdr_lines = [ln for ln in md_text.splitlines() if ln.startswith("| Label |")]
            self.assertEqual(len(hdr_lines), 1)
            hdr_cells = [c.strip() for c in hdr_lines[0].strip().strip("|").split("|")]
            kf_abs_idx = hdr_cells.index("KF Abs Jump H/M/L")
            for row_i in rows_arg:
                exp_abs = f"{row_i['kf_abs_jump_H_pct']}/{row_i['kf_abs_jump_M_pct']}/{row_i['kf_abs_jump_L_pct']}"
                matched = [
                    ln for ln in md_text.splitlines()
                    if ln.startswith(f"| {row_i.get('label', '')} |")
                    and [c.strip() for c in ln.strip().strip("|").split("|")][kf_abs_idx] == exp_abs
                ]
                self.assertGreaterEqual(
                    len(matched), 1, f"Missing KF Abs Jump H/M/L cell {exp_abs!r} in Markdown table for {row_i.get('label')}"
                )

        with tempfile.TemporaryDirectory(prefix="td_r14_h1_") as h1_dir:
            # 1) run_part_a_evaluation: codec=None (<2 KFs) vs codec="libx264" (>=2 KFs, make_sheets=True)
            res_a_nokf = run_part_a_evaluation(
                configs=[("OFF", "OFF", {}), ("CORE_exact", "CORE", {"motion_source": "exact", "neighbour_n": 2})],
                split="build",
                scene_ids=["exact_pan_build"],
                height=64,
                width=96,
                n_frames=6,
                codec=None,
                grain_mode="grain_after_spoil",
                device=CPU,
                out_dir=os.path.join(h1_dir, "pa_nokf"),
                run_tag="r14_pa_nokf",
                use_cache=False,
                make_sheets=False,
            )
            _assert_kf_row_contract(res_a_nokf["rows"], expect_measured=False)

            with mock.patch("td.run_td.build_keyframe_row_sheet", wraps=build_keyframe_row_sheet) as spy_kf_a:
                res_a_kf = run_part_a_evaluation(
                    configs=[("OFF", "OFF", {}), ("CORE_exact", "CORE", {"motion_source": "exact", "neighbour_n": 2})],
                    split="build",
                    scene_ids=["exact_pan_build"],
                    height=64,
                    width=96,
                    n_frames=10,
                    codec="libx264",
                    bitrate_tier="poor",
                    grain_mode="grain_after_spoil",
                    device=CPU,
                    out_dir=os.path.join(h1_dir, "pa_kf"),
                    run_tag="r14_pa_kf",
                    use_cache=False,
                    make_sheets=True,
                )
            _assert_kf_row_contract(res_a_kf["rows"], expect_measured=True)
            self.assertGreaterEqual(spy_kf_a.call_count, 1, "run_part_a_evaluation(make_sheets=True) with >=2 KFs must invoke build_keyframe_row_sheet!")
            for ca in spy_kf_a.call_args_list:
                out_p = ca.kwargs.get("out_path") or (ca.args[3] if len(ca.args) >= 4 else None)
                self.assertTrue(os.path.isfile(str(out_p)), f"Missing keyframe row sheet from Part A: {out_p}")
            with open(res_a_kf["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_a = fh.read()
            _assert_kf_md_table(md_a, res_a_kf["rows"])

            # 2) run_part_b_evaluation: codec=None (<2 KFs) vs codec="libx264" (>=2 KFs, make_sheets=True)
            res_b_nokf = run_part_b_evaluation(
                configs=[("OFF", "OFF", {}), ("CORE_nvf", "CORE", {"motion_source": "raw_nvidia", "neighbour_n": 2})],
                split="build",
                group="races",
                clip_ids=["Jockey_247"],
                max_frames=6,
                crop_override=(1184, 224, 128, 96),
                codec=None,
                grain_mode="grain_after_spoil",
                device=CPU,
                out_dir=os.path.join(h1_dir, "pb_nokf"),
                run_tag="r14_pb_nokf",
                use_cache=False,
                make_sheets=False,
            )
            _assert_kf_row_contract(res_b_nokf["rows"], expect_measured=False)

            with mock.patch("td.run_td.build_keyframe_row_sheet", wraps=build_keyframe_row_sheet) as spy_kf_b:
                res_b_kf = run_part_b_evaluation(
                    configs=[("OFF", "OFF", {}), ("CORE_nvf", "CORE", {"motion_source": "raw_nvidia", "neighbour_n": 2})],
                    split="build",
                    group="races",
                    clip_ids=["Jockey_247"],
                    max_frames=6,
                    crop_override=(1184, 224, 128, 96),
                    codec="libx264",
                    bitrate_tier="poor",
                    grain_mode="grain_after_spoil",
                    device=CPU,
                    out_dir=os.path.join(h1_dir, "pb_kf"),
                    run_tag="r14_pb_kf",
                    use_cache=False,
                    make_sheets=True,
                )
            _assert_kf_row_contract(res_b_kf["rows"], expect_measured=True)
            self.assertGreaterEqual(spy_kf_b.call_count, 1, "run_part_b_evaluation(make_sheets=True) with >=2 KFs must invoke build_keyframe_row_sheet!")
            for ca in spy_kf_b.call_args_list:
                out_p = ca.kwargs.get("out_path") or (ca.args[3] if len(ca.args) >= 4 else None)
                self.assertTrue(os.path.isfile(str(out_p)), f"Missing keyframe row sheet from Part B: {out_p}")
            with open(res_b_kf["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_b = fh.read()
            _assert_kf_md_table(md_b, res_b_kf["rows"])

            # 3) run_first_table (pure-Python config slice so ZERO cl.exe triggers): <2 KFs vs >=2 KFs + make_sheets=True!
            seq_ft = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=9, seed=5414)
            b_ft_nokf = spoil_exact_sequence(seq_ft, soften_sigma_px=0.8, codec=None, grain_mode="grain_after_spoil", grain_sigma_10bit=5.0)
            b_ft_kf = spoil_exact_sequence(seq_ft, soften_sigma_px=0.8, codec="libx264", bitrate_tier="poor", gop=4, grain_mode="grain_after_spoil", grain_sigma_10bit=5.0)
            self.assertGreaterEqual(len(b_ft_kf.keyframe_indices), 2)
            pure_ft_cfg = [("mean_3", "CORE", {"weight_mode": "mean", "neighbour_n": 3, "max_back": 8, "max_ahead": 4})]
            with mock.patch("td.run_td.build_first_table_configs", return_value=pure_ft_cfg):
                res_ft_nokf = run_first_table(
                    {"grain_known": [{"source": MaterialTdSource(b_ft_nokf, device=CPU), "cur_idx": 4, "scene_id": "ft_nokf"}]},
                    motion_sources=("exact",),
                    include_motion_curve=False,
                    out_dir=os.path.join(h1_dir, "ft_nokf"),
                    run_tag="r14_ft_nokf",
                    device=CPU,
                    make_sheets=False,
                    use_cache=False,
                )
                _assert_kf_row_contract(res_ft_nokf["rows"], expect_measured=False)

                with mock.patch("td.run_td.build_keyframe_row_sheet", wraps=build_keyframe_row_sheet) as spy_kf_ft:
                    res_ft_kf = run_first_table(
                        {
                            "grain_known": [
                                {
                                    "source": MaterialTdSource(b_ft_kf, device=CPU),
                                    "cur_idx": 4,
                                    "scene_id": "ft_kf",
                                    "keyframe_indices": list(b_ft_kf.keyframe_indices),
                                }
                            ]
                        },
                        motion_sources=("exact",),
                        include_motion_curve=False,
                        out_dir=os.path.join(h1_dir, "ft_kf"),
                        run_tag="r14_ft_kf",
                        device=CPU,
                        make_sheets=True,
                        use_cache=False,
                    )
            _assert_kf_row_contract(res_ft_kf["rows"], expect_measured=True)
            self.assertGreaterEqual(spy_kf_ft.call_count, 1, "run_first_table(make_sheets=True) with keyframe_indices must invoke build_keyframe_row_sheet!")
            for ca in spy_kf_ft.call_args_list:
                out_p = ca.kwargs.get("out_path") or (ca.args[3] if len(ca.args) >= 4 else None)
                self.assertTrue(os.path.isfile(str(out_p)), f"Missing keyframe row sheet from first_table: {out_p}")
            with open(res_ft_kf["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_ft = fh.read()
            _assert_kf_md_table(md_ft, res_ft_kf["rows"])
            from td.metrics_td import measure_keyframe_pulsing
            kp_ft = measure_keyframe_pulsing(
                [f.clean_y for f in b_ft_kf.split_frames],
                keyframe_indices=list(b_ft_kf.keyframe_indices),
                orig_frames_y=[f[0] for f in b_ft_kf.seq.orig_frames],
            )
            for bk in ("H", "M", "L"):
                max_j = float(kp_ft[bk]["max_abs_jump_pct"])
                mean_j = float(kp_ft[bk]["mean_abs_jump_pct"])
                self.assertTrue(math.isfinite(max_j))
                self.assertGreaterEqual(max_j, mean_j)

    # ------------------------------------------------------------------
    # 15. [H2 & H4] Keyframe Pulsing Sign Cancellation / Wipe / Partial GOP / Unreferenced + Flat-Film Steadiness
    # ------------------------------------------------------------------
    def test_r15_h2_h4_keyframe_pulsing_sign_cancellation_wipe_and_flat_film_steadiness(self) -> None:
        from td.metrics_td import measure_keyframe_pulsing

        H4, W4 = 64, 96
        yy, xx = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        w_l = 35.0 * torch.cos(2.0 * math.pi * xx / 96.0)
        w_m = 45.0 * torch.cos(2.0 * math.pi * xx / 9.0) * torch.cos(2.0 * math.pi * yy / 9.0)
        w_h = 45.0 * torch.cos(2.0 * math.pi * xx / 2.2) * torch.cos(2.0 * math.pi * yy / 2.2)
        orig_frame = 512.0 + w_l + w_m + w_h
        uv_mid = torch.full((2, H4 // 2, W4 // 2), 512.0, dtype=torch.float32)

        # ---- H2.1: Alternating +22.22% / -22.22% multiplicative reciprocal jumps (signed mean cancels to 0.00%, abs catches!) ----
        kfs_alt = [0, 12, 24]
        orig_36 = [orig_frame.clone() for _ in range(36)]
        alt_frames: List[torch.Tensor] = []
        for t in range(36):
            if t < 12:
                # Linearly decay from 1.0 at t=0 to 0.80 at t=11 -> +22.22% symmetric jump at kf=12
                sc = 1.0 - 0.20 * (float(t) / 11.0)
            elif t < 24:
                # Linearly rise from 1.0 at t=12 to 1.25 at t=23 -> -22.22% symmetric jump at kf=24
                sc = 1.0 + 0.25 * (float(t - 12) / 11.0)
            else:
                sc = 1.0
            alt_frames.append(512.0 + sc * (w_l + w_m + w_h))

        kp_alt = measure_keyframe_pulsing(alt_frames, keyframe_indices=kfs_alt, orig_frames_y=orig_36)
        self.assertIs(kp_alt["referenced"], True)
        for b in ("H", "M"):
            self.assertLess(
                abs(float(kp_alt[b]["keyframe_jump_pct"])),
                0.5,
                f"Negative control: reciprocal 0.80/1.25 signed mean must cancel to ~0.0% on band {b}, got {kp_alt[b]}",
            )
            self.assertGreater(
                float(kp_alt[b]["mean_abs_jump_pct"]),
                20.0,
                f"H2: mean_abs_jump_pct must catch alternating +22.2%/-22.2% pulsing on band {b}, got {kp_alt[b]}",
            )
            self.assertGreater(
                float(kp_alt[b]["max_abs_jump_pct"]),
                20.0,
                f"H2: max_abs_jump_pct must catch alternating +22.2%/-22.2% pulsing on band {b}, got {kp_alt[b]}",
            )

        # ---- H2.2: Detail-wipe frame (r_kf = 0.0 < r_prev = 1.0) -> detail_wipe_detected=True & abs(jump) > 100% ----
        orig_24 = [orig_frame.clone() for _ in range(24)]
        wipe_frames = [torch.full((H4, W4), 512.0) if t == 12 else orig_frame.clone() for t in range(24)]
        kp_wipe = measure_keyframe_pulsing(wipe_frames, keyframe_indices=[0, 12], orig_frames_y=orig_24)
        kp_clean = measure_keyframe_pulsing(orig_24, keyframe_indices=[0, 12], orig_frames_y=orig_24)
        for b in ("H", "M", "L"):
            self.assertIs(
                kp_wipe[b]["detail_wipe_detected"],
                True,
                f"H2: total detail wipe at kf=12 must set detail_wipe_detected=True on band {b}: {kp_wipe[b]}",
            )
            self.assertGreater(
                abs(float(kp_wipe[b]["keyframe_jump_pct"])),
                100.0,
                f"H2: detail wipe jump must exceed 100% magnitude (never 0.0%!) on band {b}: {kp_wipe[b]}",
            )
            self.assertGreater(float(kp_wipe[b]["max_abs_jump_pct"]), 100.0)
            # Negative control on uncorrupted frames
            self.assertIs(kp_clean[b]["detail_wipe_detected"], False)
            self.assertLess(abs(float(kp_clean[b]["keyframe_jump_pct"])), 1e-3)

        # ---- H2.3: Leading partial GOP [0, 12) slope included (n_gop_segments >= 2) ----
        lead_decay_frames = [
            (512.0 + (1.0 - 0.02 * float(t)) * (w_l + w_m + w_h)) if t < 12 else orig_frame.clone()
            for t in range(24)
        ]
        kp_lead = measure_keyframe_pulsing(lead_decay_frames, keyframe_indices=[12], orig_frames_y=orig_24)
        self.assertGreaterEqual(
            int(kp_lead["H"]["n_gop_segments"]),
            2,
            f"H2: keyframe_indices=[12] on 24 frames must include leading partial GOP [0, 12) (n_gop_segments >= 2), got {kp_lead['H']}",
        )
        self.assertLess(
            float(kp_lead["H"]["inter_kf_slope_pct_per_frame"]),
            -0.5,
            f"H2: leading partial GOP [0, 12) decay must contribute to inter_kf_slope_pct_per_frame, got {kp_lead['H']}",
        )

        # ---- H2.4: Unreferenced mode (orig_frames_y=None) visibly marked ----
        kp_unref = measure_keyframe_pulsing(alt_frames, keyframe_indices=kfs_alt, orig_frames_y=None)
        self.assertIs(kp_unref["referenced"], False)
        self.assertIn("unreferenced", str(kp_unref["status"]).lower())

        # ---- H4.1: Flat zero-HF film frames + hallucinated non-zero HF drawn frames ----
        crop_box = (8, 8, 48, 40)
        flat_y = torch.full((H4, W4), 512.0, dtype=torch.float32)
        halluc_y = (512.0 + 42.0 * torch.sin(2.0 * math.pi * xx / 2.4) * torch.cos(2.0 * math.pi * yy / 2.4)).clamp(0.0, 1023.0)
        flat_film_halluc_row = [
            ShownPictureSample(
                shown_idx=s,
                luma=flat_y.clone() if (s % 2 == 0) else halluc_y.clone(),
                chroma=uv_mid.clone(),
                is_film_frame=(s % 2 == 0),
                film_idx=s // 2,
                moment=0.0 if (s % 2 == 0) else 0.5,
            )
            for s in range(10)
        ]
        st_flat = measure_shown_row_steadiness(flat_film_halluc_row, crop_box)
        self.assertEqual(st_flat["pulse_status"], "undefined (flat film)")
        self.assertIsNone(st_flat["sharpness_pulse_pct"])
        self.assertGreater(
            float(st_flat["abs_hf_delta_drawn_vs_film"]),
            5.0,
            f"H4: hallucinated HF on drawn frames over flat film must show abs_hf_delta_drawn_vs_film > 5.0, got {st_flat}",
        )
        # Negative control: both film and drawn truly flat -> abs_hf_delta_drawn_vs_film == 0
        all_flat_row = [
            ShownPictureSample(
                shown_idx=s,
                luma=flat_y.clone(),
                chroma=uv_mid.clone(),
                is_film_frame=(s % 2 == 0),
                film_idx=s // 2,
                moment=0.0 if (s % 2 == 0) else 0.5,
            )
            for s in range(10)
        ]
        st_all_flat = measure_shown_row_steadiness(all_flat_row, crop_box)
        self.assertLess(float(st_all_flat["abs_hf_delta_drawn_vs_film"]), 1e-6)

        # ---- H4.2: Alternating +30% / -30% drawn frames (global mean cancels, pair_hf_dev_rms/mae catches!) ----
        base_tex = 45.0 * torch.sin(2.0 * math.pi * xx / 2.6) * torch.cos(2.0 * math.pi * yy / 2.6)
        drawn_scales = [1.30, 0.70, 1.30, 0.70, 1.00]  # exact mean == 1.00 -> global mean pulse cancels to 0%!
        alt_drawn_row: List[ShownPictureSample] = []
        steady_ref_row: List[ShownPictureSample] = []
        for s in range(10):
            is_f = (s % 2) == 0
            sc_s = 1.0 if is_f else drawn_scales[s // 2]
            alt_drawn_row.append(
                ShownPictureSample(
                    shown_idx=s,
                    luma=(512.0 + sc_s * base_tex).clamp(0.0, 1023.0),
                    chroma=uv_mid.clone(),
                    is_film_frame=is_f,
                    film_idx=s // 2,
                    moment=0.0 if is_f else 0.5,
                )
            )
            steady_ref_row.append(
                ShownPictureSample(
                    shown_idx=s,
                    luma=(512.0 + base_tex).clamp(0.0, 1023.0),
                    chroma=uv_mid.clone(),
                    is_film_frame=is_f,
                    film_idx=s // 2,
                    moment=0.0 if is_f else 0.5,
                )
            )
        st_alt_d = measure_shown_row_steadiness(alt_drawn_row, crop_box)
        st_steady_d = measure_shown_row_steadiness(steady_ref_row, crop_box)
        self.assertLess(
            float(st_alt_d["sharpness_pulse_pct"]),
            2.0,
            f"Negative control: global mean pulse must cancel on alternating +30%/-30% drawn frames, got {st_alt_d}",
        )
        self.assertGreater(
            float(st_alt_d["pair_hf_dev_rms_pct"]),
            20.0,
            f"H4: pair_hf_dev_rms_pct must catch alternating +30%/-30% drawn pulsing, got {st_alt_d}",
        )
        self.assertGreater(
            float(st_alt_d["pair_hf_dev_mae_pct"]),
            20.0,
            f"H4: pair_hf_dev_mae_pct must catch alternating +30%/-30% drawn pulsing, got {st_alt_d}",
        )
        self.assertLess(float(st_steady_d["pair_hf_dev_rms_pct"]), 1.0)
        self.assertLess(float(st_steady_d["pair_hf_dev_mae_pct"]), 1.0)

    # ------------------------------------------------------------------
    # 16. [H3, M1, M9, M10, M2] T3 BandNoiseGains, Phase Kept, NaN Grain Guard, Min-Pool Veto & H-Mode One
    # ------------------------------------------------------------------
    def test_r16_h3_m1_m9_m10_m2_t3_grain_noise_gains_min_pool_nan_guard_and_h_one(self) -> None:
        from td.t3_weights import (
            K_DONOR_GRAIN_NOT_MEASURED,
            band_noise_gains,
            decide_cell_band,
            decide_h_band,
        )

        # ---- H3 & M1: band_noise_gains() analytical white-noise gain per band [L, M, H] + fractional phase attenuation ----
        g0 = band_noise_gains()
        ghalf = band_noise_gains(fx=0.5, fy=0.5)
        self.assertEqual(len(g0), 3)
        self.assertEqual(len(ghalf), 3)
        self.assertGreater(float(g0[0]), 0.0)
        self.assertLess(float(g0[0]), float(g0[1]))
        self.assertLess(float(g0[1]), float(g0[2]))
        self.assertLess(float(g0[2]), 1.0)
        kept_h_half = float(ghalf[2]) / float(g0[2])
        self.assertLess(
            kept_h_half,
            0.80,
            f"M1: half-pixel bicubic resampling must attenuate H-band white-noise energy (kept_H={kept_h_half:.4f})",
        )

        # Shared synthetic T3 test harness (64x96 -> 4x6 16px cells)
        H4, W4 = 64, 96
        H, W = H4 // 2, W4 // 2
        ch, cw = H4 // 16, W4 // 16
        yy, xx = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        uv_mid = torch.full((2, H, W), 512.0, dtype=torch.float32)
        cur_clean = torch.full((H4, W4), 512.0, dtype=torch.float32)

        def _make_t3_src(
            cur_gvl: Optional[torch.Tensor] = None,
            cur_gvb: Optional[torch.Tensor] = None,
            donor_gvl: Optional[torch.Tensor] = None,
            donor_gvb: Optional[torch.Tensor] = None,
            donor_clean: Optional[torch.Tensor] = None,
        ) -> Any:
            dc = donor_clean if donor_clean is not None else cur_clean.clone()

            class _Src:
                lo = 0
                hi = 2
                source_id = "r16_t3_src"
                source_bits = 10
                cuts = ()

                def grain_split(self, idx: int) -> GrainSplitFrame:
                    if int(idx) == 1:
                        return GrainSplitFrame(
                            frame_idx=1,
                            film_y=cur_clean.clone(),
                            film_uv=uv_mid.clone(),
                            clean_y=cur_clean.clone(),
                            grain_y=torch.zeros_like(cur_clean),
                            clean_uv=None,
                            grain_uv=None,
                            grain_var_luma=cur_gvl,
                            grain_var_band=cur_gvb,
                            separator_tag="known_paired_r16",
                            split_law="known_paired",
                        )
                    return GrainSplitFrame(
                        frame_idx=int(idx),
                        film_y=dc.clone(),
                        film_uv=uv_mid.clone(),
                        clean_y=dc.clone(),
                        grain_y=torch.zeros_like(dc),
                        clean_uv=None,
                        grain_uv=None,
                        grain_var_luma=donor_gvl,
                        grain_var_band=donor_gvb,
                        separator_tag="known_paired_r16",
                        split_law="known_paired",
                    )

                def expected_coding_error(self, idx: int) -> Optional[torch.Tensor]:
                    return None

            return _Src()

        def _make_t2(
            donor_clean: torch.Tensor,
            *,
            fx: float = 0.0,
            fy: float = 0.0,
            unc_val: float = 0.0,
            fb_val: float = 0.0,
            n_donors: int = 1,
        ) -> T2AlignOutput:
            views = []
            for k in range(n_donors):
                views.append(
                    AlignedDonorView(
                        donor_idx=0 if k == 0 else 2,
                        span=1 if k == 0 else -1,
                        luma_clean=donor_clean.clone(),
                        chroma_clean=None,
                        visibility=torch.zeros((H4, W4), dtype=torch.uint8),
                        trust=torch.ones((H4, W4), dtype=torch.float32),
                        position_x4=xx + 0.5 + float(fx),
                        position_y4=yy + 0.5 + float(fy),
                        visible_mask=torch.ones((H4, W4), dtype=torch.bool),
                        uncertainty_px=torch.full((ch, cw), float(unc_val), dtype=torch.float32),
                        fb_error_px=torch.full((ch, cw), float(fb_val), dtype=torch.float32),
                        motion_source_used="exact",
                        per_thing_fetch_calls=1,
                    )
                )
            return T2AlignOutput(cur_idx=1, motion_source="exact", part_pixel=True, same_thing_only=True, donors=tuple(views))

        sw_eng = {"weight_mode": "engine", "engine_amount_rule": "match*difference", "engine_strength": 0.6}

        # ---- H3 end-to-end: broadband grain_var_luma scales per band by noiseGain[b], NOT unscaled scalar! ----
        # Low-frequency difference ~11 codes RMS (C_kk_L ~ 121): scaled 2*400*g0[0] (~20) leaves D~100 (low weight),
        # while unscaled 2*400 (800 >> 121) would falsely give D=0 (max weight)!
        diff_l = 16.0 * torch.sin(2.0 * math.pi * xx / 48.0)
        donor_l = cur_clean + diff_l
        t2_l = _make_t2(donor_l, fx=0.0, fy=0.0)
        gvl_400 = torch.full((ch, cw), 400.0, dtype=torch.float32)
        gvb_scaled = torch.empty((ch, cw, 3), dtype=torch.float32)
        for bi in range(3):
            gvb_scaled[:, :, bi] = 400.0 * float(g0[bi])
        gvb_unscaled = torch.full((ch, cw, 3), 400.0, dtype=torch.float32)

        t3_luma = run_station_t3_weights(_make_t3_src(cur_gvl=gvl_400, donor_gvl=gvl_400, donor_clean=donor_l), t2_l, sw_eng, CPU)
        t3_scaled = run_station_t3_weights(_make_t3_src(cur_gvb=gvb_scaled, donor_gvb=gvb_scaled, donor_clean=donor_l), t2_l, sw_eng, CPU)
        t3_unscaled = run_station_t3_weights(_make_t3_src(cur_gvb=gvb_unscaled, donor_gvb=gvb_unscaled, donor_clean=donor_l), t2_l, sw_eng, CPU)

        self.assertLessEqual(
            float((t3_luma.cell_weights - t3_scaled.cell_weights).abs().max()),
            1e-5,
            "H3: broadband grain_var_luma must match explicit noiseGain[b]-scaled grain_var_band across [L, M, H]!",
        )
        self.assertLess(
            float(t3_luma.cell_weights[0].mean()),
            float(t3_unscaled.cell_weights[0].mean()) - 0.05,
            "H3 negative control: properly scaled grain_var_luma must NOT match unscaled broadband scalar on band L!",
        )

        # ---- M1 end-to-end: fractional donor phase (fx=0.5, fy=0.5) attenuates donor grain var via kept = phaseGain/noiseGain ----
        # Nyquist checkerboard amplitude 16.2 -> C_kk_H ~ 262.4; cur+donor grain = 150+150=300 (>262 -> D=0, high weight)
        # at integer phase (kept=1.0), whereas at (0.5, 0.5) kept_H < 0.80 -> 150*(1+kept_H) < 262 -> D > 0 -> strictly lower H weight!
        checker = ((xx.long() + yy.long()) % 2).float() * 2.0 - 1.0
        donor_h = cur_clean + 16.2 * checker
        gvb_h150 = torch.full((ch, cw, 3), 150.0, dtype=torch.float32)
        src_h150 = _make_t3_src(cur_gvb=gvb_h150, donor_gvb=gvb_h150, donor_clean=donor_h)
        t3_int = run_station_t3_weights(src_h150, _make_t2(donor_h, fx=0.0, fy=0.0), sw_eng, CPU)
        t3_half = run_station_t3_weights(src_h150, _make_t2(donor_h, fx=0.5, fy=0.5), sw_eng, CPU)
        self.assertLess(
            float(t3_half.cell_weights[2].mean()),
            float(t3_int.cell_weights[2].mean()) - 0.03,
            f"M1: fractional phase (0.5, 0.5) H weight ({float(t3_half.cell_weights[2].mean()):.4f}) must drop below integer phase ({float(t3_int.cell_weights[2].mean()):.4f}) via kept=phaseGain/noiseGain!",
        )

        # ---- M9: NaN in grain_var_luma / grain_var_band treated as unknown (-1.0), NEVER silently 0.0, zero NaN weights ----
        for mode_lbl, make_nan_src in (
            (
                "grain_var_luma",
                lambda: _make_t3_src(
                    cur_gvl=torch.tensor(
                        [[float("nan") if (r == 0 and c == 0) else 400.0 for c in range(cw)] for r in range(ch)],
                        dtype=torch.float32,
                    ),
                    donor_gvl=gvl_400,
                    donor_clean=donor_l,
                ),
            ),
            (
                "grain_var_band",
                lambda: _make_t3_src(
                    cur_gvb=torch.where(
                        (torch.arange(ch)[:, None, None] == 0) & (torch.arange(cw)[None, :, None] == 0),
                        torch.full((ch, cw, 3), float("nan"), dtype=torch.float32),
                        gvb_scaled,
                    ),
                    donor_gvb=gvb_scaled,
                    donor_clean=donor_l,
                ),
            ),
        ):
            recorded_evs: List[Tuple[int, float, int]] = []

            def _spy_decide(C_arg: Any, ev_arg: Any, n_arg: int, band_arg: int, cfg_arg: Any) -> Any:
                res_d = decide_cell_band(C_arg, ev_arg, n_arg, band_arg, cfg_arg)
                recorded_evs.append((int(band_arg), float(ev_arg[0].knownGrainVar), int(res_d.donorFlags[0])))
                return res_d

            with mock.patch("td.t3_weights.decide_cell_band", side_effect=_spy_decide):
                t3_nan = run_station_t3_weights(make_nan_src(), t2_l, sw_eng, CPU)
            self.assertTrue(bool(torch.isfinite(t3_nan.weights_band).all()), f"M9 ({mode_lbl}): NaN leaked into weights_band!")
            self.assertTrue(bool(torch.isfinite(t3_nan.cell_weights).all()), f"M9 ({mode_lbl}): NaN leaked into cell_weights!")
            # Cell (0, 0) is the first cell iterated (indices 0, 1, 2 for bands 0, 1, 2); cell (0, 1) is indices 3, 4, 5
            for b_chk in range(3):
                _b0, kgv_nan, flg_nan = recorded_evs[b_chk]
                _b1, kgv_ok, flg_ok = recorded_evs[3 + b_chk]
                self.assertEqual(
                    kgv_nan,
                    -1.0,
                    f"M9 ({mode_lbl} band {b_chk}): NaN grain var must map to unknown sentinel -1.0, NOT {kgv_nan}!",
                )
                self.assertTrue(bool(flg_nan & K_DONOR_GRAIN_NOT_MEASURED))
                self.assertGreater(kgv_ok, 0.0, f"M9 negative control: valid cell (0, 1) must keep positive knownGrainVar")
                self.assertFalse(bool(flg_ok & K_DONOR_GRAIN_NOT_MEASURED))

        # ---- M10: Single 0.0 veto pixel in a 16x16 cell drives cell cap & match_tighten to 0.0 via MIN-pooling ----
        diff_small = 4.0 * torch.sin(2.0 * math.pi * xx / 16.0) + 4.0 * torch.cos(2.0 * math.pi * yy / 4.0)
        donor_s = cur_clean + diff_small
        src_s = _make_t3_src(donor_clean=donor_s)

        cap_1px = torch.ones((3, H4, W4), dtype=torch.float32)
        cap_1px[:, 4, 4] = 0.0  # ONE single veto pixel inside cell (0, 0); other 255 pixels == 1.0!
        t3_cap_veto = run_station_t3_weights(
            src_s,
            _make_t2(donor_s, unc_val=0.0, fb_val=0.0),
            sw_eng,
            CPU,
            band_limit=BandLimitMap(cap=cap_1px, source_name="m10_cap_veto"),
        )
        self.assertEqual(
            float(t3_cap_veto.cell_weights[:, :, 0, 0].abs().max()),
            0.0,
            "M10: single 0.0 veto pixel in BandLimitMap.cap must min-pool cell (0, 0) weights to 0.0!",
        )
        self.assertGreater(
            float(t3_cap_veto.cell_weights[:, :, 0, 1].abs().max()),
            0.05,
            "M10 negative control: untouched neighbor cell (0, 1) must keep > 0.05 weights!",
        )

        tighten_1px = torch.ones((H4, W4), dtype=torch.float32)
        tighten_1px[4, 4] = 0.0  # ONE single veto pixel inside cell (0, 0)
        t3_tight_veto = run_station_t3_weights(
            src_s,
            _make_t2(donor_s, unc_val=0.45, fb_val=0.0),
            sw_eng,
            CPU,
            band_limit=BandLimitMap(cap=torch.ones((3, H4, W4)), match_tighten=tighten_1px, source_name="m10_tight_veto"),
        )
        self.assertEqual(
            float(t3_tight_veto.cell_weights[:, :, 0, 0].abs().max()),
            0.0,
            "M10: single 0.0 veto pixel in match_tighten must min-pool cell (0, 0) weights to 0.0!",
        )
        self.assertGreater(
            float(t3_tight_veto.cell_weights[:, :, 0, 1].abs().max()),
            0.05,
            "M10 negative control: untouched neighbor cell (0, 1) at unc=0.45, tighten=1.0 must keep > 0.05 weights!",
        )

        # ---- M2: h_mode="one" with all donors vetoed (probe.g == 0) keeps H weights 0.0 & never picks an un-filtered donor! ----
        # unc=0.90 > H band uncZeroPx=0.80 -> all H donors have probe.g == 0.0, while L/M (uncZeroPx=1.0) stay active!
        h_band_calls_nonzero_share: List[List[float]] = []

        def _spy_decide_h(C_arg: Any, ev_arg: Any, n_arg: int, single_arg: Any, blend_arg: float, cfg_arg: Any) -> Any:
            if any(float(s) > 0.0 for s in single_arg):
                h_band_calls_nonzero_share.append([float(s) for s in single_arg])
            return decide_h_band(C_arg, ev_arg, n_arg, single_arg, blend_arg, cfg_arg)

        with mock.patch("td.t3_weights.decide_h_band", side_effect=_spy_decide_h):
            t3_h1_veto = run_station_t3_weights(
                src_s,
                _make_t2(donor_s, unc_val=0.90, fb_val=0.0, n_donors=2),
                {**sw_eng, "engine_h_mode": "one"},
                CPU,
            )
        self.assertEqual(float(t3_h1_veto.weights_band[2].abs().max()), 0.0)
        self.assertEqual(float(t3_h1_veto.cell_weights[2].abs().max()), 0.0)
        self.assertEqual(
            len(h_band_calls_nonzero_share),
            0,
            f"M2: h_mode='one' must NOT pick a donor (non-zero single_share) when all probe.g == 0, got {len(h_band_calls_nonzero_share)} calls!",
        )
        self.assertGreater(
            float(t3_h1_veto.weights_band[0].abs().max()),
            1e-3,
            "M2 negative control: L-band (uncZeroPx=1.0 > 0.90) must stay active!",
        )

    # ------------------------------------------------------------------
    # 17. [H5, H7, M15, M17] Chroma-Detail Bypass Closed, Empty Flows Before C++, Blank Metadata & Blur Validator
    # ------------------------------------------------------------------
    def test_r17_h5_h7_m15_m17_chroma_detail_bypass_closed_empty_flow_and_validators(self) -> None:
        from td.grain_split_bridge import run_vpv_multiframe_grain_split
        from td.inputs_td import validate_blur_width_cells

        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=6, seed=5717)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        pipe = TdPipeline(device=CPU)

        # ---- H5: chroma_detail=True with known_paired clean_uv/grain_uv MUST NOT bypass Entry #37 guards! ----
        self.assertIsNotNone(bundle.split_frames[3].clean_uv)
        self.assertIsNotNone(bundle.split_frames[3].grain_uv)
        with self.assertRaises(
            MissingSharedProductError,
            msg="H5: TdPipeline.run(chroma_detail=True) on known_paired must NOT bypass Entry #37 guards!",
        ):
            pipe.run(
                MaterialTdSource(bundle, device=CPU),
                3,
                preset="CORE",
                overrides={"motion_source": "exact", "chroma_detail": True},
            )

        # Partial Entry #37 inputs (missing keyframe_distance / coding_evidence / known chroma_grid) MUST still fail closed!
        valid_cgs = GrainSplitFrame(
            frame_idx=3,
            film_y=bundle.split_frames[3].film_y.clone(),
            film_uv=bundle.split_frames[3].film_uv.clone(),
            clean_y=bundle.split_frames[3].clean_y.clone(),
            grain_y=bundle.split_frames[3].grain_y.clone(),
            clean_uv=bundle.split_frames[3].clean_uv.clone(),
            grain_uv=bundle.split_frames[3].grain_uv.clone(),
            separator_tag="vpv_chroma_multiframe_stub",
            split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
            separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
            separator_mode="Temporal",
            neighbours_used=4,
            back_frames=2,
            ahead_frames=2,
            law_version=5,
        )
        with self.assertRaises(MissingSharedProductError):
            pipe.run(
                MaterialTdSource(bundle, shared_inputs={"grain_split_chroma_multiframe": valid_cgs}, device=CPU),
                3,
                preset="CORE",
                overrides={"motion_source": "exact", "chroma_detail": True},
            )

        # ---- H7: Empty flows_half for n_frames > 1 raises MissingSharedProductError BEFORE invoking C++ bridge! ----
        frames_3 = [(sf.film_y, sf.film_uv) for sf in bundle.split_frames[:3]]
        with mock.patch(
            "td.grain_split_bridge.ensure_grain_split_bridge_exe",
            side_effect=AssertionError("H7: ensure_grain_split_bridge_exe must NEVER be called when flows_half is empty!"),
        ) as mock_exe:
            for bad_flows in ({}, None, [None, None]):
                with self.assertRaises(
                    MissingSharedProductError,
                    msg=f"H7: run_vpv_multiframe_grain_split must reject empty flows_half={bad_flows!r} before C++!",
                ):
                    run_vpv_multiframe_grain_split(frames_3, flows_half=bad_flows)
            mock_exe.assert_not_called()

        # ---- M15: Blank separator_tag/split_law/separator_mode & neighbours_used > back+ahead rejected ----
        base_mf = GrainSplitFrame(
            frame_idx=3,
            film_y=bundle.split_frames[3].film_y.clone(),
            film_uv=bundle.split_frames[3].film_uv.clone(),
            clean_y=bundle.split_frames[3].clean_y.clone(),
            grain_y=bundle.split_frames[3].grain_y.clone(),
            clean_uv=None,
            grain_uv=None,
            separator_tag="vpv_multiframe_8back_4ahead",
            split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
            separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
            separator_mode="Temporal",
            neighbours_used=8,
            back_frames=4,
            ahead_frames=4,
            law_version=5,
        )
        assert_multiframe_grain_split(base_mf)

        for lbl_m15, mut_dict in (
            ("blank_tag", {"separator_tag": ""}),
            ("ws_tag", {"separator_tag": "   "}),
            ("blank_law", {"split_law": ""}),
            ("blank_mode", {"separator_mode": ""}),
            ("nb_exceeds_back_plus_ahead", {"neighbours_used": 12, "back_frames": 4, "ahead_frames": 4}),
        ):
            bad_mf = copy.deepcopy(base_mf)
            for k_m, v_m in mut_dict.items():
                setattr(bad_mf, k_m, v_m)
            with self.assertRaises(
                MissingSharedProductError,
                msg=f"M15: assert_multiframe_grain_split failed to reject {lbl_m15}!",
            ):
                assert_multiframe_grain_split(bad_mf)

        # load_grain_split_files must reject missing/blank separator_tag (NEVER substitute 'external_shared_separator'!)
        with tempfile.TemporaryDirectory(prefix="td_r17_m15_") as sdir:
            paths = save_grain_split_files(
                sdir,
                3,
                film_y=base_mf.film_y,
                film_uv=base_mf.film_uv,
                clean_y=base_mf.clean_y,
                grain_y=base_mf.grain_y,
                clean_uv=None,
                grain_uv=None,
                separator_tag=base_mf.separator_tag,
                split_law=base_mf.split_law,
                separator_commit=base_mf.separator_commit,
                separator_mode=base_mf.separator_mode,
                neighbours_used=base_mf.neighbours_used,
                back_frames=base_mf.back_frames,
                ahead_frames=base_mf.ahead_frames,
                law_version=5,
            )
            for bad_meta_case in ("delete_tag", "blank_tag"):
                with open(paths["meta"], "r", encoding="utf-8") as fh:
                    meta_obj = json.load(fh)
                if bad_meta_case == "delete_tag":
                    meta_obj.pop("separator_tag", None)
                else:
                    meta_obj["separator_tag"] = "   "
                with open(paths["meta"], "w", encoding="utf-8") as fh:
                    json.dump(meta_obj, fh)
                with self.assertRaises(
                    MissingSharedProductError,
                    msg=f"M15: load_grain_split_files must reject {bad_meta_case} (never default to external_shared_separator)!",
                ):
                    load_grain_split_files(sdir, 3, device=CPU)

        # ---- M17: validate_blur_width_cells expected_shape & bool rejection ----
        valid_bw = np.zeros((4, 6, 2), dtype=np.float32)
        valid_bw[:, :, 0] = 1.5
        valid_bw[:, :, 1] = 0.8
        validate_blur_width_cells(valid_bw, expected_shape=(4, 6))
        with self.assertRaises(ValueError):
            validate_blur_width_cells(valid_bw, expected_shape=(8, 12))

        bw_grid = compute_blur_width(seq.orig_frames[0][0].numpy(), sigma_noise=2.0, bits=10).for_td_protect_focus()
        validate_blur_width_cells(bw_grid, expected_shape=(4, 6))
        with self.assertRaises(ValueError):
            validate_blur_width_cells(bw_grid, expected_shape=(8, 12))

        with self.assertRaises(ValueError):
            validate_blur_width_cells(np.ones((4, 6, 2), dtype=bool))
        with self.assertRaises(ValueError):
            validate_blur_width_cells(torch.ones((4, 6, 2), dtype=torch.bool))

        bad_grid_bool_w = copy.deepcopy(bw_grid)
        bad_grid_bool_w.width_px = np.ones((4, 6), dtype=bool)
        with self.assertRaises(ValueError):
            validate_blur_width_cells(bad_grid_bool_w)

        bad_grid_bool_c = copy.deepcopy(bw_grid)
        bad_grid_bool_c.confidence = np.ones((4, 6), dtype=bool)
        with self.assertRaises(ValueError):
            validate_blur_width_cells(bad_grid_bool_c)

    # ------------------------------------------------------------------
    # 18. [H11, H12, M3] NaN Flow Guard (No IndexError) & Unknown (-1.0) Uncertainty Propagation
    # ------------------------------------------------------------------
    def test_r18_h11_h12_m3_nan_flow_guard_and_unknown_uncertainty_propagation(self) -> None:
        from td.engine_bridge import _bilinear_sample_2ch, _chain_lagrangian_cell_paths
        from td.t2_align import _chain_uncertainty_cells

        H4, W4 = 64, 96
        H, W = H4 // 2, W4 // 2
        ch, cw = H4 // 16, W4 // 16

        # ---- H11 direct: _bilinear_sample_2ch with NaN / Inf coords MUST NOT raise IndexError! ----
        field = np.zeros((2, H, W), dtype=np.float64)
        field[0] = 2.5
        field[1] = -1.25
        qx = np.array([[4.0, float("nan")], [float("inf"), 12.0]], dtype=np.float64)
        qy = np.array([[4.0, 4.0], [12.0, float("-inf")]], dtype=np.float64)
        sx_out, sy_out = _bilinear_sample_2ch(field, qx, qy, H, W)
        self.assertAlmostEqual(float(sx_out[0, 0]), 2.5, places=6)
        self.assertAlmostEqual(float(sy_out[0, 0]), -1.25, places=6)
        self.assertTrue(math.isnan(float(sx_out[0, 1])) and math.isnan(float(sy_out[0, 1])))
        self.assertTrue(math.isnan(float(sx_out[1, 0])) and math.isnan(float(sy_out[1, 0])))
        self.assertTrue(math.isnan(float(sx_out[1, 1])) and math.isnan(float(sy_out[1, 1])))

        # ---- H11 + M3 end-to-end: NaN in ours_flows -> no IndexError, marks oob=True & fb_px=-1.0! ----
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=H4, width=W4, n_frames=5, seed=5818, params={"dx_4k": 0.4, "dy_4k": 0.2}
        )
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="clean_only")
        nan_flows = {k: (f.clone(), b.clone()) for k, (f, b) in seq.exact_flows_half[0].items()}
        # Inject NaN over cell (1, 2) (half-res rows 8..16, cols 16..24) in forward flow pair 2 -> 3
        nan_flows[2][0][:, 8:16, 16:24] = float("nan")
        src_nan = MaterialTdSource(bundle, ours_flows=nan_flows, device=CPU)

        chained_nan = _chain_lagrangian_cell_paths(src_nan, 2, 4, "ours", H, W, ch, cw)
        self.assertIsNotNone(chained_nan)
        vx_n, vy_n, _unc_n, fb_n, oob_n = chained_nan
        self.assertTrue(bool(np.isfinite(vx_n).all()) and bool(np.isfinite(vy_n).all()))
        self.assertTrue(bool(oob_n[1, 2]), "H11: NaN flow cell (1, 2) must be marked oob=True!")
        self.assertEqual(float(fb_n[1, 2]), -1.0, "M3: OOB/NaN cell (1, 2) must report fb_px == -1.0!")
        # Negative control: clean interior cell (2, 3) stays in-bounds with near-zero FB error
        self.assertFalse(bool(oob_n[2, 3]))
        self.assertGreaterEqual(float(fb_n[2, 3]), 0.0)
        self.assertLess(float(fb_n[2, 3]), 0.25)

        # ---- H12: -1.0 unknown uncertainty sentinel propagates as -1.0 in BOTH t2_align & engine_bridge! ----
        zero_f = torch.zeros((2, H, W), dtype=torch.float32)
        zero_flows = {k: (zero_f.clone(), zero_f.clone()) for k in range(4)}
        u_hop23 = torch.full((ch, cw), 0.30, dtype=torch.float32)
        u_hop23[1, 1] = -1.0  # unknown sentinel on hop 2->3 at cell (1, 1)!
        u_hop34 = torch.full((ch, cw), 0.40, dtype=torch.float32)
        ours_unc = {
            k: (
                u_hop23.clone() if k == 2 else u_hop34.clone(),
                u_hop23.clone() if k == 2 else u_hop34.clone(),
            )
            for k in range(4)
        }
        src_unc = MaterialTdSource(bundle, ours_flows=zero_flows, ours_uncertainties=ours_unc, device=CPU)

        # 1-hop & 2-hop in t2_align._chain_uncertainty_cells
        u_t2_1hop = _chain_uncertainty_cells(src_unc, cur_idx=2, donor_idx=3, motion_source="ours", cells_h=ch, cells_w=cw, device=CPU)
        u_t2_2hop = _chain_uncertainty_cells(src_unc, cur_idx=2, donor_idx=4, motion_source="ours", cells_h=ch, cells_w=cw, device=CPU)
        self.assertEqual(
            float(u_t2_1hop[1, 1]),
            -1.0,
            f"H12: t2_align 1-hop must preserve -1.0 unknown sentinel (never clamp to 0.0!), got {float(u_t2_1hop[1, 1])}",
        )
        self.assertEqual(
            float(u_t2_2hop[1, 1]),
            -1.0,
            f"H12: t2_align 2-hop must propagate -1.0 unknown sentinel across hops, got {float(u_t2_2hop[1, 1])}",
        )
        self.assertAlmostEqual(float(u_t2_1hop[2, 2]), 0.30, places=4)
        self.assertAlmostEqual(float(u_t2_2hop[2, 2]), 0.50, places=4)

        # 2-hop in engine_bridge._chain_lagrangian_cell_paths
        chained_u = _chain_lagrangian_cell_paths(src_unc, 2, 4, "ours", H, W, ch, cw)
        self.assertIsNotNone(chained_u)
        _, _, unc_eb, _, oob_eb = chained_u
        self.assertFalse(bool(oob_eb[1, 1]))
        self.assertEqual(
            float(unc_eb[1, 1]),
            -1.0,
            f"H12: engine_bridge must propagate -1.0 unknown uncertainty sentinel (never clamp to 0.0!), got {float(unc_eb[1, 1])}",
        )
        self.assertAlmostEqual(float(unc_eb[2, 2]), 0.50, places=4)

    # ------------------------------------------------------------------
    # 19. [H14, M4, M5, M8] Top-Left Chroma Siting, 12-Bit Scaling, Matched Sharpen Gain & Boundary Continuity
    # ------------------------------------------------------------------
    def test_r19_h14_m4_m5_m7_m8_chroma_siting_top_left_bitdepth_scaling_and_sharpen_gain(self) -> None:
        import ops as _dj_ops
        from td.material import _sample_canvas_bicubic
        from td.metrics_td import _highpass_fine, measure_temporal_flicker, measure_temporal_flicker_per_band
        from td.t5_guards import run_station_t5_guards

        # ---- H14: Exact top_left chroma siting (x4_uv = 2*i, y4_uv = 2*j) matching stations/frame_fetch.py:530-540 ----
        H4, W4 = 64, 96
        H, W = H4 // 2, W4 // 2
        pad = 16
        Hp, Wp = H4 + 2 * pad, W4 + 2 * pad
        Hp_uv, Wp_uv = Hp // 2, Wp // 2
        y_pad = torch.full((Hp, Wp), 512.0, dtype=torch.float32)
        jh_p, ih_p = torch.meshgrid(
            torch.arange(Hp_uv, dtype=torch.float32),
            torch.arange(Wp_uv, dtype=torch.float32),
            indexing="ij",
        )
        # Crisp linear diagonal chroma ramp in UV index coordinates: U(i, j) = 200 + 8*i + 6*j, V(i, j) = 780 - 7*i + 5*j
        uv_pad = torch.stack([200.0 + 8.0 * ih_p + 6.0 * jh_p, 780.0 - 7.0 * ih_p + 5.0 * jh_p], dim=0)
        y4_g, x4_g = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        # Keys cubic (a=-0.75 in PyTorch grid_sample) is exact for linear ramps at t=0.0 ((0,0)) and t=0.5 ((1,1),
        # 1 luma px = 0.5 UV px) within derived fp32 ULP tolerance (1e-3 at 10-bit peak 1023), and has exact analytic
        # Keys bias at t=0.25 ((0.5,0.5)) verified against independent top_left F.grid_sample (< 1e-5)!
        for sh_x, sh_y in ((0.0, 0.0), (1.0, 1.0)):
            sx4 = x4_g + float(pad) + sh_x
            sy4 = y4_g + float(pad) + sh_y
            _, uv_samp = _sample_canvas_bicubic(y_pad, uv_pad, sx4, sy4)
            # Exact top_left siting: sample (i, j) evaluates at half-res (0.5*sx4[2j,2i], 0.5*sy4[2j,2i])
            exp_u = 200.0 + 8.0 * (0.5 * sx4[::2, ::2]) + 6.0 * (0.5 * sy4[::2, ::2])
            exp_v = 780.0 - 7.0 * (0.5 * sx4[::2, ::2]) + 5.0 * (0.5 * sy4[::2, ::2])
            err_tl = float(
                torch.maximum((uv_samp[0, 3:-3, 3:-3] - exp_u[3:-3, 3:-3]).abs(), (uv_samp[1, 3:-3, 3:-3] - exp_v[3:-3, 3:-3]).abs()).max()
            )
            self.assertLess(
                err_tl,
                1e-3,
                f"H14: _sample_canvas_bicubic (shift={sh_x},{sh_y}) must match exact top_left linear ramp (<1e-3 fp32 ULP), got {err_tl}",
            )
            # Negative control: center-sited shift (+0.25 UV px = +0.5 luma px) differs by > 0.5 codes!
            center_u = 200.0 + 8.0 * (0.5 * sx4[::2, ::2] + 0.25) + 6.0 * (0.5 * sy4[::2, ::2] + 0.25)
            self.assertGreater(float((uv_samp[0, 3:-3, 3:-3] - center_u[3:-3, 3:-3]).abs().mean()), 0.5)

        # Quarter-UV-pixel shift (0.5, 0.5 luma px -> t=0.25): exact match (< 1e-5) against independent top_left F.grid_sample
        # vs center-sited F.grid_sample negative control (> 0.5 codes)!
        sx4_q = x4_g + float(pad) + 0.5
        sy4_q = y4_g + float(pad) + 0.5
        _, uv_samp_q = _sample_canvas_bicubic(y_pad, uv_pad, sx4_q, sy4_q)
        gxc_tl = (0.5 * sx4_q[::2, ::2] + 0.5) * (2.0 / float(Wp_uv)) - 1.0
        gyc_tl = (0.5 * sy4_q[::2, ::2] + 0.5) * (2.0 / float(Hp_uv)) - 1.0
        ref_tl_q = torch.nn.functional.grid_sample(
            uv_pad[None],
            torch.stack([gxc_tl, gyc_tl], dim=-1)[None],
            mode="bicubic",
            padding_mode="reflection",
            align_corners=False,
        )[0]
        gxc_ct = (0.5 * (sx4_q[::2, ::2] + 0.5) + 0.5) * (2.0 / float(Wp_uv)) - 1.0
        gyc_ct = (0.5 * (sy4_q[::2, ::2] + 0.5) + 0.5) * (2.0 / float(Hp_uv)) - 1.0
        ref_ct_q = torch.nn.functional.grid_sample(
            uv_pad[None],
            torch.stack([gxc_ct, gyc_ct], dim=-1)[None],
            mode="bicubic",
            padding_mode="reflection",
            align_corners=False,
        )[0]
        err_q_tl = float((uv_samp_q[:, 3:-3, 3:-3] - ref_tl_q[:, 3:-3, 3:-3]).abs().max())
        err_q_ct = float((uv_samp_q[:, 3:-3, 3:-3] - ref_ct_q[:, 3:-3, 3:-3]).abs().mean())
        self.assertLess(err_q_tl, 1e-5, f"H14: (0.5, 0.5) shift must match independent top_left bicubic (<1e-5), got {err_q_tl}")
        self.assertGreater(err_q_ct, 0.5, f"H14 negative control: (0.5, 0.5) shift must differ >0.5 codes from center siting, got {err_q_ct}")

        # Verify generate_banding_gradient_sequence uses exact top_left siting (x4_uv = 2*i, y4_uv = 2*j)!
        seq_bd = generate_banding_gradient_sequence(
            "sky", height=H4, width=W4, n_frames=3, seed=5901, source_bits=10, params={"dx_4k": 0.45, "dy_4k": 0.25}
        )
        uv0_bd = seq_bd.orig_frames[0][1]
        jh_bd, ih_bd = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )
        # In material.py sky: un = 0.555 + 0.025 * (1.0 - (y4_uv / H4)); top_left => y4_uv = 2*j!
        exp_u0_tl = (0.555 + 0.025 * (1.0 - (2.0 * jh_bd) / float(H4))) * 1023.0
        exp_u0_center = (0.555 + 0.025 * (1.0 - (2.0 * jh_bd + 0.5) / float(H4))) * 1023.0
        self.assertLess(
            float((uv0_bd[0] - exp_u0_tl).abs().max()),
            1e-4,
            "H14: generate_banding_gradient_sequence must use exact top_left chroma siting (x4_uv=2*i, y4_uv=2*j)!",
        )
        self.assertGreater(
            float((uv0_bd[0] - exp_u0_center).abs().mean()),
            0.15,
            "H14 negative control: top_left sky gradient must differ from center siting!",
        )

        # Verify REAL stations/frame_fetch.py:530-540 alignment on a crisp diagonal ramp under rotation:
        # top_left siting gives < 1e-3 UV warp MAE while center siting gives > 0.5 code error!
        ang_r = 0.25
        c_r, s_r = math.cos(ang_r), math.sin(ang_r)
        cx4_r, cy4_r = (W4 - 1) * 0.5, (H4 - 1) * 0.5
        # Half-res exact rotation flow matching generate_exact_motion_sequence("turn")
        seq_turn = generate_exact_motion_sequence(
            "turn", height=H4, width=W4, n_frames=2, seed=5902, params={"angle_rad_per_frame": ang_r}
        )
        fwd_r, bwd_r = seq_turn.exact_flows_half[0][0]
        grid_r = _dj_ops.get_grid(H, W, CPU)

        def _eval_diag_ramp(rx4: torch.Tensor, ry4: torch.Tensor) -> torch.Tensor:
            # Crisp slope 10 codes / 4K-px -> 0.5 px rotation-offset mismatch exceeds 0.5 codes!
            u_r = 250.0 + 5.0 * rx4 + 4.0 * ry4
            v_r = 750.0 - 4.0 * rx4 + 5.0 * ry4
            return torch.stack([u_r, v_r], dim=0)

        def _rot_inv(px4: torch.Tensor, py4: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
            dx0, dy0 = px4 - cx4_r, py4 - cy4_r
            return cx4_r + c_r * dx0 + s_r * dy0, cy4_r - s_r * dx0 + c_r * dy0

        tl_x0, tl_y0 = 2.0 * ih_bd, 2.0 * jh_bd
        ct_x0, ct_y0 = 2.0 * ih_bd + 0.5, 2.0 * jh_bd + 0.5
        uv_tl_0 = _eval_diag_ramp(tl_x0, tl_y0)
        uv_tl_1 = _eval_diag_ramp(*_rot_inv(tl_x0, tl_y0))
        uv_ct_0 = _eval_diag_ramp(ct_x0, ct_y0)
        uv_ct_1 = _eval_diag_ramp(*_rot_inv(ct_x0, ct_y0))

        dummy_y = torch.full((H4, W4), 512.0, dtype=torch.float32)
        cut0, cut1 = seq_turn.cut_states[0], seq_turn.cut_states[1]
        ff_tl = REAL_FETCH_FRAME_PLACE(
            1, anchor_frame_idx=0, moment=0.0, thing=0, place=None, eff_source=None,
            cuts={0: cut0, 1: cut1}, fwd_motion={0: fwd_r}, bwd_motion={1: bwd_r},
            thing_labels=None, grid=grid_r, device=CPU, part_pixel=True, fetch_picture=True,
            target_frame_yu=(dummy_y, uv_tl_1), target_cut=cut1,
        )
        ff_ct = REAL_FETCH_FRAME_PLACE(
            1, anchor_frame_idx=0, moment=0.0, thing=0, place=None, eff_source=None,
            cuts={0: cut0, 1: cut1}, fwd_motion={0: fwd_r}, bwd_motion={1: bwd_r},
            thing_labels=None, grid=grid_r, device=CPU, part_pixel=True, fetch_picture=True,
            target_frame_yu=(dummy_y, uv_ct_1), target_cut=cut1,
        )
        err_ff_tl = float((ff_tl.chroma[:, 6:-6, 6:-6] - uv_tl_0[:, 6:-6, 6:-6]).abs().mean())
        err_ff_ct = float((ff_ct.chroma[:, 6:-6, 6:-6] - uv_ct_0[:, 6:-6, 6:-6]).abs().mean())
        self.assertLess(err_ff_tl, 1e-3, f"H14: frame_fetch top_left ramp warp MAE must be < 1e-3, got {err_ff_tl}")
        self.assertGreater(err_ff_ct, 0.5, f"H14 negative control: center-sited ramp warp MAE must exceed 0.5, got {err_ff_ct}")

        # ---- M4: 12-bit (source_bits=12) thresholds in metrics_td scale 4x vs 10-bit ----
        orig_5 = [torch.full((64, 64), 2048.0, dtype=torch.float32) for _ in range(5)]
        spike_100 = [f.clone() for f in orig_5]
        spike_100[2][:32, :32] += 100.0  # > 40.0 (10-bit) but < 160.0 (12-bit = 4 * 40.0)
        spike_200 = [f.clone() for f in orig_5]
        spike_200[2][:32, :32] += 200.0  # > 160.0 (12-bit)

        fl_100_10b = measure_temporal_flicker(spike_100, orig_5, source_bits=10)
        fl_100_12b = measure_temporal_flicker(spike_100, orig_5, source_bits=12)
        fl_200_12b = measure_temporal_flicker(spike_200, orig_5, source_bits=12)
        self.assertGreater(fl_100_10b["comes_and_goes_tiles"], 0.0, "100-code transient must trigger 10-bit (>40) threshold")
        self.assertEqual(fl_100_12b["comes_and_goes_tiles"], 0.0, "M4: 100-code transient must NOT trigger 12-bit (>160 = 4x) threshold!")
        self.assertGreater(fl_200_12b["comes_and_goes_tiles"], 0.0, "M4: 200-code transient must trigger 12-bit (>160) threshold!")
        fl_pb_12b = measure_temporal_flicker_per_band(spike_100, orig_5, source_bits=12)
        self.assertEqual(fl_pb_12b["total"]["comes_and_goes_tiles"], 0.0)

        # ---- M5: plain_sharpen_matched_strength achieves target HF RMS within <= 2% (vs non-idempotent naive under-shoot!) ----
        yy_s, xx_s = torch.meshgrid(
            torch.arange(96, dtype=torch.float32),
            torch.arange(144, dtype=torch.float32),
            indexing="ij",
        )
        orig_s = (
            512.0
            + 90.0 * torch.sin(2.0 * math.pi * xx_s / 12.0) * torch.cos(2.0 * math.pi * yy_s / 10.0)
            + 65.0 * torch.sin(2.0 * math.pi * (xx_s + 0.5 * yy_s) / 5.0)
            + 50.0 * torch.cos(2.0 * math.pi * xx_s / 3.0)
        ).clamp(120.0, 900.0)
        sp_s = _gaussian_blur_2d(orig_s, 1.35)
        co_s = (sp_s + 0.65 * (orig_s - sp_s)).clamp(0.0, 1023.0)

        sharp_s, alpha_s = plain_sharpen_matched_strength(sp_s, co_s, peak_code=1023.0)
        self.assertGreater(alpha_s, 0.1)
        rms_co = float(torch.sqrt((_highpass_fine(co_s) ** 2).mean()))
        rms_sharp = float(torch.sqrt((_highpass_fine(sharp_s) ** 2).mean()))
        rel_err_fixed = abs(rms_sharp - rms_co) / max(1e-6, rms_co)
        self.assertLessEqual(
            rel_err_fixed,
            0.02,
            f"M5: plain_sharpen_matched_strength HF RMS error ({100.0*rel_err_fixed:.2f}%) exceeded 2%!",
        )
        # Negative control: naive pre-fix alpha = rms_co/rms_sp - 1 under-sharpens by > 5% because HP(HP(x)) != HP(x)!
        h_sp_s = _highpass_fine(sp_s)
        rms_sp_s = float(torch.sqrt((h_sp_s ** 2).mean()))
        naive_alpha = (rms_co / rms_sp_s) - 1.0
        naive_sharp = (sp_s + naive_alpha * h_sp_s).clamp(0.0, 1023.0)
        rms_naive = float(torch.sqrt((_highpass_fine(naive_sharp) ** 2).mean()))
        rel_err_naive = abs(rms_naive - rms_co) / max(1e-6, rms_co)
        self.assertGreater(
            rel_err_naive,
            0.05,
            f"M5 negative control failed: naive formula error ({100.0*rel_err_naive:.2f}%) must exceed 5%!",
        )

        # ---- M8: t4_detail & t5_guards grain return has ZERO asymmetric boundary step between delta_y==0 and 1e-4 near [0, peak] ----
        clean_b = torch.full((H4, W4), 512.0, dtype=torch.float32)
        grain_b = torch.zeros((H4, W4), dtype=torch.float32)
        clean_b[4, 4] = 1020.0
        grain_b[4, 4] = 8.0   # clean + grain = 1028.0 > 1023.0, film_y clamped to 1023.0
        clean_b[4, 5] = 3.0
        grain_b[4, 5] = -8.0  # clean + grain = -5.0 < 0.0, film_y clamped to 0.0
        film_b = (clean_b + grain_b).clamp(0.0, 1023.0)
        uv_b = torch.full((2, H, W), 512.0, dtype=torch.float32)

        class _BoundSrc:
            lo = 0
            hi = 2
            source_id = "r19_m8_bound"
            source_bits = 10
            cuts = ()

            def grain_split(self, idx: int) -> GrainSplitFrame:
                return GrainSplitFrame(
                    frame_idx=int(idx),
                    film_y=film_b.clone(),
                    film_uv=uv_b.clone(),
                    clean_y=clean_b.clone(),
                    grain_y=grain_b.clone(),
                    clean_uv=None,
                    grain_uv=None,
                    separator_tag="known_paired_m8",
                    split_law="known_paired",
                )

            def shared_input(self, key: str, idx: int) -> Any:
                if key == "edge_map":
                    return torch.ones((H4, W4), dtype=torch.float32)
                return None

        b_src = _BoundSrc()
        z4_b = torch.ones((H4, W4), dtype=torch.bool)
        z4_f = torch.zeros((H4, W4), dtype=torch.float32)
        zc_f = torch.zeros((H4 // 16, W4 // 16), dtype=torch.float32)
        dv_b = AlignedDonorView(
            donor_idx=0, span=1, luma_clean=clean_b.clone(), chroma_clean=None,
            visibility=torch.zeros((H4, W4), dtype=torch.uint8), trust=torch.ones((H4, W4)),
            position_x4=z4_f, position_y4=z4_f, visible_mask=z4_b,
            uncertainty_px=zc_f, fb_error_px=zc_f, motion_source_used="exact", per_thing_fetch_calls=1,
        )
        t2_b = T2AlignOutput(cur_idx=1, motion_source="exact", part_pixel=True, same_thing_only=True, donors=(dv_b,))
        t1_b = T1FramesOutput(
            cur_idx=1, selected_donors=(0,), spans=(1,), scene_lo=0, scene_hi=2, queue_lo=0, queue_hi=2,
            eff_max_back=1, eff_max_ahead=0, neighbour_n=1, clamped_by_cut=False, clamped_by_queue=False,
        )
        diff_b = torch.zeros((3, 1, H4, W4), dtype=torch.float32)
        diff_b[0, 0].fill_(-1e-4)  # w=1.0 -> delta_y = +1e-4; w=0.0 -> delta_y = 0.0
        t3_zero = T3WeightsOutput(
            cur_idx=1, weight_mode="mean", donor_indices=(0,),
            weights_band=torch.zeros((3, 1, H4, W4), dtype=torch.float32),
            cell_weights=torch.zeros((3, 1, H4 // 16, W4 // 16), dtype=torch.float32),
            diff_bands=diff_b, chroma_weights=torch.zeros((1, H, W), dtype=torch.float32),
        )
        t3_eps = T3WeightsOutput(
            cur_idx=1, weight_mode="mean", donor_indices=(0,),
            weights_band=torch.ones((3, 1, H4, W4), dtype=torch.float32),
            cell_weights=torch.ones((3, 1, H4 // 16, W4 // 16), dtype=torch.float32),
            diff_bands=diff_b, chroma_weights=torch.zeros((1, H, W), dtype=torch.float32),
        )

        t4_zero = run_station_t4_detail(b_src, t2_b, t3_zero, {"detail_apply": True, "chroma_detail": False}, CPU)
        t4_eps = run_station_t4_detail(b_src, t2_b, t3_eps, {"detail_apply": True, "chroma_detail": False}, CPU)
        self.assertLessEqual(float(t4_zero.out_y.max()), 1023.0, "M8: T4 out_y must stay clamped <= peak_code when delta_y == 0!")
        self.assertGreaterEqual(float(t4_zero.out_y.min()), 0.0, "M8: T4 out_y must stay clamped >= 0.0 when delta_y == 0!")
        self.assertLess(
            float((t4_eps.out_y - t4_zero.out_y).abs().max()),
            1e-2,
            f"M8: T4 boundary discontinuity between delta_y=0 and delta_y=1e-4: max step={float((t4_eps.out_y - t4_zero.out_y).abs().max())}",
        )

        # Verify identical boundary continuity through T5 clean-picture slot grain re-attachment!
        with temporary_slot_handler("after", "deband", lambda actx: AfterResult(actx.clean_y.clone(), actx.clean_uv)):
            t5_zero = run_station_t5_guards(
                t4_zero, t1_b, t2_b, t3_zero, {"after": "deband", "chroma_detail": False}, source=b_src
            )
        with temporary_slot_handler("after", "deband", lambda actx: AfterResult(actx.clean_y + 1e-4, actx.clean_uv)):
            t5_eps = run_station_t5_guards(
                t4_zero, t1_b, t2_b, t3_zero, {"after": "deband", "chroma_detail": False}, source=b_src
            )
        self.assertLessEqual(float(t5_zero.out_y.max()), 1023.0, "M8: T5 out_y must stay clamped <= peak_code when delta == 0!")
        self.assertGreaterEqual(float(t5_zero.out_y.min()), 0.0, "M8: T5 out_y must stay clamped >= 0.0 when delta == 0!")
        self.assertLess(
            float((t5_eps.out_y - t5_zero.out_y).abs().max()),
            1e-2,
            f"M8: T5 boundary discontinuity between delta=0 and delta=1e-4: max step={float((t5_eps.out_y - t5_zero.out_y).abs().max())}",
        )

    # ------------------------------------------------------------------
    # 20. [H10, H13, M12, M13] C++ Bridge Bounds/Enum Safety & TDG2 Cut/Fade Wire Check (STAGED _cpp_bridge)
    # ------------------------------------------------------------------
    def test_r20_h10_h13_m12_m13_cpp_bridge_safety_and_tdg2_wire_check_cpp_bridge(self) -> None:
        from td.engine_bridge import ensure_engine_bridge_exe
        from td.grain_split_bridge import run_vpv_multiframe_grain_split

        exe = ensure_engine_bridge_exe()

        # ---- H10: SOLVE64 with n=99 (> kMaxBlendRefs=3) returns clean error exit (NEVER crashes / overflows stack!) ----
        proc_bad_n = subprocess.run(
            [exe, "--solve-batch"],
            input="SOLVE64 99 0.8\nEND\n",
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertNotEqual(proc_bad_n.returncode, 0, "H10: SOLVE64 n=99 must return non-zero error!")
        # Windows access violation / stack buffer overrun exit codes (0xC0000005, 0xC0000409) must NEVER occur
        self.assertNotIn(proc_bad_n.returncode, (3221225477, -1073741819, 3221226505, -1073740791, -11))
        self.assertGreater(proc_bad_n.returncode, 0, f"H10: expected clean positive error code, got {proc_bad_n.returncode}")

        # Negative control: valid SOLVE64 n=1 succeeds with returncode == 0
        proc_ok_n = subprocess.run(
            [exe, "--solve-batch"],
            input="SOLVE64 1 0.8 10.0 0.5\nEND\n",
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc_ok_n.returncode, 0, f"H10 negative control failed: stderr={proc_ok_n.stderr}")

        # ---- M12: TDU4 bad enum values (formInt=9, ruleIdx=99, hModeInt=9) return clean non-zero error ----
        # Write a COMPLETE valid TDU4 payload (header + curQualityWire mode=0 + 32x32 float64 curPlane)
        # so the valid negative control exits 0 and bad enums fail ONLY due to enum validation (not truncation!).
        def _write_tdu4_complete(path: str, *, form_int: int = 1, rule_idx: int = 3, h_mode_int: int = 1) -> None:
            with open(path, "wb") as fh:
                fh.write(b"TDU4")
                fh.write(
                    struct.pack(
                        "<iiiQiiidiiiiiiiBBBQii",
                        32,         # w
                        32,         # h
                        10,         # sourceBits
                        100,        # curSeq
                        0,          # numDonors
                        form_int,   # formInt (valid: 0 or 1)
                        rule_idx,   # ruleIdx (valid: 0..4)
                        0.6,        # strength
                        1,          # fp32Solver
                        h_mode_int, # hModeInt (valid: 0..2)
                        0,          # hasCurGrainVar
                        0,          # hasCurGrainBand
                        8,          # maxBack
                        6,          # maxAhead
                        4,          # planInt
                        0,          # enableRamps
                        0,          # isCutAtCur
                        0,          # hasNextCut
                        0,          # nextCutSeq
                        0,          # numEvidenceFrames
                        0,          # numWarmupFrames
                    )
                )
                fh.write(struct.pack("<B", 0))  # curQualityWire.mode = 0 (Unknown)
                fh.write(np.full((32, 32), 512.0, dtype="<f8").tobytes())

        # Valid complete TDU4 negative control MUST exit 0!
        with tempfile.TemporaryDirectory(prefix="td_r20_m12_ok_") as m12_ok_dir:
            _write_tdu4_complete(os.path.join(m12_ok_dir, "engine_req.bin"))
            proc_tdu_ok = subprocess.run(
                [exe, "--run-unified", m12_ok_dir],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(proc_tdu_ok.returncode, 0, f"M12 valid TDU4 negative control failed: {proc_tdu_ok.stderr}")

        for bad_enum_lbl, kw_enum in (
            ("formInt=9", {"form_int": 9}),
            ("ruleIdx=99", {"rule_idx": 99}),
            ("hModeInt=9", {"h_mode_int": 9}),
        ):
            with tempfile.TemporaryDirectory(prefix="td_r20_m12_") as m12_dir:
                _write_tdu4_complete(os.path.join(m12_dir, "engine_req.bin"), **kw_enum)
                proc_e = subprocess.run(
                    [exe, "--run-unified", m12_dir],
                    capture_output=True,
                    text=True,
                    timeout=30,
                )
                self.assertNotEqual(
                    proc_e.returncode,
                    0,
                    f"M12: TDU4 bad enum {bad_enum_lbl} must be rejected with non-zero error!",
                )
                self.assertGreater(proc_e.returncode, 0)

        # ---- H6 & H13: TDG2 cut/fade reset isolation & full provenance in run_vpv_multiframe_grain_split ----
        H4, W4 = 96, 128
        H, W = H4 // 2, W4 // 2
        n_frames = 12
        yy, xx = np.meshgrid(np.arange(H4, dtype=np.float32), np.arange(W4, dtype=np.float32), indexing="ij")
        scene_a = torch.full((H4, W4), 720.0, dtype=torch.float32) + 18.0 * torch.from_numpy(
            np.sin(2.0 * math.pi * xx / 3.0).astype(np.float32)
        )
        scene_b = torch.full((H4, W4), 280.0, dtype=torch.float32) + 18.0 * torch.from_numpy(
            np.cos(2.0 * math.pi * yy / 3.0).astype(np.float32)
        )
        uv_mid = torch.full((2, H, W), 512.0, dtype=torch.float32)
        frames_yu: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for fi in range(n_frames):
            base_f = scene_a if fi < 6 else scene_b
            gy_i, guv_i, _ = load_real_film_grain_plate(
                H4, W4, sigma_10bit=10.0, frame_idx=fi, seed=6900 + fi * 101, split="build"
            )
            frames_yu.append(((base_f + gy_i).clamp(0.0, 1023.0), (uv_mid + guv_i).clamp(0.0, 1023.0)))
        zero_f = torch.zeros((2, H, W), dtype=torch.float32)
        zero_flows = {k: (zero_f.clone(), zero_f.clone()) for k in range(n_frames - 1)}

        sp_cut_fade = run_vpv_multiframe_grain_split(
            frames_yu,
            zero_flows,
            source_bits=10,
            source_hz=24.0,
            max_back=8,
            max_ahead=4,
            cuts=[6],
            fading=[9],
        )
        sp_uncut = run_vpv_multiframe_grain_split(
            frames_yu,
            zero_flows,
            source_bits=10,
            source_hz=24.0,
            max_back=8,
            max_ahead=4,
            cuts=[],
            fading=[],
        )
        self.assertEqual(len(sp_cut_fade), n_frames)
        self.assertEqual(int(sp_cut_fade[6].back_frames), 0, "H6: TDG2 cut at frame 6 must reset back_frames == 0!")
        self.assertEqual(int(sp_cut_fade[5].ahead_frames), 0, "H6: TDG2 cut at frame 6 must prevent frame 5 ahead leakage!")
        self.assertGreater(int(sp_uncut[6].back_frames), 0, "H6 negative control: cuts=[] pulls pre-cut back frames at frame 6")
        self.assertEqual(int(sp_cut_fade[9].back_frames), 0, "F3-01: TDG2 fade at frame 9 must reset back_frames == 0!")
        self.assertEqual(int(sp_cut_fade[9].ahead_frames), 0, "F3-01: TDG2 fade at frame 9 must reset ahead_frames == 0!")
        self.assertGreater(int(sp_uncut[9].back_frames), 0, "F3-01 negative control: fading=[] pulls back frames at frame 9")
        self.assertGreater(int(sp_uncut[9].ahead_frames), 0, "F3-01 negative control: fading=[] pulls ahead frames at frame 9")
        for fi, sp_f in enumerate(sp_cut_fade):
            self.assertEqual(sp_f.law_version, 5)
            self.assertEqual(int(sp_f.nonfinite_pixels), 0, f"H13: non-finite pixels at frame {fi}")
            self.assertIsInstance(sp_f.fallback_pixels, int)
            self.assertGreaterEqual(int(sp_f.fallback_pixels), 0)
            self.assertIsInstance(sp_f.dropped_repeat, bool)
            self.assertIsInstance(sp_f.psd_white, bool)

    # ------------------------------------------------------------------
    # 21. [BH5-1..BH5-5] Odd Crop Shapes, No A+B Midpoint Blend, Per-Thing Uncertainty Chaining,
    #     After-Slot NaN Guard & OOB Intermediate Uncertainty Sentinel
    # ------------------------------------------------------------------
    def test_r21_bh5_odd_crop_no_ab_midpoint_per_thing_unc_after_nan_and_oob_unc(self) -> None:
        import ops as _dj_ops
        from contracts import FrameFetchVisibility
        from td.run_td import build_ten_shown_pictures_td_to_dejudder
        from td.t2_align import _chain_uncertainty_cells, _make_default_open_cut

        pipe = TdPipeline(device=CPU)

        # ---- BH5-1: Odd H4/W4 crop (109, 193) with UV/thing/flow shape (55, 97) in mean AND engine modes ----
        H4_o, W4_o = 109, 193
        H_o, W_o = (H4_o + 1) // 2, (W4_o + 1) // 2  # (55, 97)
        yy_o, xx_o = torch.meshgrid(
            torch.arange(H4_o, dtype=torch.float32),
            torch.arange(W4_o, dtype=torch.float32),
            indexing="ij",
        )
        odd_splits: Dict[int, GrainSplitFrame] = {}
        odd_things: Dict[int, torch.Tensor] = {}
        odd_cuts: Dict[int, Any] = {}
        for fi in range(5):
            sx_o = xx_o - 0.5 * float(fi)
            sy_o = yy_o - 0.25 * float(fi)
            clean_o = (
                512.0
                + 45.0 * torch.sin(2.0 * math.pi * sx_o / 18.0) * torch.cos(2.0 * math.pi * sy_o / 16.0)
                + 30.0 * torch.cos(2.0 * math.pi * sx_o / 5.0)
            ).clamp(80.0, 940.0)
            grain_o = 4.0 * torch.sin(2.0 * math.pi * (xx_o + 1.3 * yy_o + 1.7 * fi) / 3.0)
            film_o = (clean_o + grain_o).clamp(0.0, 1023.0)
            clean_uv_o = torch.full((2, H_o, W_o), 512.0, dtype=torch.float32)
            clean_uv_o[0] = 440.0 + 0.5 * torch.arange(W_o, dtype=torch.float32)[None, :]
            clean_uv_o[1] = 580.0 - 0.5 * torch.arange(H_o, dtype=torch.float32)[:, None]
            grain_uv_o = torch.zeros_like(clean_uv_o)
            odd_splits[fi] = GrainSplitFrame(
                frame_idx=fi,
                film_y=film_o,
                film_uv=clean_uv_o.clone(),
                clean_y=clean_o,
                grain_y=grain_o,
                clean_uv=clean_uv_o,
                grain_uv=grain_uv_o,
                separator_tag="known_paired_odd_r21",
                split_law="known_paired",
            )
            th_o = torch.zeros((H_o, W_o), dtype=torch.long)
            x0_th = 20 + fi
            th_o[12:30, x0_th : x0_th + 24] = 1
            odd_things[fi] = th_o
            odd_cuts[fi] = _make_default_open_cut(H_o, W_o, CPU, fi)

        bg_fwd_o = torch.zeros((2, H_o, W_o), dtype=torch.float32)
        bg_fwd_o[0].fill_(0.25)
        bg_fwd_o[1].fill_(0.125)
        fg_fwd_o = torch.zeros((2, H_o, W_o), dtype=torch.float32)
        fg_fwd_o[0].fill_(1.0)
        fg_fwd_o[1].fill_(0.0)

        class _OddCropSource:
            lo = 0
            hi = 4
            source_id = "r21_odd_109x193"
            source_bits = 10
            cuts = ()

            def frame(self, idx: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
                sp = odd_splits[int(idx)]
                return sp.film_y, sp.film_uv, torch.zeros((3, H_o, W_o), dtype=torch.float32)

            def queue_range(self, cur_idx: int) -> Tuple[int, int]:
                return (0, 4)

            def grain_split(self, idx: int) -> GrainSplitFrame:
                return odd_splits[int(idx)]

            def motion_pair(self, k: int, motion_source: str, thing: int = 0) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if not (0 <= int(k) < 4):
                    return None
                f = fg_fwd_o if int(thing) == 1 else bg_fwd_o
                return (f.clone(), (-f).clone())

            def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                return None

            def cut_state(self, idx: int) -> Any:
                return odd_cuts[int(idx)]

            def thing_labels(self, idx: int) -> torch.Tensor:
                return odd_things[int(idx)]

            def expected_coding_error(self, idx: int) -> Optional[torch.Tensor]:
                return None

            def motion_source_actual(self, ms: str) -> str:
                return ms

        src_odd = _OddCropSource()
        film_uv_odd2 = src_odd.frame(2)[1]
        for wm in ("mean", "engine"):
            out_odd = pipe.run(
                src_odd,
                2,
                preset="CORE",
                overrides={"motion_source": "exact", "neighbour_n": 2, "same_thing_only": True, "weight_mode": wm},
            )
            self.assertEqual(len(out_odd.t2.donors), 2)
            for dv in out_odd.t2.donors:
                self.assertEqual(tuple(dv.luma_clean.shape), (H4_o, W4_o), f"BH5-1 ({wm}): donor luma_clean shape mismatch")
                self.assertEqual(tuple(dv.visible_mask.shape), (H4_o, W4_o), f"BH5-1 ({wm}): donor visible_mask shape mismatch")
                self.assertEqual(tuple(dv.position_x4.shape), (H4_o, W4_o), f"BH5-1 ({wm}): donor position_x4 shape mismatch")
                self.assertEqual(tuple(dv.position_y4.shape), (H4_o, W4_o), f"BH5-1 ({wm}): donor position_y4 shape mismatch")
            self.assertEqual(tuple(out_odd.t3.weights_band.shape), (3, 2, H4_o, W4_o), f"BH5-1 ({wm}): weights_band shape mismatch")
            self.assertEqual(tuple(out_odd.t4.out_y.shape), (H4_o, W4_o), f"BH5-1 ({wm}): t4.out_y shape mismatch")
            self.assertEqual(tuple(out_odd.t5.out_y.shape), (H4_o, W4_o), f"BH5-1 ({wm}): t5.out_y shape mismatch")
            self.assertEqual(tuple(out_odd.out_uv.shape), (2, H_o, W_o), f"BH5-1 ({wm}): out_uv shape mismatch")
            self.assertTrue(
                torch.equal(out_odd.out_uv, film_uv_odd2),
                f"BH5-1 ({wm}): odd crop must preserve out_uv at 0.0 ULP!",
            )

        # ---- BH5-2: Entry #13 midpoint NEVER 50/50 A+B blends (both interior va&vb AND hidden-everywhere ~(va|vb)) ----
        H4_b2, W4_b2 = 64, 96
        H_b2, W_b2 = H4_b2 // 2, W4_b2 // 2
        seq_b2 = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=H4_b2, width=W4_b2, n_frames=6, seed=6121, params={"dx_4k": 0.8, "dy_4k": 0.4}
        )
        b_b2 = spoil_exact_sequence(seq_b2, soften_sigma_px=0.8, grain_mode="grain_after_spoil", grain_sigma_10bit=5.0)
        # Keep frame content inside safe range and offset odd frames by +80 codes (Y) and +60 codes (UV) so A != B clearly!
        for fi, sf in enumerate(b_b2.split_frames):
            base_cy = 440.0 + 0.4 * (sf.clean_y - 512.0)
            base_uv = 440.0 + 0.4 * (sf.film_uv - 512.0)
            if fi % 2 == 1:
                base_cy = base_cy + 80.0
                base_uv = base_uv + 60.0
            sf.clean_y = base_cy.clamp(64.0, 960.0)
            sf.film_y = (sf.clean_y + sf.grain_y).clamp(0.0, 1023.0)
            sf.film_uv = base_uv.clamp(64.0, 960.0)
            sf.clean_uv = sf.film_uv.clone()
            sf.grain_uv = torch.zeros_like(sf.film_uv)

        src_b2 = MaterialTdSource(b_b2, device=CPU)
        ov_b2 = {"motion_source": "exact", "neighbour_n": 1}
        shown_b2 = build_ten_shown_pictures_td_to_dejudder(
            src_b2, film_indices=[0, 1, 2, 3, 4], preset="CORE", overrides=ov_b2, pipeline=pipe, device=CPU
        )
        self.assertEqual(len(shown_b2), 10)
        td_0 = pipe.run(src_b2, 0, preset="CORE", overrides=ov_b2)
        td_1 = pipe.run(src_b2, 1, preset="CORE", overrides=ov_b2)
        mp_01 = src_b2.motion_pair(0, "exact", thing=0)
        assert mp_01 is not None
        grid_b2 = _dj_ops.get_grid(H_b2, W_b2, CPU)
        cut_0, cut_1 = src_b2.cut_state(0), src_b2.cut_state(1)
        res_a = REAL_FETCH_FRAME_PLACE(
            0, anchor_frame_idx=0, moment=0.5, thing=0, fwd_motion={0: mp_01[0]}, bwd_motion={1: mp_01[1]},
            target_frame_yu=(td_0.out_y, td_0.out_uv), target_cut=cut_0, grid=grid_b2, device=CPU,
            part_pixel=True, fetch_picture=True,
        )
        res_b = REAL_FETCH_FRAME_PLACE(
            1, anchor_frame_idx=0, moment=0.5, thing=0, fwd_motion={0: mp_01[0]}, bwd_motion={1: mp_01[1]},
            target_frame_yu=(td_1.out_y, td_1.out_uv), target_cut=cut_1, grid=grid_b2, device=CPU,
            part_pixel=True, fetch_picture=True,
        )
        both_vis = (res_a.visibility == int(FrameFetchVisibility.VISIBLE)) & (
            res_b.visibility == int(FrameFetchVisibility.VISIBLE)
        )
        self.assertGreater(int(both_vis.sum()), 1000)
        drawn_0 = shown_b2[1]
        self.assertFalse(drawn_0.is_film_frame)
        self.assertLess(
            float((drawn_0.luma[both_vis] - res_a.luma[both_vis]).abs().max()),
            1e-4,
            "BH5-2: Entry #13 midpoint luma on va&vb must match single-frame res_a.luma (NEVER 50/50 A+B blend)!",
        )
        self.assertGreater(
            float((drawn_0.luma[both_vis] - 0.5 * (res_a.luma[both_vis] + res_b.luma[both_vis])).abs().mean()),
            10.0,
            "BH5-2 negative control: drawn_y must stay >10 codes away from forbidden 0.5*(res_a+res_b) blend!",
        )
        both_vis_h = both_vis[::2, ::2]
        self.assertLess(
            float((drawn_0.chroma[:, both_vis_h] - res_a.chroma[:, both_vis_h]).abs().max()),
            1e-4,
            "BH5-2: Entry #13 midpoint chroma on va&vb must match single-frame res_a.chroma (NEVER 50/50 A+B blend)!",
        )
        self.assertGreater(
            float((drawn_0.chroma[:, both_vis_h] - 0.5 * (res_a.chroma[:, both_vis_h] + res_b.chroma[:, both_vis_h])).abs().mean()),
            10.0,
            "BH5-2 negative control: drawn_uv must stay >10 codes away from forbidden 0.5*(res_a+res_b) blend!",
        )

        # Hidden-everywhere ~(va | vb) fallback case via huge OOB flow -> MUST pick single-frame out_a, NEVER 0.5*(out_a+out_b)!
        seq_oob_b2 = copy.deepcopy(seq_b2)
        huge_flow = torch.zeros((2, H_b2, W_b2), dtype=torch.float32)
        huge_flow[0].fill_(500.0)
        seq_oob_b2.exact_flows_half[0][0] = (huge_flow.clone(), huge_flow.clone())
        b_oob_b2 = copy.deepcopy(b_b2)
        b_oob_b2.seq = seq_oob_b2
        src_oob_b2 = MaterialTdSource(b_oob_b2, device=CPU)
        shown_oob_b2 = build_ten_shown_pictures_td_to_dejudder(
            src_oob_b2, film_indices=[0], preset="OFF", overrides={"motion_source": "exact"}, pipeline=pipe, device=CPU
        )
        out_a_oob = pipe.run(src_oob_b2, 0, preset="OFF")
        out_b_oob = pipe.run(src_oob_b2, 1, preset="OFF")
        self.assertLess(
            float((shown_oob_b2[1].luma - out_a_oob.out_y).abs().max()),
            1e-4,
            "BH5-2: hidden-everywhere ~(va|vb) fallback must pick single-frame out_a.out_y (NEVER 50/50 A+B blend)!",
        )
        self.assertGreater(
            float((shown_oob_b2[1].luma - 0.5 * (out_a_oob.out_y + out_b_oob.out_y)).abs().mean()),
            20.0,
        )
        self.assertLess(
            float((shown_oob_b2[1].chroma - out_a_oob.out_uv).abs().max()),
            1e-4,
            "BH5-2: hidden-everywhere ~(va|vb) chroma fallback must pick single-frame out_a.out_uv!",
        )

        # ---- BH5-3: Foreground per-thing multi-hop uncertainty chaining in run_station_t2_align ----
        H4_fg, W4_fg = 64, 128
        H_fg, W_fg = H4_fg // 2, W4_fg // 2  # (32, 64)
        ch_fg, cw_fg = H4_fg // 16, W4_fg // 16  # (4, 8)
        fg_splits: Dict[int, GrainSplitFrame] = {}
        fg_things: Dict[int, torch.Tensor] = {}
        fg_cuts: Dict[int, Any] = {}
        for fi in range(3):
            cy_f = torch.full((H4_fg, W4_fg), 512.0, dtype=torch.float32)
            uv_f = torch.full((2, H_fg, W_fg), 512.0, dtype=torch.float32)
            fg_splits[fi] = GrainSplitFrame(
                frame_idx=fi,
                film_y=cy_f.clone(),
                film_uv=uv_f.clone(),
                clean_y=cy_f.clone(),
                grain_y=torch.zeros_like(cy_f),
                clean_uv=None,
                grain_uv=None,
                separator_tag="known_paired_bh53",
                split_law="known_paired",
            )
            th_f = torch.zeros((H_fg, W_fg), dtype=torch.long)
            # Half-res 16x16 box (= full-res 32x32) starting at (8..24, 8..24) moving +16 half-px/frame (+32 full-px/frame)
            x0_h = 8 + 16 * fi
            th_f[8:24, x0_h : x0_h + 16] = 1
            fg_things[fi] = th_f
            fg_cuts[fi] = _make_default_open_cut(H_fg, W_fg, CPU, fi)

        bg_zero_fg = torch.zeros((2, H_fg, W_fg), dtype=torch.float32)
        fg_shift = torch.zeros((2, H_fg, W_fg), dtype=torch.float32)
        fg_shift[0].fill_(16.0)  # +16 half-px = +32 full-px/frame!
        u_hop0 = torch.full((ch_fg, cw_fg), 0.10, dtype=torch.float32)
        u_hop1 = torch.full((ch_fg, cw_fg), 0.10, dtype=torch.float32)
        # Advected foreground cells at frame 1: x4 in [48, 80) -> cx in [3, 5), y4 in [16, 48) -> cy in [1, 3)
        u_hop1[1:3, 3:5] = 1.80

        class _PerThingUncSource:
            lo = 0
            hi = 2
            source_id = "r21_bh53_fg_unc"
            source_bits = 10
            cuts = ()

            def frame(self, idx: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
                sp = fg_splits[int(idx)]
                return sp.film_y, sp.film_uv, torch.zeros((3, H_fg, W_fg), dtype=torch.float32)

            def queue_range(self, cur_idx: int) -> Tuple[int, int]:
                return (0, 2)

            def grain_split(self, idx: int) -> GrainSplitFrame:
                return fg_splits[int(idx)]

            def motion_pair(self, k: int, motion_source: str, thing: int = 0) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if int(k) not in (0, 1):
                    return None
                f = fg_shift if int(thing) == 1 else bg_zero_fg
                return (f.clone(), (-f).clone())

            def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if int(k) == 0:
                    return (u_hop0.clone(), u_hop0.clone())
                if int(k) == 1:
                    return (u_hop1.clone(), u_hop1.clone())
                return None

            def cut_state(self, idx: int) -> Any:
                return fg_cuts[int(idx)]

            def thing_labels(self, idx: int) -> torch.Tensor:
                return fg_things[int(idx)]

            def expected_coding_error(self, idx: int) -> Optional[torch.Tensor]:
                return None

            def motion_source_actual(self, ms: str) -> str:
                return ms

        src_fg_u = _PerThingUncSource()
        t1_fg_u = T1FramesOutput(
            cur_idx=0, selected_donors=(2,), spans=(-2,), scene_lo=0, scene_hi=2, queue_lo=0, queue_hi=2,
            eff_max_back=0, eff_max_ahead=2, neighbour_n=1, clamped_by_cut=False, clamped_by_queue=False,
        )
        t2_fg_u = run_station_t2_align(
            src_fg_u,
            t1_fg_u,
            {"motion_source": "ours", "part_pixel": True, "same_thing_only": True},
            CPU,
        )
        self.assertEqual(len(t2_fg_u.donors), 1)
        unc_fg_cells = t2_fg_u.donors[0].uncertainty_px
        self.assertGreaterEqual(
            float(unc_fg_cells[1:3, 1:3].min()),
            1.50,
            f"BH5-3: foreground cells (1..2, 1..2) must chain along tid=1 motion to sqrt(0.1^2+1.8^2)=1.803, got {unc_fg_cells[1:3, 1:3]}",
        )
        # Negative control: pure background cells far from tid=1 stay at sqrt(0.1^2 + 0.1^2) ~= 0.141 (< 0.25)!
        self.assertLess(float(unc_fg_cells[0, 0]), 0.25)
        self.assertLess(float(unc_fg_cells[3, 7]), 0.25)

        # ---- BH5-4: _exec_after non-finite output check (NaN in clean_y & +Inf in clean_uv raise ValueError!) ----
        reg = load_td_registry()
        self.assertIn("deband", reg.rules["after"].choices)
        src_after = MaterialTdSource(
            b_b2,
            shared_inputs={"edge_map": torch.ones((H4_b2, W4_b2), dtype=torch.float32)},
            device=CPU,
        )

        def _after_nan_y(actx: Any) -> AfterResult:
            bad_y = actx.clean_y.clone()
            bad_y[4, 4] = float("nan")
            return AfterResult(clean_y=bad_y, clean_uv=actx.clean_uv.clone())

        def _after_inf_uv(actx: Any) -> AfterResult:
            bad_uv = actx.clean_uv.clone()
            bad_uv[0, 2, 2] = float("inf")
            return AfterResult(clean_y=actx.clean_y.clone(), clean_uv=bad_uv)

        for bad_lbl, bad_fn in (("nan_clean_y", _after_nan_y), ("inf_clean_uv", _after_inf_uv)):
            with temporary_slot_handler("after", "deband", bad_fn):
                with self.assertRaises(
                    ValueError,
                    msg=f"BH5-4: _exec_after must reject non-finite output ({bad_lbl}) with ValueError!",
                ):
                    pipe.run(src_after, 2, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})

        # ---- BH5-5: _chain_uncertainty_cells OOB intermediate hop returns -1.0 (unknown sentinel) ----
        u_oob_h0 = torch.full((ch_fg, cw_fg), 0.20, dtype=torch.float32)
        u_oob_h1 = torch.full((ch_fg, cw_fg), 0.25, dtype=torch.float32)
        fl_oob_0 = torch.zeros((2, H_fg, W_fg), dtype=torch.float32)
        # Left half (xh < 32 -> cx 0..3): zero flow (stays in-bounds); right half (xh >= 32 -> cx 4..7): +200 half-px (far OOB!)
        fl_oob_0[0, :, 32:] = 200.0
        fl_oob_1 = torch.zeros((2, H_fg, W_fg), dtype=torch.float32)

        class _OobUncSource:
            lo = 0
            hi = 2
            source_id = "r21_bh55_oob_unc"
            source_bits = 10
            cuts = ()

            def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if int(k) == 0:
                    return (u_oob_h0.clone(), u_oob_h0.clone())
                if int(k) == 1:
                    return (u_oob_h1.clone(), u_oob_h1.clone())
                return None

            def motion_pair(self, k: int, motion_source: str, thing: int = 0) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
                if int(k) == 0:
                    return (fl_oob_0.clone(), (-fl_oob_0).clone())
                if int(k) == 1:
                    return (fl_oob_1.clone(), fl_oob_1.clone())
                return None

        u_oob_out = _chain_uncertainty_cells(
            _OobUncSource(),
            cur_idx=0,
            donor_idx=2,
            motion_source="ours",
            cells_h=ch_fg,
            cells_w=cw_fg,
            device=CPU,
            fwd_map={0: fl_oob_0, 1: fl_oob_1},
            bwd_map={1: -fl_oob_0, 2: fl_oob_1},
            h_half=H_fg,
            w_half=W_fg,
        )
        # Right half (cx 4..7) went OOB on intermediate hop 0 -> MUST be -1.0 (unknown sentinel)!
        self.assertTrue(
            bool((u_oob_out[:, 4:] == -1.0).all()),
            f"BH5-5: OOB intermediate hop cells [:, 4:] must return -1.0, got {u_oob_out[:, 4:]}",
        )
        # Negative control: in-bounds left half (cx 0..3) returns exact quadrature sqrt(0.20^2 + 0.25^2)!
        exp_inb = math.hypot(0.20, 0.25)
        self.assertLess(
            float((u_oob_out[:, :4] - exp_inb).abs().max()),
            1e-4,
            f"BH5-5 negative control: in-bounds cells [:, :4] must equal {exp_inb:.5f}, got {u_oob_out[:, :4]}",
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
