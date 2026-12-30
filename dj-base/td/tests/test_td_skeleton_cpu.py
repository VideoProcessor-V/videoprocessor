"""test_td_skeleton_cpu.py: Comprehensive pure-CPU verification suite for dj-base/td/ (Part 4).

HARD SAFETY GUARDS:
  - Forces pure CPU (`CUDA_VISIBLE_DEVICES='-1'`, `OMP_NUM_THREADS='2'`, `torch.set_num_threads(2)`,
    `cv2.setNumThreads(1)`) so Lane 1 hardware capture timers are NEVER touched or starved.
  - Zero test weakening, zero skipped assertions, real in-test negative controls everywhere.
  - Covers ALL 8 MUST-FIXes, ALL 10 SHOULD-FIXes, Owner Changes #12-#15, and Test-Only Audit gaps.
"""
from __future__ import annotations

import ast
import copy
import math
import os
import shutil
import struct
import sys
import tempfile
import unittest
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

from cache import StageCache
from contracts import FrameFetchVisibility
from stations.frame_fetch import fetch_frame_place as REAL_FETCH_FRAME_PLACE

from td.contracts_td import (
    GrainSplitFrame,
    MissingSharedProductError,
    ShownPictureSample,
    load_grain_split_files,
    save_grain_split_files,
)
from td.inputs_td import (
    SHARED_INPUT_CONTRACTS,
    SHARED_INPUT_ORDER,
    VPV_MULTIFRAME_SEPARATOR_COMMIT,
    VPV_MULTIFRAME_SEPARATOR_NAME,
    VPV_MULTIFRAME_SPLIT_LAW_TAG,
    assert_multiframe_grain_split,
    assert_not_single_frame_grain_split,
    format_shared_inputs_markdown_table,
    load_inputs_contract_manifest,
)
from td.slots_td import (
    AfterResult,
    BAND_MAX_DEFAULT,
    BandLimitMap,
    CarryResult,
    CarryState,
    ChooserResult,
    ChromaGridSpec,
    ChromaResult,
    EmptySlotError,
    PROTECT_FLAGS,
    PulseResult,
    SLOT_ORDER,
    clear_slot_handlers,
    combine_band_limits_min,
    list_registered_slot_handlers,
    normalize_motion_dial_value,
    temporary_slot_handler,
)
from td.grain_split_bridge import run_vpv_multiframe_grain_split
from td.engine_bridge import (
    VP_TD_ENGINE_COMMIT,
    VP_TD_ENGINE_ROOT,
    _chain_lagrangian_cell_paths,
    _source_signature,
    collect_transitive_bridge_sources,
    cpp_solve_batch,
    run_vp_td_engine_unchanged,
)
from td.material import (
    BANDING_CATEGORIES,
    DEFAULT_FFMPEG_EXE,
    MaterialTdSource,
    RealClipTdSource,
    ShiftedExactMotionSource,
    build_part2b_spoiled_bundle,
    encode_decode_8bit_poor_ffmpeg,
    encode_decode_yuv420p10_ffmpeg,
    generate_banding_gradient_sequence,
    generate_exact_motion_sequence,
    load_part2b_clip_frames,
    load_real_film_grain_plate,
    load_td_material_manifest,
    read_nvf_motion_pair,
    read_y4m_frame,
    read_yuv420_frame,
    scan_local_soft_candidates,
    spoil_banding_sequence,
    spoil_exact_sequence,
    validate_build_fresh_disjoint,
)
from td.metrics_td import (
    DEBANDER_PREPARED_STATUS,
    MOTION_ERROR_SHIFT_PX,
    TD_SHEET_MAX_W,
    WORST_PLACE_RULE_TEXT,
    build_banding_contact_sheet,
    build_keyframe_row_sheet,
    build_prepared_debander_comparison_schema,
    build_td_contact_sheet,
    build_ten_frame_row_sheet,
    measure_banding_metrics,
    measure_colour_apart,
    measure_edge_and_occlusion_harm,
    measure_grain_kept,
    measure_real_vs_invented_detail,
    measure_real_vs_invented_per_band,
    measure_shown_row_steadiness,
    measure_temporal_flicker_per_band,
    plain_sharpen_matched_strength,
    split_luma_bands_lmh,
)
from td.pipeline_td import TdPipeline, compute_td_code_hash
from td.run_td import (
    build_first_table_configs,
    measure_motion_error_curve,
    run_first_table,
    run_part_a_evaluation,
    run_part_b_evaluation,
    run_single_slot_ablation,
)
from td.settings_td import load_td_registry
from td.t1_frames import MAX_AHEAD_LIMIT, MAX_BACK_LIMIT, run_station_t1_frames
from td.t2_align import run_station_t2_align
from td.t3_weights import (
    AMOUNT_RULES,
    DonorEvidence,
    UnifiedDecisionConfig,
    decide_cell_band,
    decide_h_band,
    run_station_t3_weights,
    solve_capped_weights_fp32,
    solve_capped_weights_fp64,
)
from td.t4_detail import run_station_t4_detail
from td.t5_guards import (
    T5_GUARD_HOOKS,
    clear_t5_guards,
    list_t5_guards,
    register_t5_guard,
)

CPU = torch.device("cpu")


def _read_git_head_short(repo_root: str) -> str:
    """Read short commit SHA directly from `.git` (supports both normal repos and git worktree pointer files)."""
    git_entry = os.path.join(repo_root, ".git")
    if os.path.isfile(git_entry):
        with open(git_entry, "r", encoding="utf-8") as fh:
            line = fh.read().strip()
        if not line.startswith("gitdir:"):
            raise RuntimeError(f"Unexpected .git file format in {git_entry}: {line!r}")
        raw_gd = line.split(":", 1)[1].strip()
        git_dir = raw_gd if os.path.isabs(raw_gd) else os.path.normpath(os.path.join(repo_root, raw_gd))
    else:
        git_dir = git_entry

    head_path = os.path.join(git_dir, "HEAD")
    with open(head_path, "r", encoding="utf-8") as fh:
        ref = fh.read().strip()
    if ref.startswith("ref:"):
        rel = ref.split(":", 1)[1].strip()
        # Check worktree git_dir first, then commondir (for linked worktrees)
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
                    return fh.read().strip()[:8]
            packed = os.path.join(sdir, "packed-refs")
            if os.path.isfile(packed):
                with open(packed, "r", encoding="utf-8") as fh:
                    for ln in fh:
                        if not ln.startswith("#") and ln.strip().endswith(rel):
                            return ln.split()[0][:8]
    return ref[:8]


class TestTdSkeletonCpu(unittest.TestCase):
    """Pure-CPU verification of TD skeleton, exact/real material, metrics, and vp-td-engine parity."""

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
        self.assertFalse(torch.cuda.is_available(), "CUDA must remain disabled during pure-CPU TD tests")
        clear_t5_guards()
        clear_slot_handlers()

    def tearDown(self) -> None:
        clear_t5_guards()
        clear_slot_handlers()

    # ------------------------------------------------------------------
    # 1. Settings registry, presets, and Owner Change #12 check
    # ------------------------------------------------------------------
    def test_01_settings_registry_presets_and_change12_no_grain_after_warp(self) -> None:
        reg = load_td_registry()
        self.assertEqual(tuple(sorted(reg.stations.keys())), (1, 2, 3, 4, 5))
        for p in ("OFF", "CORE", "ENGINE"):
            self.assertIn(p, reg.presets)
            eng, sw = reg.resolve_preset(p)
            self.assertTrue(bool(eng))
            self.assertEqual(set(sw.keys()), set(reg.rules.keys()))

        # Owner Change #12: ZERO 'grain_back' or 'grain_after_warp' switch may exist
        for rule_name in reg.rules:
            low = rule_name.lower()
            self.assertNotIn("grain_back", low)
            self.assertNotIn("grain_after", low)
            self.assertNotIn("after_warp", low)

        with self.assertRaises(KeyError):
            reg.validate_switches({"not_a_real_td_switch": 1})
        with self.assertRaises(ValueError):
            reg.validate_switches({"max_back": 9})
        # Entries #17/#20 raised T1 max_ahead ceiling to 6 (8 back, 6 ahead); 6 is valid and 7 fails loudly!
        self.assertEqual(reg.validate_switches({"max_ahead": 6})["max_ahead"], 6)
        with self.assertRaises(ValueError):
            reg.validate_switches({"max_ahead": 7})
        with self.assertRaises(ValueError):
            reg.validate_switches({"motion_source": "invalid_source"})
        # Entry #20 fixed slot order verified in registry
        self.assertEqual(reg.slot_order, SLOT_ORDER)

    # ------------------------------------------------------------------
    # 2. Preset OFF == film frame bit-for-bit (0.0 ULP) + negative control
    # ------------------------------------------------------------------
    def test_02_off_preset_bit_for_bit_zero_ulp_with_negative_control(self) -> None:
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=96, width=144, n_frames=6, seed=1100)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=9.0)
        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(device=CPU)

        film_y, film_uv, _ = src.frame(3)
        off_out = pipe.run(src, 3, preset="OFF")
        self.assertTrue(off_out.passthrough)
        self.assertEqual(off_out.engine, "td_off")
        self.assertTrue(torch.equal(off_out.out_y, film_y), "OFF must match film_y bit-for-bit (0.0 ULP)")
        self.assertTrue(torch.equal(off_out.out_uv, film_uv), "OFF must match film_uv bit-for-bit (0.0 ULP)")

        # Negative control: CORE on the exact same frame MUST modify pixels
        core_out = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "mean"})
        self.assertFalse(core_out.passthrough)
        self.assertFalse(torch.equal(core_out.out_y, film_y), "Negative control failed: CORE did not alter luma")
        self.assertIsNotNone(core_out.t4)
        self.assertGreater(float(core_out.t4.diagnostics["delta_y_rms"]), 0.01)

    # ------------------------------------------------------------------
    # 3. Station T1: reach ceilings, cuts (incl. cut AT cur_idx), lo/hi bounds, queue, N
    # ------------------------------------------------------------------
    def test_03_t1_frames_reach_cuts_bounds_short_queue_and_n_switch(self) -> None:
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=30, seed=1200)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="clean_only")
        reg = load_td_registry()

        src_full = MaterialTdSource(bundle, device=CPU)
        # CORE default reach (8 back, 4 ahead = 12 donors) stays backward-compatible
        _, sw12 = reg.resolve_preset("CORE", overrides={"neighbour_n": 12})
        t1_12 = run_station_t1_frames(src_full, 15, sw12)
        self.assertEqual(len(t1_12.selected_donors), 12)
        self.assertNotIn(15, t1_12.selected_donors)
        self.assertEqual(min(t1_12.selected_donors), 15 - MAX_BACK_LIMIT)
        self.assertEqual(max(t1_12.selected_donors), 15 + 4)

        # Full Entry #17/#20 T1 reach ceiling (8 back, 6 ahead = 14 donors)
        _, sw14 = reg.resolve_preset("CORE", overrides={"neighbour_n": 14, "max_ahead": 6})
        t1_full = run_station_t1_frames(src_full, 15, sw14)
        self.assertEqual(len(t1_full.selected_donors), MAX_BACK_LIMIT + MAX_AHEAD_LIMIT)
        self.assertNotIn(15, t1_full.selected_donors)
        self.assertEqual(min(t1_full.selected_donors), 15 - MAX_BACK_LIMIT)
        self.assertEqual(max(t1_full.selected_donors), 15 + MAX_AHEAD_LIMIT)

        # Boundary tests: cur_idx == lo (no past donors) and cur_idx == hi (no future donors)
        t1_lo = run_station_t1_frames(src_full, src_full.lo, sw12)
        self.assertEqual(t1_lo.selected_donors, (1, 2, 3, 4))
        self.assertTrue(all(d > src_full.lo for d in t1_lo.selected_donors))
        t1_hi = run_station_t1_frames(src_full, src_full.hi, sw12)
        self.assertEqual(len(t1_hi.selected_donors), MAX_BACK_LIMIT)
        self.assertTrue(all(d < src_full.hi for d in t1_hi.selected_donors))

        # Nearest-N switch with past-before-future tie-break
        _, sw4 = reg.resolve_preset("CORE", overrides={"neighbour_n": 4})
        t1_n4 = run_station_t1_frames(src_full, 15, sw4)
        self.assertEqual(t1_n4.selected_donors, (14, 16, 13, 17))
        self.assertEqual(t1_n4.spans, (1, -1, 2, -2))

        _, sw0 = reg.resolve_preset("CORE", overrides={"neighbour_n": 0})
        self.assertEqual(run_station_t1_frames(src_full, 15, sw0).selected_donors, ())

        # Scene cut clamping: cut at 13 and cut at 17 around cur=15
        src_cut = MaterialTdSource(bundle, cuts=(13, 17), device=CPU)
        t1_cut = run_station_t1_frames(src_cut, 15, sw12)
        self.assertTrue(t1_cut.clamped_by_cut)
        self.assertEqual(set(t1_cut.selected_donors), {13, 14, 16})
        self.assertEqual(t1_cut.rejected.get(12), "across_cut")
        self.assertEqual(t1_cut.rejected.get(17), "across_cut")

        # Cut placed AT cur_idx=15: starts new scene at 15 -> ALL past frames < 15 rejected, future 16..19 allowed!
        src_cut_at = MaterialTdSource(bundle, cuts=(15,), device=CPU)
        t1_cut_at = run_station_t1_frames(src_cut_at, 15, sw12)
        self.assertTrue(t1_cut_at.clamped_by_cut)
        self.assertEqual(t1_cut_at.selected_donors, (16, 17, 18, 19))
        self.assertEqual(t1_cut_at.rejected.get(14), "across_cut")

        # Negative control: respect_cuts=False crosses cuts
        _, sw_nocut = reg.resolve_preset("CORE", overrides={"neighbour_n": 12, "respect_cuts": False})
        t1_nocut = run_station_t1_frames(src_cut, 15, sw_nocut)
        self.assertIn(12, t1_nocut.selected_donors)
        self.assertIn(17, t1_nocut.selected_donors)

        # Short-queue clamping
        src_q = MaterialTdSource(bundle, queue_back=2, queue_ahead=1, device=CPU)
        t1_q = run_station_t1_frames(src_q, 15, sw12)
        self.assertTrue(t1_q.clamped_by_queue)
        self.assertEqual(set(t1_q.selected_donors), {13, 14, 16})
        self.assertEqual(t1_q.rejected.get(12), "short_queue")
        self.assertEqual(t1_q.rejected.get(17), "short_queue")

    # ------------------------------------------------------------------
    # 4. Station T2: shared fetch at moment=0.0, MUST-FIX #1 FB error, MUST-FIX #3 no silent fake motion
    # ------------------------------------------------------------------
    def test_04_t2_align_shared_fetch_fg_fb_error_and_no_silent_motion_substitution(self) -> None:
        seq_cross = generate_exact_motion_sequence("two_things_crossing", height=96, width=144, n_frames=6, seed=1300)
        bundle = spoil_exact_sequence(seq_cross, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        reg = load_td_registry()

        # MUST-FIX #3 GREEN: default MaterialTdSource MUST fail loudly when ours / raw_nvidia absent!
        src_strict = MaterialTdSource(bundle, device=CPU)
        for missing_ms in ("ours", "raw_nvidia"):
            _, sw_m = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": missing_ms})
            t1_m = run_station_t1_frames(src_strict, 3, sw_m)
            with self.assertRaises(MissingSharedProductError):
                run_station_t2_align(src_strict, t1_m, sw_m, CPU)

        # Explicit labeled stand-in mode reports honest actual label (NEVER mislabels DIS as 'ours'!)
        src_standin = MaterialTdSource(bundle, allow_standin_motion=True, device=CPU)
        # Injected real flow dict reports genuine 'ours' label
        injected_ours = {k: seq_cross.exact_flows_half[0][k] for k in range(5)}
        src_injected = MaterialTdSource(bundle, ours_flows=injected_ours, device=CPU)

        recorded_calls = []

        def _spy_fetch(*args, **kwargs):
            recorded_calls.append({"args": args, "kwargs": dict(kwargs)})
            return REAL_FETCH_FRAME_PLACE(*args, **kwargs)

        with mock.patch("td.t2_align.fetch_frame_place", side_effect=_spy_fetch):
            # Exact motion: 2 donors x 3 things = 6 shared fetch calls at moment=0.0
            _, sw_ex = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "same_thing_only": True})
            t1_ex = run_station_t1_frames(src_strict, 3, sw_ex)
            t2_ex = run_station_t2_align(src_strict, t1_ex, sw_ex, CPU)
            self.assertEqual(len(recorded_calls), 6)
            self.assertEqual(t2_ex.motion_source_actual, "exact")
            self.assertEqual(t2_ex.diagnostics["thing_motion_fallback_count"], 0)
            for c in recorded_calls:
                self.assertEqual(c["kwargs"]["moment"], 0.0)
                self.assertEqual(c["kwargs"]["anchor_frame_idx"], 3)

            # MUST-FIX #1 GREEN: foreground FB error is ZERO (not contaminated by background motion!)
            for dv in t2_ex.donors:
                self.assertAlmostEqual(float(dv.uncertainty_px.max()), 0.0, places=6)
                valid_fb = dv.fb_error_px[dv.fb_error_px >= 0.0]
                self.assertGreater(valid_fb.numel(), 0)
                self.assertLess(
                    float(valid_fb.max()),
                    1e-3,
                    f"MUST-FIX #1 regression: exact crossing FB error contaminated ({float(valid_fb.max()):.4f} px)!",
                )
                self.assertTrue(bool((dv.visibility == int(FrameFetchVisibility.HIDDEN)).any()))

            # Explicit stand-in labels must NEVER pretend to be 'ours' or 'raw_nvidia'
            for req_ms, exp_actual in (("ours", "standin_opencv_dis"), ("raw_nvidia", "standin_quantized_exact_nvof")):
                recorded_calls.clear()
                _, sw_st = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": req_ms})
                t2_st = run_station_t2_align(src_standin, run_station_t1_frames(src_standin, 3, sw_st), sw_st, CPU)
                self.assertEqual(t2_st.motion_source_actual, exp_actual)
                self.assertEqual(t2_st.donors[0].motion_source_actual, exp_actual)
                self.assertEqual(len(recorded_calls), 6)

            # Injected real 'ours' flows report motion_source_actual == 'ours'
            _, sw_inj = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "ours"})
            t2_inj = run_station_t2_align(src_injected, run_station_t1_frames(src_injected, 3, sw_inj), sw_inj, CPU)
            self.assertEqual(t2_inj.motion_source_actual, "ours")

        # Negative control: same_thing_only=False has large error on moving foreground vs same_thing_only=True
        _, sw_nosame = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "same_thing_only": False})
        t2_nosame = run_station_t2_align(src_strict, t1_ex, sw_nosame, CPU)
        cur_clean = src_strict.grain_split(3).clean_y
        fg_mask4 = (seq_cross.thing_labels_half[3] > 0).repeat_interleave(2, dim=0).repeat_interleave(2, dim=1)
        vis_same = t2_ex.donors[0].visible_mask & fg_mask4
        err_same = float((t2_ex.donors[0].luma_clean - cur_clean).abs()[vis_same].mean())
        err_nosame = float((t2_nosame.donors[0].luma_clean - cur_clean).abs()[vis_same].mean())
        self.assertLess(err_same * 3.0, err_nosame)

        # MUST-FIX #3 (Pass 2): partial injected ours_flows dict (k=0 present, k=1 missing):
        # - allow_standin_motion=False MUST fail loudly with MissingSharedProductError
        # - allow_standin_motion=True MUST report honest mixed stand-in label (NEVER 'ours'!)
        partial_ours = {0: seq_cross.exact_flows_half[0][0], 2: seq_cross.exact_flows_half[0][2]}
        src_partial_strict = MaterialTdSource(bundle, ours_flows=partial_ours, allow_standin_motion=False, device=CPU)
        _, sw_o2 = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "ours"})
        t1_o2 = run_station_t1_frames(src_partial_strict, 2, sw_o2)
        with self.assertRaises(MissingSharedProductError):
            run_station_t2_align(src_partial_strict, t1_o2, sw_o2, CPU)

        src_partial_standin = MaterialTdSource(bundle, ours_flows=partial_ours, allow_standin_motion=True, device=CPU)
        t2_ps = run_station_t2_align(src_partial_standin, t1_o2, sw_o2, CPU)
        self.assertEqual(t2_ps.motion_source_actual, "mixed_ours_and_standin_opencv_dis")
        self.assertEqual(t2_ps.donors[0].motion_source_actual, "mixed_ours_and_standin_opencv_dis")
        self.assertIn("thing_missing_hop_count", t2_ps.diagnostics)

        # Should-Fix #2: test thing_motion_fallback_count increments visibly when foreground thing flow is absent
        seq_fb = copy.deepcopy(seq_cross)
        del seq_fb.exact_flows_half[2]  # remove thing=2 flow so T2 must fall back to BG for thing=2
        b_fb = spoil_exact_sequence(seq_fb, soften_sigma_px=1.0, grain_mode="clean_only")
        src_fb = MaterialTdSource(b_fb, device=CPU)
        t2_fb = run_station_t2_align(src_fb, run_station_t1_frames(src_fb, 3, sw_ex), sw_ex, CPU)
        self.assertGreater(t2_fb.diagnostics["thing_motion_fallback_count"], 0)

        # Part-pixel switch beats whole-pixel on fractional pan
        seq_pan = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=96, width=144, n_frames=5, seed=1305, params={"dx_4k": 0.45, "dy_4k": 0.35}
        )
        src_pan = MaterialTdSource(spoil_exact_sequence(seq_pan, soften_sigma_px=0.5, grain_mode="clean_only"), device=CPU)
        _, sw_sub = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "part_pixel": True})
        _, sw_int = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "part_pixel": False})
        t1_p = run_station_t1_frames(src_pan, 2, sw_sub)
        t2_sub = run_station_t2_align(src_pan, t1_p, sw_sub, CPU)
        t2_int = run_station_t2_align(src_pan, t1_p, sw_int, CPU)
        c_y = src_pan.grain_split(2).clean_y
        intr = torch.zeros_like(c_y, dtype=torch.bool)
        intr[8:-8, 8:-8] = True
        self.assertLess(
            float((t2_sub.donors[0].luma_clean - c_y).abs()[intr].mean()),
            float((t2_int.donors[0].luma_clean - c_y).abs()[intr].mean()),
        )

    # ------------------------------------------------------------------
    # 5. Station T3: `mean` floor + exact C++ oracle parity + commit pin + truncation & grain_var
    # ------------------------------------------------------------------
    def test_05_t3_weights_mean_cpp_oracle_parity_commit_pin_and_truncation(self) -> None:
        # Verify exact vp-td-engine commit pin == 1d1b4463
        self.assertTrue(os.path.isdir(VP_TD_ENGINE_ROOT))
        self.assertEqual(_read_git_head_short(VP_TD_ENGINE_ROOT), VP_TD_ENGINE_COMMIT)

        seq = generate_exact_motion_sequence("two_things_crossing", height=64, width=96, n_frames=7, seed=1400)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="clean_only")
        # Attach optional grain_var_band to verify Should-Fix #5 wiring
        ch, cw = (64 + 15) // 16, (96 + 15) // 16
        for sf in bundle.split_frames:
            sf.grain_var_band = torch.full((ch, cw, 3), 1.5, dtype=torch.float32)

        src = MaterialTdSource(bundle, device=CPU)
        reg = load_td_registry()

        # Mean floor check
        _, sw_m = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "weight_mode": "mean"})
        t1 = run_station_t1_frames(src, 3, sw_m)
        t2 = run_station_t2_align(src, t1, sw_m, CPU)
        t3_m = run_station_t3_weights(src, t2, sw_m, CPU)
        vis = torch.stack([d.visible_mask for d in t2.donors], dim=0).float()
        expected_w = vis / (1.0 + vis.sum(dim=0, keepdim=True))
        self.assertAlmostEqual(float((t3_m.weights_band[0] - expected_w).abs().max()), 0.0, places=6)

        # End-to-end T3 engine run with K=5 (>3) donors verifies truncation counter (Should-Fix #1) & grain_var wiring (Should-Fix #5)
        _, sw_e5 = reg.resolve_preset("CORE", overrides={"neighbour_n": 5, "motion_source": "exact", "weight_mode": "engine"})
        t1_5 = run_station_t1_frames(src, 3, sw_e5)
        t2_5 = run_station_t2_align(src, t1_5, sw_e5, CPU)
        t3_5 = run_station_t3_weights(src, t2_5, sw_e5, CPU)
        self.assertEqual(t3_5.diagnostics["donors_truncated_by_cap"], 2)
        self.assertGreater(t3_5.diagnostics["cells_with_donor_truncation"], 0)
        self.assertTrue(t3_5.diagnostics["known_grain_var_wired"])
        self.assertGreater(t3_5.diagnostics["mean_weight_sum_L"], 0.0)

        # Direct end-to-end parity check: feed T3's actual computed C_cells & evidence on a real scene into C++ bridge!
        from td.t3_weights import (
            K_ENGINE_CELL_PX,
            K_HALF_CELL_PX,
            _compute_cell_second_moments,
            band_noise_gains,
        )
        _, sw_e2 = reg.resolve_preset("CORE", overrides={"neighbour_n": 2, "motion_source": "exact", "weight_mode": "engine", "engine_fp32_solver": False})
        t3_e2 = run_station_t3_weights(src, t2, sw_e2, CPU)
        C_cells_e2, valid_w_e2 = _compute_cell_second_moments(t3_e2.diff_bands, torch.stack([d.visible_mask for d in t2.donors], dim=0))
        cfg_e2 = UnifiedDecisionConfig(rule=sw_e2["engine_amount_rule"], strength=sw_e2["engine_strength"], sourceBits=10, fp32Solve=False)
        noise_gain_e2 = band_noise_gains(0.0, 0.0, 0.0)
        e2_queries = []
        e2_coords = []
        for cy_i in range(ch):
            py_c = min(64 - 1, cy_i * K_ENGINE_CELL_PX + K_HALF_CELL_PX)
            for cx_i in range(cw):
                px_c = min(96 - 1, cx_i * K_ENGINE_CELL_PX + K_HALF_CELL_PX)
                slots = [k for k in range(2) if valid_w_e2[cy_i, cx_i, k] > 0.0]
                if not slots:
                    continue
                for b_i in range(3):
                    C_sub = [[float(C_cells_e2[cy_i, cx_i, b_i, slots[i], slots[j]]) for j in range(len(slots))] for i in range(len(slots))]
                    ev_sub = []
                    for sl in slots:
                        vx = float(t2.donors[sl].position_x4[py_c, px_c]) - (float(px_c) + 0.5)
                        vy = float(t2.donors[sl].position_y4[py_c, px_c]) - (float(py_c) + 0.5)
                        qx = int(math.floor((vx - math.floor(vx)) * 16.0 + 0.5)) % 16
                        qy = int(math.floor((vy - math.floor(vy)) * 16.0 + 0.5)) % 16
                        pg = band_noise_gains(0.0, qx / 16.0, qy / 16.0)
                        kept_b = pg[b_i] / noise_gain_e2[b_i] if noise_gain_e2[b_i] > 0.0 else 1.0
                        ev_sub.append(
                            DonorEvidence(
                                uncertaintyPx=float(t2.donors[sl].uncertainty_px[cy_i, cx_i]),
                                fbErrorPx=float(t2.donors[sl].fb_error_px[cy_i, cx_i]),
                                knownGrainVar=1.5 * (1.0 + kept_b),  # cur(1.5) + donor(1.5) * kept (M1 phase gain)
                            )
                        )
                    e2_queries.append({"kind": "DECIDE", "n": len(slots), "band": b_i, "C": C_sub, "evidence": ev_sub, "config": cfg_e2})
                    e2_coords.append((cy_i, cx_i, b_i, slots))
        self.assertGreater(len(e2_queries), 0)
        e2_cpp = cpp_solve_batch(e2_queries)
        for (cy_i, cx_i, b_i, slots), cr_i in zip(e2_coords, e2_cpp):
            for pos_i, sl in enumerate(slots):
                w_py = float(t3_e2.cell_weights[b_i, sl, cy_i, cx_i])
                self.assertLessEqual(abs(w_py - cr_i["weights"][pos_i]), 1e-6, f"End-to-end T3 vs C++ mismatch at ({cy_i},{cx_i},b={b_i})")

        # 42-case stress batch against REAL compiled C++ vp-td-engine (1d1b4463)
        queries = []
        solve_cases = [
            (1, 0.8, [[12.0]], [0.5]),
            (1, 0.2, [[12.0]], [0.5]),
            (1, 0.0, [[12.0]], [0.5]),
            (2, 0.8, [[10.0, 4.0], [4.0, 12.0]], [0.5, 0.4]),
            (2, 0.45, [[10.0, 4.0], [4.0, 12.0]], [0.5, 0.4]),
            (2, 0.8, [[10.0, 9.95], [9.95, 10.0]], [0.6, 0.6]),
            (3, 0.8, [[14.0, 5.0, 2.0], [5.0, 16.0, 6.0], [2.0, 6.0, 20.0]], [0.5, 0.45, 0.4]),
            (3, 0.5, [[14.0, 5.0, 2.0], [5.0, 16.0, 6.0], [2.0, 6.0, 20.0]], [0.5, 0.45, 0.4]),
            (3, 0.8, [[25.0, -4.0, 3.0], [-4.0, 9.0, 1.5], [3.0, 1.5, 4.0]], [0.35, 0.6, 0.25]),
            (3, 0.8, [[10.0, 6.0, 5.0], [4.0, 12.0, 3.0], [5.0, 7.0, 14.0]], [0.5, 0.5, 0.5]),
            (2, 0.8, [[0.0, 0.0], [0.0, 10.0]], [0.5, 0.5]),
            (2, 0.8, [[float("nan"), 1.0], [1.0, 10.0]], [0.5, 0.5]),
        ]
        for n, cap, C, g in solve_cases:
            queries.append({"kind": "SOLVE64", "n": n, "sum_cap": cap, "C": C, "g": g})
            queries.append({"kind": "SOLVE32", "n": n, "sum_cap": cap, "C": C, "g": g})

        C3 = [[18.0, 6.0, 3.0], [6.0, 24.0, 8.0], [3.0, 8.0, 30.0]]
        ev3 = [
            DonorEvidence(uncertaintyPx=0.15, fbErrorPx=0.25, knownGrainVar=2.0, curError=20.0, donorError=10.0),
            DonorEvidence(uncertaintyPx=0.35, fbErrorPx=0.40, knownGrainVar=2.0, curError=20.0, donorError=18.0),
            DonorEvidence(uncertaintyPx=0.60, fbErrorPx=0.55, knownGrainVar=2.0, curError=20.0, donorError=30.0),
        ]
        for rule in AMOUNT_RULES:
            for fp32 in (False, True):
                cfg = UnifiedDecisionConfig(rule=rule, strength=0.6, sourceBits=10, fp32Solve=fp32)
                queries.append({"kind": "DECIDE", "n": 3, "band": 0, "C": C3, "evidence": ev3, "config": cfg})
        queries.append({
            "kind": "DECIDE", "n": 3, "band": 2, "C": C3, "evidence": ev3,
            "config": UnifiedDecisionConfig(rule="match*difference", strength=0.75, sourceBits=12, fp32Solve=False),
        })
        ev_veto = [DonorEvidence(uncertaintyPx=0.1, fbErrorPx=0.1, veto=True), DonorEvidence(uncertaintyPx=0.2, fbErrorPx=0.2), DonorEvidence(uncertaintyPx=0.3, fbErrorPx=0.3)]
        queries.append({
            "kind": "DECIDE", "n": 3, "band": 1, "C": C3, "evidence": ev_veto,
            "config": UnifiedDecisionConfig(rule="match*difference", strength=0.6, sourceBits=10, fp32Solve=True),
        })
        C_nan_off = [[18.0, float("nan"), 3.0], [float("nan"), 24.0, 8.0], [3.0, 8.0, 30.0]]
        queries.append({
            "kind": "DECIDE", "n": 3, "band": 0, "C": C_nan_off, "evidence": ev3,
            "config": UnifiedDecisionConfig(rule="match*difference", strength=0.6, sourceBits=10, fp32Solve=False),
        })
        queries.append({
            "kind": "DECIDE", "n": 1, "band": 0, "C": [[10.0]], "evidence": [DonorEvidence(uncertaintyPx=float("nan"), fbErrorPx=0.1)],
            "config": UnifiedDecisionConfig(rule="match*difference", strength=0.6, sourceBits=10, fp32Solve=False),
        })
        queries.append({
            "kind": "DECIDE", "n": 2, "band": 0, "C": [[0.0, 0.0], [0.0, 0.0]], "evidence": ev3[:2],
            "config": UnifiedDecisionConfig(rule="match*difference", strength=0.6, sourceBits=10, fp32Solve=False),
        })
        cfg_h = UnifiedDecisionConfig(rule="match*difference", strength=0.6, sourceBits=10, fp32Solve=True)
        queries.append({"kind": "DECIDEH", "n": 3, "C": C3, "evidence": ev3, "single_share": [0.4, 0.2, 0.0], "blend_share": 0.4, "config": cfg_h})
        queries.append({"kind": "DECIDEH", "n": 2, "C": C3, "evidence": ev3[:2], "single_share": [0.6, 0.5, 0.0], "blend_share": 0.5, "config": cfg_h})
        queries.append({"kind": "DECIDEH", "n": 2, "C": C3, "evidence": ev3[:2], "single_share": [-0.1, 0.5, 0.2], "blend_share": 0.5, "config": cfg_h})

        cpp_out = cpp_solve_batch(queries)
        for idx, (q, cr) in enumerate(zip(queries, cpp_out)):
            kind = q["kind"]
            if kind == "SOLVE64":
                pr = solve_capped_weights_fp64(q["C"], q["g"], q["n"], q["sum_cap"])
                self.assertEqual(pr.solved, cr["solved"])
                for w_p, w_c in zip(pr.weights, cr["weights"]):
                    self.assertLessEqual(abs(w_p - w_c), 1e-12)
            elif kind == "SOLVE32":
                pr = solve_capped_weights_fp32(q["C"], q["g"], q["n"], q["sum_cap"])
                self.assertEqual(pr.solved, cr["solved"])
                for w_p, w_c in zip(pr.weights, cr["weights"]):
                    self.assertLessEqual(abs(w_p - w_c), 1e-6)
            elif kind == "DECIDE":
                pr = decide_cell_band(q["C"], q["evidence"], q["n"], q["band"], q["config"])
                self.assertEqual(pr.reason, cr["reason"])
                self.assertEqual(pr.closed, cr["closed"])
                self.assertEqual(pr.donorFlags, cr["donorFlags"])
                tol = 1e-6 if q["config"].fp32Solve else 1e-12
                for w_p, w_c in zip(pr.weights, cr["weights"]):
                    self.assertLessEqual(abs(w_p - w_c), tol)
            elif kind == "DECIDEH":
                pr = decide_h_band(q["C"], q["evidence"], q["n"], q["single_share"], q["blend_share"], q["config"])
                self.assertEqual(pr.reason, cr["reason"])
                self.assertEqual(pr.badShare, cr["badShare"])
                self.assertEqual(pr.shareScaled, cr["shareScaled"])
                self.assertEqual(pr.donorFlags, cr["donorFlags"])
                tol = 1e-6 if q["config"].fp32Solve else 1e-12
                for w_p, w_c in zip(pr.weights, cr["weights"]):
                    self.assertLessEqual(abs(w_p - w_c), tol)

    # ------------------------------------------------------------------
    # 6. Preset ENGINE: unmodified vp-td-engine + MUST-FIX #4 Lagrangian multi-hop & OOB marking
    # ------------------------------------------------------------------
    def test_06_preset_engine_lagrangian_multihop_oob_and_grain_var_forwarding(self) -> None:
        # Part A: MUST-FIX #4 GREEN — Lagrangian multi-hop rotation matches analytic 2-hop rotation
        # (unlike Eulerian sum!) and marks out-of-frame landings as covered=1!
        ang = 0.08  # large enough rotation so 2-hop Eulerian vs Lagrangian diverges sharply!
        seq_turn = generate_exact_motion_sequence(
            "turn", height=96, width=144, n_frames=6, seed=1501, params={"angle_rad_per_frame": ang}
        )
        b_turn = spoil_exact_sequence(seq_turn, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0)
        ch, cw = (96 + 15) // 16, (144 + 15) // 16
        for sf in b_turn.split_frames:
            sf.grain_var_luma = torch.full((ch, cw), 1.0, dtype=torch.float32)
            sf.grain_var_band = torch.full((ch, cw, 3), 0.5, dtype=torch.float32)
        src_turn = MaterialTdSource(b_turn, device=CPU)

        vx, vy, _unc, fb, oob = _chain_lagrangian_cell_paths(src_turn, 2, 4, "exact", 48, 72, ch, cw)
        # Analytic 2-hop rotation displacement at an interior cell (cx=1, cy=1 -> 4K center (24, 24))
        cx4, cy4 = (144 - 1) * 0.5, (96 - 1) * 0.5
        rx, ry = 24.0 - cx4, 24.0 - cy4
        c2, s2 = math.cos(2.0 * ang), math.sin(2.0 * ang)
        exp_vx = (cx4 + c2 * rx - s2 * ry) - 24.0
        exp_vy = (cy4 + s2 * rx + c2 * ry) - 24.0
        # Compare Lagrangian error vs naive Eulerian 2x single-step error
        c1, s1 = math.cos(ang), math.sin(ang)
        eul_vx = 2.0 * ((cx4 + c1 * rx - s1 * ry) - 24.0)
        eul_vy = 2.0 * ((cy4 + s1 * rx + c1 * ry) - 24.0)
        lag_err = math.hypot(float(vx[1, 1]) - exp_vx, float(vy[1, 1]) - exp_vy)
        eul_err = math.hypot(eul_vx - exp_vx, eul_vy - exp_vy)
        self.assertLess(lag_err, 0.25, f"Lagrangian 2-hop error too large: {lag_err:.3f}")
        self.assertLess(lag_err * 2.0, eul_err, f"Lagrangian ({lag_err:.3f}) must beat Eulerian ({eul_err:.3f})")
        self.assertLess(float(fb[~oob].max()), 0.25, "Reverse Lagrangian FB error on interior exact turn must stay near zero")

        # Part B: Large pan causes out-of-frame landings -> MUST be marked covered=1 (oob_cells_marked_covered > 0!)
        seq_oob = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=96, width=144, n_frames=5, seed=1505, params={"dx_4k": 32.0, "dy_4k": 0.0}
        )
        b_oob = spoil_exact_sequence(seq_oob, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0)
        src_oob = MaterialTdSource(b_oob, device=CPU)
        pipe = TdPipeline(device=CPU)
        out_oob = pipe.run(src_oob, 2, preset="ENGINE", overrides={"motion_source": "exact", "neighbour_n": 3})
        self.assertGreater(out_oob.diagnostics["oob_cells_marked_covered"], 0)
        self.assertIn("processed=1", str(out_oob.diagnostics["engine_status"]))

        # Part C: Full ENGINE run from disk split files + grain_var forwarding + unknown-rule ValueError check
        with tempfile.TemporaryDirectory(prefix="td_eng_split_") as tmp_dir:
            b_disk = spoil_exact_sequence(
                seq_turn, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0, save_split_dir=tmp_dir
            )
            src_disk = MaterialTdSource(b_disk, load_from_disk_dir=tmp_dir, device=CPU)
            out_e = pipe.run(src_disk, 3, preset="ENGINE", overrides={"motion_source": "exact"})
            self.assertEqual(out_e.engine, "vp_td_engine")
            self.assertIn("processed=1", str(out_e.diagnostics["engine_status"]))
            self.assertIn("nonfinite=0", str(out_e.diagnostics["engine_status"]))
            cur_sp = src_disk.grain_split(3)
            gr = measure_grain_kept(out_e.out_y, out_e.clean_out_y, cur_sp.grain_y)
            self.assertGreaterEqual(gr["grain_proj_pct"], 95.0)

        # Forwarded cur + donor grain_var check on src_turn AND prove it measurably affects ENGINE output vs None!
        b_nogv = spoil_exact_sequence(seq_turn, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0)
        b_higv = copy.deepcopy(b_nogv)
        for sf in b_higv.split_frames:
            sf.grain_var_luma = torch.full((ch, cw), 250.0, dtype=torch.float32)
            sf.grain_var_band = torch.full((ch, cw, 3), 250.0, dtype=torch.float32)
        out_nogv = pipe.run(MaterialTdSource(b_nogv, device=CPU), 3, preset="ENGINE", overrides={"motion_source": "exact"})
        out_higv = pipe.run(MaterialTdSource(b_higv, device=CPU), 3, preset="ENGINE", overrides={"motion_source": "exact"})
        self.assertTrue(out_higv.diagnostics["forwarded_grain_var_luma"])
        self.assertTrue(out_higv.diagnostics["forwarded_grain_var_band"])
        self.assertGreater(out_higv.diagnostics["forwarded_donor_grain_var_count"], 0)
        self.assertGreater(
            float((out_higv.clean_out_y - out_nogv.clean_out_y).abs().mean()),
            1e-4,
            "Forwarding cur+donor grain_var into UnifiedEngine must measurably change output vs None",
        )

        # MUST-FIX #1 (Pass 2): recursive transitive #include discovery includes products/TdV2PairLighting.h
        # and editing it in an isolated temp copy changes _source_signature() immediately!
        trans_sources = collect_transitive_bridge_sources(VP_TD_ENGINE_ROOT)
        rel_keys = [rk for rk, _ in trans_sources]
        pair_light_hits = [rk for rk in rel_keys if rk.endswith("products/TdV2PairLighting.h")]
        self.assertEqual(len(pair_light_hits), 1, f"Expected transitive TdV2PairLighting.h in {rel_keys}")

        with tempfile.TemporaryDirectory(prefix="td_inc_sig_") as tmp_eng:
            src_src = os.path.join(VP_TD_ENGINE_ROOT, "src")
            dst_src = os.path.join(tmp_eng, "src")
            for rk, ap in trans_sources:
                if rk.startswith("vp_td_engine/src/"):
                    rel_sub = rk[len("vp_td_engine/src/"):]
                    dst_f = os.path.join(dst_src, *rel_sub.split("/"))
                    os.makedirs(os.path.dirname(dst_f), exist_ok=True)
                    shutil.copy2(ap, dst_f)
            sig_before = _source_signature(tmp_eng)
            pl_copy = os.path.join(dst_src, "VP-V", "modules", "repair", "temporal_detail", "v2", "products", "TdV2PairLighting.h")
            with open(pl_copy, "a", encoding="utf-8") as fh:
                fh.write("\n// transitive header edit check\n")
            sig_after = _source_signature(tmp_eng)
            self.assertNotEqual(sig_before, sig_after, "Editing transitive TdV2PairLighting.h must change _source_signature!")

        # MUST-FIX #2 (Pass 2): run_vp_td_engine_unchanged MUST surface dropped_donors visibly!
        b_drop = spoil_exact_sequence(seq_turn, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0)
        b_drop.split_frames[2].clean_y = None
        out_drop_clean = pipe.run(MaterialTdSource(b_drop, device=CPU), 3, preset="ENGINE", overrides={"motion_source": "exact", "neighbour_n": 2})
        self.assertEqual(out_drop_clean.diagnostics["dropped_donors"].get(2), "missing_shared_clean_picture")

        seq_nomot = copy.deepcopy(seq_turn)
        del seq_nomot.exact_flows_half[0][3]  # break forward hop 3->4 so donor 4 has missing motion chain
        b_nomot = spoil_exact_sequence(seq_nomot, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=8.0)
        out_drop_mot = pipe.run(MaterialTdSource(b_nomot, device=CPU), 3, preset="ENGINE", overrides={"motion_source": "exact", "neighbour_n": 2})
        self.assertEqual(out_drop_mot.diagnostics["dropped_donors"].get(4), "missing_exact_motion_chain")

        # Negative control (Should-Fix #4): unknown engine_amount_rule must raise ValueError loudly
        t1_x = run_station_t1_frames(src_turn, 3, load_td_registry().resolve_preset("ENGINE")[1])
        with self.assertRaises(ValueError):
            run_vp_td_engine_unchanged(
                src_turn, 3, t1_x, {"motion_source": "exact", "engine_amount_rule": "bogus_rule"}, CPU
            )

    # ------------------------------------------------------------------
    # 7. Station T4 HARD RULE: deep AST (incl. aliases & C++ bridge) + runtime + chroma grain + codec
    # ------------------------------------------------------------------
    def test_07_t4_hard_rule_ast_aliases_cpp_runtime_and_grain_before_codec(self) -> None:
        # Part A: Static AST + alias audit across ALL production td/*.py AND td_engine_bridge.cpp
        forbidden_names = (
            "separate_grain",
            "split_grain",
            "estimate_grain",
            "compute_grain",
            "extract_grain",
            "grain_separator",
            "grain_after_warp",
            "grain_back",
            "post_warp",
        )
        runtime_station_files = {
            "t1_frames.py",
            "t2_align.py",
            "t3_weights.py",
            "t4_detail.py",
            "t5_guards.py",
            "pipeline_td.py",
        }
        runtime_no_blur_files = {"t4_detail.py", "t1_frames.py", "t5_guards.py", "pipeline_td.py"}
        forbidden_runtime_all_targets = {
            "Conv2d",
            "filter2D",
            "gaussian_filter",
        }
        forbidden_blur_targets = {
            "conv2d",
            "Conv2d",
            "GaussianBlur",
            "blur",
            "avg_pool2d",
            "medianBlur",
            "bilateralFilter",
            "filter2D",
            "gaussian_filter",
            "_gaussian_blur_2d",
            "_separable_blur_replicate",
            "_separable_gaussian_2d",
        }

        py_files = []
        for root, dirs, files in os.walk(_TD_DIR):
            dirs[:] = [d for d in dirs if d not in ("tests", "__pycache__", "cache", "results")]
            for fn in files:
                if fn.endswith(".py"):
                    py_files.append(os.path.join(root, fn))
        self.assertGreaterEqual(len(py_files), 10)

        for fp in py_files:
            with open(fp, "r", encoding="utf-8") as fh:
                src_txt = fh.read()
            tree = ast.parse(src_txt, filename=fp)
            base_fn = os.path.basename(fp)
            is_runtime_station = base_fn in runtime_station_files
            no_blur = base_fn in runtime_no_blur_files
            if is_runtime_station:
                for bad_src_tok in ("post_warp", "GrainSplit::Compute"):
                    self.assertNotIn(
                        bad_src_tok,
                        src_txt,
                        f"Forbidden runtime source token {bad_src_tok!r} in {fp}",
                    )

            # Track import aliases AND local variable reassignments (`f = F.conv2d`) + dynamic getattr!
            alias_map = {}
            for node in ast.walk(tree):
                if isinstance(node, ast.ImportFrom):
                    mod = (node.module or "").lower()
                    for bad in forbidden_names:
                        self.assertNotIn(bad, mod, f"Forbidden import {mod!r} in {fp}")
                    for al in node.names:
                        orig_n = al.name
                        bound_n = al.asname or al.name
                        alias_map[bound_n] = orig_n
                        if is_runtime_station:
                            self.assertNotIn(
                                orig_n,
                                forbidden_runtime_all_targets,
                                f"Forbidden runtime filter import {orig_n!r} in {fp}",
                            )
                        if no_blur:
                            self.assertNotIn(orig_n, forbidden_blur_targets, f"Forbidden blur import {orig_n!r} in {fp}")
                elif isinstance(node, ast.Import):
                    for al in node.names:
                        alias_map[al.asname or al.name] = al.name
                elif isinstance(node, ast.Assign):
                    rhs_name = ""
                    if isinstance(node.value, ast.Attribute):
                        rhs_name = node.value.attr
                    elif isinstance(node.value, ast.Name):
                        rhs_name = alias_map.get(node.value.id, node.value.id)
                    if rhs_name:
                        for tgt in node.targets:
                            if isinstance(tgt, ast.Name):
                                alias_map[tgt.id] = rhs_name

            for node in ast.walk(tree):
                if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                    nm = node.name.lower()
                    for bad in forbidden_names:
                        self.assertNotIn(bad, nm, f"Forbidden grain-separation symbol {node.name!r} in {fp}")
                elif isinstance(node, ast.Call):
                    callee = ""
                    if isinstance(node.func, ast.Name):
                        callee = alias_map.get(node.func.id, node.func.id)
                    elif isinstance(node.func, ast.Attribute):
                        callee = node.func.attr
                    # Also catch dynamic `getattr(obj, "conv2d")` or `getattr(obj, "separate_grain")`
                    if callee == "getattr" and len(node.args) >= 2 and isinstance(node.args[1], ast.Constant) and isinstance(node.args[1].value, str):
                        dyn_attr = node.args[1].value
                        for bad in forbidden_names:
                            self.assertNotIn(bad, dyn_attr.lower(), f"Forbidden dynamic getattr({dyn_attr!r}) in {fp}")
                        if is_runtime_station:
                            self.assertNotIn(
                                dyn_attr,
                                forbidden_runtime_all_targets,
                                f"Forbidden runtime dynamic getattr({dyn_attr!r}) in {fp}",
                            )
                        if no_blur:
                            self.assertNotIn(dyn_attr, forbidden_blur_targets, f"Forbidden dynamic blur getattr({dyn_attr!r}) in {fp}")
                    for bad in forbidden_names:
                        self.assertNotIn(bad, callee.lower(), f"Forbidden call {callee!r} in {fp}")
                    if is_runtime_station:
                        self.assertNotIn(
                            callee,
                            forbidden_runtime_all_targets,
                            f"Forbidden runtime filter call {callee!r} in {fp}",
                        )
                    if no_blur:
                        self.assertNotIn(callee, forbidden_blur_targets, f"Forbidden blur call {callee!r} in {fp}")

        # Audit td/cpp/td_engine_bridge.cpp too: must pass PictureForm::GrainSplit, zero private grain separator
        bridge_cpp = os.path.join(_TD_DIR, "cpp", "td_engine_bridge.cpp")
        with open(bridge_cpp, "r", encoding="utf-8") as fh:
            cpp_txt = fh.read()
        self.assertIn("PictureForm::GrainSplit", cpp_txt)
        for bad in ("SeparateGrain", "SplitGrain", "EstimateGrain", "GrainSplit::Compute", "post_warp"):
            self.assertNotIn(bad, cpp_txt)

        # Part B: Runtime HARD RULE negative controls (missing split, missing grain_y, clean_uv without grain_uv)
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=96, width=144, n_frames=6, seed=1600)
        with tempfile.TemporaryDirectory(prefix="td_t4_split_") as tmp_dir:
            bundle = spoil_exact_sequence(
                seq, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=10.0, save_split_dir=tmp_dir
            )
            pipe = TdPipeline(device=CPU)

            with self.assertRaises(MissingSharedProductError):
                pipe.run(MaterialTdSource(bundle, drop_grain_split=True, device=CPU), 3, preset="CORE", overrides={"motion_source": "exact"})

            # Should-Fix #3: both asymmetric chroma-grain states MUST raise MissingSharedProductError loudly
            b_bad_uv = copy.deepcopy(bundle)
            b_bad_uv.split_frames[3].grain_uv = None
            with self.assertRaises(MissingSharedProductError):
                pipe.run(MaterialTdSource(b_bad_uv, device=CPU), 3, preset="CORE", overrides={"motion_source": "exact"})

            b_bad_uv2 = copy.deepcopy(bundle)
            b_bad_uv2.split_frames[3].clean_uv = None
            with self.assertRaises(MissingSharedProductError):
                pipe.run(MaterialTdSource(b_bad_uv2, device=CPU), 3, preset="CORE", overrides={"motion_source": "exact"})

            # Load strictly from disk files & verify grain kept vs naive raw average negative control
            src_disk = MaterialTdSource(bundle, load_from_disk_dir=tmp_dir, device=CPU)
            core_out = pipe.run(src_disk, 3, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "mean"})
            self.assertTrue(os.path.isfile(core_out.t4.grain_source_files["clean_y"]))
            self.assertTrue(os.path.isfile(core_out.t4.grain_source_files["grain_y"]))
            self.assertEqual(core_out.t4.diagnostics["grain_policy"], "present_own_before_dejudder")

            cur_sp = src_disk.grain_split(3)
            gr_core = measure_grain_kept(core_out.out_y, core_out.clean_out_y, cur_sp.grain_y)
            self.assertGreaterEqual(gr_core["grain_proj_pct"], 95.0)
            self.assertGreaterEqual(gr_core["grain_corr"], 0.99)

            raw_stack = [src_disk.frame(i)[0] for i in (3,) + core_out.selected_donors]
            gr_naive = measure_grain_kept(torch.stack(raw_stack, dim=0).mean(dim=0), core_out.clean_out_y, cur_sp.grain_y)
            self.assertLess(gr_naive["grain_proj_pct"], 45.0)

            os.remove(os.path.join(tmp_dir, "frame_000003_grain_y.npy"))
            with self.assertRaises(MissingSharedProductError):
                load_grain_split_files(tmp_dir, 3, device=CPU)

        # Part C: End-to-end pipeline run on `grain_before_spoil` + real libx264 codec
        b_gbs = spoil_exact_sequence(
            seq, soften_sigma_px=1.0, codec="libx264", bitrate_tier="ordinary", gop=3, grain_mode="grain_before_spoil", grain_sigma_10bit=8.0
        )
        self.assertIn("rate-control residual", b_gbs.notes["codec_rate_control_coupling"])
        src_gbs = MaterialTdSource(b_gbs, device=CPU)
        out_gbs = TdPipeline(device=CPU).run(src_gbs, 3, preset="CORE", overrides={"motion_source": "exact"})
        gr_gbs = measure_grain_kept(out_gbs.out_y, out_gbs.clean_out_y, src_gbs.grain_split(3).grain_y)
        self.assertGreaterEqual(gr_gbs["grain_proj_pct"], 95.0)

    # ------------------------------------------------------------------
    # 8. Station T5: strictly empty hook list in skeleton
    # ------------------------------------------------------------------
    def test_08_t5_guards_empty_hook_registry_only(self) -> None:
        self.assertEqual(list_t5_guards(), ())
        self.assertEqual(len(T5_GUARD_HOOKS), 0)

        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=5, seed=1700)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(device=CPU)

        for g_en in (False, True):
            out = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "guards_enabled": g_en})
            self.assertEqual(out.t5.hooks_run, ())
            self.assertFalse(out.t5.modified)
            self.assertTrue(torch.equal(out.t5.out_y, out.t4.out_y))
            self.assertTrue(torch.equal(out.t5.out_uv, out.t4.out_uv))

    # ------------------------------------------------------------------
    # 9. MUST-FIX #2 GREEN: StageCache invalidation on switch, input, T5 hook, and td/*.py code edit
    # ------------------------------------------------------------------
    def test_09_stage_cache_invalidation_switch_input_t5_hook_and_td_code(self) -> None:
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=5, seed=1800)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        src = MaterialTdSource(bundle, device=CPU)
        reg = load_td_registry()

        with tempfile.TemporaryDirectory(prefix="td_cache_") as cdir:
            cache = StageCache(reg, cache_dir=cdir, enable_disk=True)
            pipe = TdPipeline(registry=reg, cache=cache, device=CPU)

            # 1. Cold -> Warm -> T3 switch change
            r1 = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine", "guards_enabled": True})
            self.assertEqual(r1.station_cache_hit, {1: False, 2: False, 3: False, 4: False, 5: False})

            r2 = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine", "guards_enabled": True})
            self.assertEqual(r2.station_cache_hit, {1: True, 2: True, 3: True, 4: True, 5: True})

            r3 = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "mean", "guards_enabled": True})
            self.assertEqual(r3.station_cache_hit, {1: True, 2: True, 3: False, 4: False, 5: False})

            # 2. T5 hook registration MUST invalidate T5 (both memory & disk!) while T1..T4 HIT!
            try:
                register_t5_guard("cache_test_shift", lambda y, uv, *a: (y + 3.0, uv, {"ok": True}))
                r4 = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine", "guards_enabled": True})
                self.assertEqual(r4.station_cache_hit, {1: True, 2: True, 3: True, 4: True, 5: False})
                self.assertEqual(r4.t5.hooks_run, ("cache_test_shift",))
                self.assertAlmostEqual(float((r4.out_y - r1.out_y).mean()), 3.0, places=4)
            finally:
                clear_t5_guards()

            # 3. Slot-switch invalidation (`band_max` on T3) + slot-handler invalidation (`after` on T5)
            r_bm = pipe.run(
                src,
                2,
                preset="CORE",
                overrides={"motion_source": "exact", "weight_mode": "engine", "guards_enabled": True, "band_max": {"H": 0.5, "M": 1.0, "L": 1.0}},
            )
            self.assertTrue(r_bm.station_cache_hit[1])
            self.assertTrue(r_bm.station_cache_hit[2])
            self.assertFalse(r_bm.station_cache_hit[3], "band_max switch change must invalidate T3!")
            self.assertFalse(r_bm.station_cache_hit[4])
            self.assertFalse(r_bm.station_cache_hit[5])

            src_af = MaterialTdSource(
                bundle,
                shared_inputs={"edge_map": torch.ones((64, 96), dtype=torch.float32)},
                device=CPU,
            )
            with temporary_slot_handler("after", "deband", lambda actx: AfterResult(actx.clean_y + 2.0, actx.clean_uv)):
                r_af1 = pipe.run(src_af, 2, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})
                r_af2 = pipe.run(src_af, 2, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})
                self.assertEqual(r_af2.station_cache_hit, {1: True, 2: True, 3: True, 4: True, 5: True})
            with temporary_slot_handler("after", "deband", lambda actx: AfterResult(actx.clean_y + 9.0, actx.clean_uv)):
                r_af3 = pipe.run(src_af, 2, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})
                self.assertEqual(r_af3.station_cache_hit, {1: True, 2: True, 3: True, 4: True, 5: False})
                self.assertGreater(float((r_af3.out_y - r_af1.out_y).abs().mean()), 5.0)

            # 4. Mutating input pixels with IDENTICAL `source_id` MUST invalidate T2..T5 (even after memory clear!)
            cache.clear_memory()
            bundle.split_frames[2].clean_y = bundle.split_frames[2].clean_y + 2.5
            r5 = pipe.run(src, 2, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine", "guards_enabled": True})
            self.assertTrue(r5.station_cache_hit[1])  # T1 depends only on indices/cuts/queue
            self.assertFalse(r5.station_cache_hit[2], "Mutated clean_y must invalidate T2 disk cache!")
            self.assertFalse(r5.station_cache_hit[3])
            self.assertFalse(r5.station_cache_hit[4])
            self.assertFalse(r5.station_cache_hit[5])

        # 5. Simulated `td/*.py` + shared manifest code edits MUST invalidate cumulative `compute_td_code_hash`
        with tempfile.TemporaryDirectory(prefix="td_code_copy_") as td_tmp:
            os.makedirs(os.path.join(td_tmp, "manifests"), exist_ok=True)
            os.makedirs(os.path.join(td_tmp, "cpp"), exist_ok=True)
            for rel_fn in (
                "__init__.py",
                "contracts_td.py",
                "inputs_td.py",
                "slots_td.py",
                "settings_td.py",
                "settings_td.json",
                os.path.join("manifests", "td_inputs_contract.json"),
                "pipeline_td.py",
                "t1_frames.py",
                "t2_align.py",
                "t3_weights.py",
                "t4_detail.py",
                "t5_guards.py",
                "engine_bridge.py",
                os.path.join("cpp", "td_engine_bridge.cpp"),
            ):
                shutil.copy2(os.path.join(_TD_DIR, rel_fn), os.path.join(td_tmp, rel_fn))
            _, sw_c = reg.resolve_preset("CORE")
            _, sw_pf = reg.resolve_preset("CORE", overrides={"protect_face": True})
            _, sw_eng = reg.resolve_preset("ENGINE")
            h1_before = compute_td_code_hash(1, "td_core", sw_c, td_code_root=td_tmp)
            h2_before = compute_td_code_hash(2, "td_core", sw_c, td_code_root=td_tmp)
            h3_before = compute_td_code_hash(3, "td_core", sw_c, td_code_root=td_tmp)
            h4_before = compute_td_code_hash(4, "td_core", sw_c, td_code_root=td_tmp)
            with open(os.path.join(td_tmp, "t3_weights.py"), "a", encoding="utf-8") as fh:
                fh.write("\n# simulated edit\n")
            self.assertEqual(compute_td_code_hash(2, "td_core", sw_c, td_code_root=td_tmp), h2_before)
            self.assertNotEqual(compute_td_code_hash(3, "td_core", sw_c, td_code_root=td_tmp), h3_before)
            self.assertNotEqual(compute_td_code_hash(4, "td_core", sw_c, td_code_root=td_tmp), h4_before)

            # Verify editing t5_guards.py busts station 5 (and station 3/4 when protect_face=True) without busting station 4 default!
            h4_pre_t5 = compute_td_code_hash(4, "td_core", sw_c, td_code_root=td_tmp)
            h5_pre_t5 = compute_td_code_hash(5, "td_core", sw_c, td_code_root=td_tmp)
            h3_pf_pre_t5 = compute_td_code_hash(3, "td_core", sw_pf, td_code_root=td_tmp)
            with open(os.path.join(td_tmp, "t5_guards.py"), "a", encoding="utf-8") as fh:
                fh.write("\n# simulated t5_guards edit\n")
            self.assertEqual(compute_td_code_hash(4, "td_core", sw_c, td_code_root=td_tmp), h4_pre_t5)
            self.assertNotEqual(compute_td_code_hash(5, "td_core", sw_c, td_code_root=td_tmp), h5_pre_t5)
            self.assertNotEqual(compute_td_code_hash(3, "td_core", sw_pf, td_code_root=td_tmp), h3_pf_pre_t5)

            # Verify editing engine_bridge.py busts vp_td_engine code hash while leaving td_core unchanged!
            h5_core_pre_eb = compute_td_code_hash(5, "td_core", sw_c, td_code_root=td_tmp)
            h1_eng_pre_eb = compute_td_code_hash(1, "vp_td_engine", sw_eng, td_code_root=td_tmp)
            with open(os.path.join(td_tmp, "engine_bridge.py"), "a", encoding="utf-8") as fh:
                fh.write("\n# simulated engine_bridge edit\n")
            self.assertEqual(compute_td_code_hash(5, "td_core", sw_c, td_code_root=td_tmp), h5_core_pre_eb)
            self.assertNotEqual(compute_td_code_hash(1, "vp_td_engine", sw_eng, td_code_root=td_tmp), h1_eng_pre_eb)

            # Verify editing inputs_td.py, slots_td.py, and manifests/td_inputs_contract.json each bust code hash!
            prev_h1 = h1_before
            for shared_rel in ("inputs_td.py", "slots_td.py", os.path.join("manifests", "td_inputs_contract.json")):
                with open(os.path.join(td_tmp, shared_rel), "a", encoding="utf-8") as fh:
                    fh.write("\n" if shared_rel.endswith(".json") else "\n# shared edit\n")
                new_h1 = compute_td_code_hash(1, "td_core", sw_c, td_code_root=td_tmp)
                self.assertNotEqual(new_h1, prev_h1, f"Editing {shared_rel} failed to bust td_code_hash!")
                prev_h1 = new_h1

    # ------------------------------------------------------------------
    # 10. Part 2a: All 5 exact motions + REAL 35mm grain plates (MUST-FIX #6) + 2-codec ffmpeg & keyframes
    # ------------------------------------------------------------------
    def test_10_part2a_exact_motions_real_35mm_grain_plates_and_two_codec_keyframes(self) -> None:
        kinds = ("slow_part_pixel_pan", "turn", "zoom", "two_things_crossing", "bending_cloth")
        expected_regions = {"skin", "hair", "cloth", "lettering", "moving_edge", "plain_wall"}
        for idx, mk in enumerate(kinds):
            seq = generate_exact_motion_sequence(mk, height=96, width=144, n_frames=4, seed=1900 + idx)
            self.assertEqual(set(seq.regions.keys()), expected_regions)
            self.assertTrue(bool(seq.edge_masks[1].any()))
            if mk == "two_things_crossing":
                self.assertEqual(set(torch.unique(seq.thing_labels_half[2]).tolist()), {0, 1, 2})
                self.assertTrue(bool(seq.occluded_masks[1].any()))

        # MUST-FIX #6 GREEN: default spoiling loads REAL local 35mm film grain plates split by build vs fresh!
        seq_g = generate_exact_motion_sequence("slow_part_pixel_pan", height=96, width=144, n_frames=4, seed=1950)
        b_build = spoil_exact_sequence(seq_g, split="build", soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=10.0)
        b_fresh = spoil_exact_sequence(seq_g, split="fresh_held_out", soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=10.0)
        self.assertEqual(b_build.grain_provenance["kind"], "real_35mm_film_plate")
        self.assertEqual(b_fresh.grain_provenance["kind"], "real_35mm_film_plate")
        self.assertNotEqual(b_build.grain_provenance["frames"][0]["source_file"], b_fresh.grain_provenance["frames"][0]["source_file"])
        self.assertTrue(os.path.isfile(b_build.grain_provenance["frames"][0]["source_file"]))
        self.assertTrue(os.path.isfile(b_fresh.grain_provenance["frames"][0]["source_file"]))

        # Grain BEFORE vs AFTER spoiling differs physically: real 4K 35mm emulsion clumps survive sigma=1.25
        # better than synthetic white noise (total RMS drops ~15-20%), while fine high-pass grain drops sharply (>50%)!
        from td.metrics_td import _highpass_fine
        b_before = spoil_exact_sequence(seq_g, split="build", soften_sigma_px=1.25, grain_mode="grain_before_spoil", grain_sigma_10bit=10.0)
        rms_before = float(b_before.split_frames[1].grain_y.std())
        rms_after = float(b_build.split_frames[1].grain_y.std())
        hp_before = float(_highpass_fine(b_before.split_frames[1].grain_y).std())
        hp_after = float(_highpass_fine(b_build.split_frames[1].grain_y).std())
        self.assertGreater(rms_before, 0.5)
        self.assertLess(rms_before, rms_after * 0.92, f"Blurring grain_before_spoil ({rms_before:.2f}) must attenuate total RMS vs grain_after_spoil ({rms_after:.2f})")
        self.assertLess(hp_before, hp_after * 0.50, f"Blurring grain_before_spoil fine HP ({hp_before:.2f}) must drop >50% vs grain_after_spoil ({hp_after:.2f})")

        # Real local ffmpeg 2-codec (libx264 + libx265) x 2 bitrate tiers + explicit keyframe positions check
        self.assertTrue(os.path.isfile(DEFAULT_FFMPEG_EXE))
        seq_ff = generate_exact_motion_sequence("slow_part_pixel_pan", height=160, width=240, n_frames=6, seed=1960)
        b_ref = spoil_exact_sequence(seq_ff, soften_sigma_px=1.0, grain_mode="clean_only")
        for codec in ("libx264", "libx265"):
            dec_kf, kfs = encode_decode_yuv420p10_ffmpeg(
                seq_ff.orig_frames, codec=codec, bitrate_4k_kbps=15000, gop=3, return_keyframe_indices=True
            )
            self.assertEqual(len(dec_kf), 6)
            self.assertEqual(kfs, [0, 3], f"{codec} expected keyframes at [0, 3] for gop=3, got {kfs}")

            b_ord = spoil_exact_sequence(seq_ff, soften_sigma_px=1.0, codec=codec, bitrate_tier="ordinary", gop=3, grain_mode="clean_only")
            b_poor = spoil_exact_sequence(seq_ff, soften_sigma_px=1.0, codec=codec, bitrate_tier="poor", gop=3, grain_mode="clean_only")
            self.assertEqual(b_ord.notes["bitrate_4k_kbps"], 15000)
            self.assertEqual(b_poor.notes["bitrate_4k_kbps"], 3500)
            err_ord = float((b_ord.split_frames[2].clean_y - b_ref.split_frames[2].clean_y).abs().mean())
            err_poor = float((b_poor.split_frames[2].clean_y - b_ref.split_frames[2].clean_y).abs().mean())
            self.assertGreater(err_ord, 0.01)
            self.assertGreater(err_poor, err_ord)

    # ------------------------------------------------------------------
    # 11. Part 2b & 2c: MUST-FIX #8 zero film/clip/dj-base leakage + MUST-FIX #7 real readers & .nvf parity
    # ------------------------------------------------------------------
    def test_11_part2b_2c_strict_disjointness_real_readers_and_nvf_parity(self) -> None:
        manifest = load_td_material_manifest()
        summary = validate_build_fresh_disjoint(manifest)
        self.assertTrue(summary["dj_base_cross_checked"])
        self.assertEqual(len(summary["part_2a"]["build"]), 5)
        self.assertEqual(len(summary["part_2a"]["fresh_held_out"]), 5)
        self.assertEqual(len(summary["part_2b_places"]["build"]), 6)
        self.assertEqual(len(summary["part_2b_places"]["fresh_held_out"]), 6)

        # Negative controls (MUST-FIX #8 GREEN): injecting a clip or source_film leak MUST raise AssertionError!
        bad_m_race = copy.deepcopy(manifest)
        bad_m_race["part_2b_real_motion"]["races"]["fresh_held_out"][0]["clip"] = "Jockey"
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_m_race)

        bad_m_film = copy.deepcopy(manifest)
        bad_m_film["part_2b_real_motion"]["ordinary_film_places"]["fresh_held_out"][0]["source_film"] = "meridian"
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_m_film)

        # Cross-section path leak and non-existent explicit dj-base path must fail loudly!
        bad_m_path = copy.deepcopy(manifest)
        bad_m_path["part_2c_really_soft_films"]["fresh_held_out"][0]["path"] = manifest["real_grain_plates"]["build"]["path"]
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_m_path)
        with self.assertRaises(FileNotFoundError):
            validate_build_fresh_disjoint(manifest, dj_base_test_sets_path=r"C:\nonexistent_dj_base_test_sets_999.json")

        # Verify 100% local file existence across Part 2b, Part 2c (>=500KB multi-frame), and real grain plates
        for sp in ("build", "fresh_held_out"):
            self.assertTrue(os.path.isfile(manifest["real_grain_plates"][sp]["path"]))
            for r in manifest["part_2b_real_motion"]["races"][sp]:
                self.assertTrue(os.path.isfile(r["path"]), f"Missing 2b race: {r['path']}")
                if r.get("nvf_path"):
                    self.assertTrue(os.path.isfile(r["nvf_path"]), f"Missing 2b nvf: {r['nvf_path']}")
            for pl in manifest["part_2b_real_motion"]["ordinary_film_places"][sp]:
                self.assertTrue(os.path.isfile(pl["path"]), f"Missing 2b place: {pl['path']}")

        soft_scan = scan_local_soft_candidates(manifest)
        for sp in ("build", "fresh_held_out"):
            self.assertGreaterEqual(len(soft_scan[sp]), 6)
            for entry in soft_scan[sp]:
                self.assertTrue(entry["exists"], f"Missing 2c soft clip: {entry['path']}")
                self.assertGreaterEqual(entry["size_bytes"], 500_000)

        # MUST-FIX #7 GREEN: verify read_nvf_motion_pair matches soft/n/data.py:nvof bit-exact (V_half = V_4k / 2)!
        jockey_entry = manifest["part_2b_real_motion"]["races"]["build"][0]
        nvf_p = jockey_entry["nvf_path"]
        fwd_h, bwd_h = read_nvf_motion_pair(nvf_p, pair_k=0, lo=-1, device=CPU)
        with open(nvf_p, "rb") as fh:
            fh.read(4)
            _N, _w, _h, _g, cw, ch = struct.unpack("<6i", fh.read(24))
            fh.seek(28 + (0 - (-1)) * 18 * cw * ch)
            v_data_py_4k = np.fromfile(fh, np.float32, 4 * cw * ch).reshape(4, ch, cw) * 4.0
        self.assertTrue(np.array_equal(fwd_h.numpy(), v_data_py_4k[:2] * 0.5))
        self.assertTrue(np.array_equal(bwd_h.numpy(), v_data_py_4k[2:] * 0.5))

        # Verify raw 10-bit .yuv reader (Jockey), 8-bit .y4m reader (crowd_run), and 8-bit .yuv reader (B21)
        y_j, uv_j = read_yuv420_frame(jockey_entry["path"], 247, 3840, 2160, bits=10, crop=(1184, 224, 128, 96))
        self.assertEqual(tuple(y_j.shape), (96, 128))
        self.assertEqual(tuple(uv_j.shape), (2, 48, 64))
        self.assertTrue(bool(torch.isfinite(y_j).all()))

        cr_entry = [r for r in manifest["part_2b_real_motion"]["races"]["build"] if r["id"] == "crowd_run_203"][0]
        y_c, uv_c = read_y4m_frame(cr_entry["path"], 203, crop=(784, 0, 128, 96))
        self.assertEqual(tuple(y_c.shape), (96, 128))
        self.assertEqual(tuple(uv_c.shape), (2, 48, 64))

        b21_entry = [p for p in manifest["part_2b_real_motion"]["ordinary_film_places"]["build"] if p["id"] == "B21"][0]
        y_b, uv_b = read_yuv420_frame(b21_entry["path"], 0, 1920, 1080, bits=8, crop=(0, 0, 128, 96))
        self.assertEqual(tuple(y_b.shape), (96, 128))

        # RealClipTdSource smoke with REAL .nvf raw_nvidia + loud failure on missing 'ours' AND missing '.nvf'!
        rc_bundle = build_part2b_spoiled_bundle(jockey_entry, split="build", max_frames=4, crop=(1184, 224, 128, 96))
        rc_src = RealClipTdSource(rc_bundle, device=CPU)
        out_nv = TdPipeline(device=CPU).run(rc_src, rc_bundle.frame_indices[2], preset="CORE", overrides={"motion_source": "raw_nvidia", "neighbour_n": 2})
        self.assertEqual(out_nv.diagnostics["motion_source_actual"], "raw_nvidia_nvf")
        with self.assertRaises(MissingSharedProductError):
            TdPipeline(device=CPU).run(rc_src, rc_bundle.frame_indices[2], preset="CORE", overrides={"motion_source": "ours", "neighbour_n": 2})

        # Unaligned NVOF crop must warn visibly (never silently misalign!)
        import warnings
        with warnings.catch_warnings(record=True) as wrec:
            warnings.simplefilter("always")
            _ = read_nvf_motion_pair(nvf_p, pair_k=0, lo=-1, device=CPU, crop=(1186, 224, 128, 96))
            self.assertTrue(any("not aligned to NVOF grid" in str(w.message) for w in wrec))

        # RealClipTdSource without .nvf MUST fail loudly with MissingSharedProductError for raw_nvidia!
        rc_no_nvf = copy.deepcopy(rc_bundle)
        rc_no_nvf.nvf_path = None
        with self.assertRaises(MissingSharedProductError):
            TdPipeline(device=CPU).run(
                RealClipTdSource(rc_no_nvf, device=CPU),
                rc_no_nvf.frame_indices[2],
                preset="CORE",
                overrides={"motion_source": "raw_nvidia", "neighbour_n": 2},
            )

    # ------------------------------------------------------------------
    # 12. Part 3 metrics: MUST-FIX #5 denoiser/blur neg-controls, non-tautological colour apart, full sheet checks
    # ------------------------------------------------------------------
    def test_12_part3_metrics_denoiser_neg_control_colour_apart_and_contact_sheet(self) -> None:
        seq = generate_exact_motion_sequence("two_things_crossing", height=128, width=192, n_frames=5, seed=2100)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.5, grain_mode="grain_after_spoil", grain_sigma_10bit=12.0)
        orig_y, orig_uv = seq.orig_frames[2]
        sp_y, sp_uv = bundle.split_frames[2].film_y, bundle.split_frames[2].film_uv
        sp_clean_y = bundle.split_frames[2].clean_y
        own_grain_y = bundle.split_frames[2].grain_y

        # Real detail recovery candidate: restores 60% of clean detail + keeps exact present grain
        true_clean_y = (sp_clean_y + 0.6 * (orig_y - sp_clean_y)).clamp(0.0, 1023.0)
        true_cand_y = (true_clean_y + own_grain_y).clamp(0.0, 1023.0)

        # Plain sharpening matched to exact same HF RMS strength
        plain_y, alpha = plain_sharpen_matched_strength(sp_y, true_cand_y)
        self.assertGreater(alpha, 0.05)

        # Score cleanly with `own_grain_y` & `spoiled_clean_y` (MUST-FIX #5)
        m_real = measure_real_vs_invented_detail(true_cand_y, sp_y, orig_y, own_grain_y=own_grain_y, spoiled_clean_y=sp_clean_y)
        m_plain = measure_real_vs_invented_detail(plain_y, sp_y, orig_y, own_grain_y=own_grain_y, spoiled_clean_y=sp_clean_y)

        self.assertAlmostEqual(m_real["real_share_of_added"] + m_real["invented_share_of_added"], 1.0, places=4)
        self.assertAlmostEqual(m_plain["real_share_of_added"] + m_plain["invented_share_of_added"], 1.0, places=4)
        self.assertGreater(m_real["real_share_of_added"], 0.85)
        self.assertGreater(m_plain["invented_share_of_added"], 0.40)
        self.assertGreater(m_real["real_recovered_share"], m_plain["real_recovered_share"])

        # MUST-FIX #5 GREEN NEGATIVE CONTROL 1: pure grain-stripping denoiser (`cand = sp_clean_y`)
        # MUST NOT score as real detail recovery!
        m_denoise = measure_real_vs_invented_detail(sp_clean_y, sp_y, orig_y, own_grain_y=own_grain_y, spoiled_clean_y=sp_clean_y)
        self.assertLess(m_denoise["real_recovered_share"], 1e-4, f"Denoiser falsely scored as real detail: {m_denoise}")
        gr_denoise = measure_grain_kept(sp_clean_y, sp_clean_y, own_grain_y)
        self.assertAlmostEqual(gr_denoise["grain_proj_pct"], 0.0, places=3)

        # MUST-FIX #5 GREEN NEGATIVE CONTROL 2: Gaussian blur of grainy spoiled frame MUST NOT score as real detail!
        k = torch.tensor([0.25, 0.5, 0.25], dtype=torch.float32)
        xb = torch.nn.functional.conv2d(torch.nn.functional.pad(sp_y[None, None], (1, 1, 0, 0), mode="replicate"), k[None, None, None, :])
        blurred_y = torch.nn.functional.conv2d(torch.nn.functional.pad(xb, (0, 0, 1, 1), mode="replicate"), k[None, None, :, None])[0, 0]
        m_blur = measure_real_vs_invented_detail(blurred_y, sp_y, orig_y, own_grain_y=own_grain_y, spoiled_clean_y=sp_clean_y)
        self.assertLess(m_blur["real_recovered_share"], 0.03, f"Blurrer falsely scored as real detail: {m_blur}")

        # Colour apart negative control (NON-tautological: compare actual candidate `true_clean_y` luma improvement vs corrupted UV!)
        bad_uv = orig_uv.clone()
        bad_uv[0] = (bad_uv[0] + 25.0).clamp(0.0, 1023.0)
        bad_uv[1] = (bad_uv[1] - 18.0).clamp(0.0, 1023.0)
        cand_luma_mae = float((true_clean_y - orig_y).abs().mean())
        sp_luma_mae = float((sp_clean_y - orig_y).abs().mean())
        self.assertLess(cand_luma_mae, sp_luma_mae)  # luma genuinely improved!
        col = measure_colour_apart(bad_uv, sp_uv, orig_uv)
        self.assertGreater(col["U"]["mae"], 20.0)
        self.assertGreater(col["V"]["mae"], 15.0)
        self.assertGreater(col["U"]["mean_bias"], 20.0)
        self.assertLess(col["V"]["mean_bias"], -15.0)

        # Edge & occlusion harm negative control
        occ_m = seq.occluded_masks[2]
        edge_m = seq.edge_masks[2]
        corrupt_occ_y = sp_clean_y.clone()
        corrupt_occ_y[occ_m] = (corrupt_occ_y[occ_m] + 120.0).clamp(0.0, 1023.0)
        harm = measure_edge_and_occlusion_harm(corrupt_occ_y, sp_clean_y, orig_y, edge_m, occ_m)
        self.assertGreater(harm["covered_occluded"]["harm_delta_mae"], 40.0)
        self.assertAlmostEqual(harm["interior_unobstructed"]["harm_delta_mae"], 0.0, places=5)

        # Contact sheet rendering check (Should-Fix #6: FULL wrapped WORST rule + square >=2x worst tiles!)
        with tempfile.TemporaryDirectory(prefix="td_sheet_") as sdir:
            sheet_path = os.path.join(sdir, "contact_sheet.png")
            meta = build_td_contact_sheet(
                spoiled_yu=(sp_y, sp_uv),
                off_yu=(sp_y, sp_uv),
                core_yu=(true_cand_y, sp_uv),
                plain_sharp_yu=(plain_y, sp_uv),
                orig_yu=(orig_y, orig_uv),
                regions=seq.regions,
                out_path=sheet_path,
                title="UNIT TEST CONTACT SHEET",
                sharp_alpha=alpha,
                cand_label="ENGINE (custom)",
            )
            self.assertTrue(os.path.isfile(sheet_path))
            im = cv2.imread(sheet_path)
            self.assertIsNotNone(im)
            self.assertLessEqual(im.shape[1], TD_SHEET_MAX_W)
            self.assertEqual(len(meta["columns"]), 5)
            self.assertEqual(meta["columns"][2], "ENGINE (custom)")
            self.assertEqual(len(meta["rows"]), 8)
            self.assertEqual(" ".join(meta["worst_rule_lines"]), WORST_PLACE_RULE_TEXT)
            self.assertEqual(len(meta["worst_tile_zoom_factors"]), 2)
            self.assertTrue(all(z >= 2.0 for z in meta["worst_tile_zoom_factors"]))

    # ------------------------------------------------------------------
    # 13. Change #13: 10-shown-picture film+drawn row (in COLOR!) & pulsing/ghosting negative controls
    # ------------------------------------------------------------------
    def test_13_change13_ten_shown_pictures_color_and_pulse_ghosting_negative_controls(self) -> None:
        H4, W4 = 128, 192
        yy, xx = torch.meshgrid(torch.arange(H4, dtype=torch.float32), torch.arange(W4, dtype=torch.float32), indexing="ij")
        dx_s, dy_s = 0.5, 0.25
        crop_box = (32, 32, 48, 48)

        def _analytic_scene(s_idx: int) -> Tuple[torch.Tensor, torch.Tensor]:
            sx = xx - dx_s * float(s_idx)
            sy = yy - dy_s * float(s_idx)
            tex = (
                500.0
                + 95.0 * torch.sin(2.0 * math.pi * sx / 5.5) * torch.cos(2.0 * math.pi * sy / 5.5)
                + 65.0 * torch.sin(2.0 * math.pi * (sx + 0.6 * sy) / 4.5)
                + 40.0 * torch.cos(2.0 * math.pi * (0.4 * sx - sy) / 7.0)
            ).clamp(64.0, 940.0)
            # Vivid non-neutral chroma so Should-Fix #7 color rendering is measurably verified
            u_h = torch.full((H4 // 2, W4 // 2), 380.0, dtype=torch.float32)
            v_h = torch.full((H4 // 2, W4 // 2), 680.0, dtype=torch.float32)
            return tex, torch.stack([u_h, v_h], dim=0)

        def _soften(p: torch.Tensor, sigma: float) -> torch.Tensor:
            r = max(1, int(math.ceil(3.0 * sigma)))
            c = torch.arange(-r, r + 1, dtype=torch.float32)
            k = torch.exp(-0.5 * (c / sigma) ** 2)
            k = k / k.sum()
            x = p[None, None]
            x = torch.nn.functional.conv2d(torch.nn.functional.pad(x, (r, r, 0, 0), mode="replicate"), k[None, None, None, :])
            x = torch.nn.functional.conv2d(torch.nn.functional.pad(x, (0, 0, r, r), mode="replicate"), k[None, None, :, None])
            return x[0, 0]

        analytic_frames = [_analytic_scene(s) for s in range(10)]
        steady_row, pulsing_row, ghost_row = [], [], []
        for s in range(10):
            is_film = (s % 2) == 0
            moment = 0.0 if is_film else 0.5
            off_xy = (dx_s * s, dy_s * s)
            y_s, uv_s = analytic_frames[s]
            steady_row.append(ShownPictureSample(s, y_s, uv_s, is_film, s // 2, moment, off_xy))
            pulsing_row.append(ShownPictureSample(s, y_s if is_film else _soften(y_s, 1.25), uv_s, is_film, s // 2, moment, off_xy))
            ghost_row.append(ShownPictureSample(s, y_s if is_film else analytic_frames[0][0], uv_s, is_film, s // 2, moment, off_xy))

        st_steady = measure_shown_row_steadiness(steady_row, crop_box)
        st_pulse = measure_shown_row_steadiness(pulsing_row, crop_box)
        st_ghost = measure_shown_row_steadiness(ghost_row, crop_box)

        self.assertLess(st_steady["sharpness_pulse_pct"], 2.0)
        self.assertLess(st_steady["alternating_hf_jump_pct"], 2.0)
        self.assertGreater(st_steady["min_detail_corr"], 0.95)
        self.assertGreater(st_pulse["sharpness_pulse_pct"], 25.0)
        self.assertGreater(st_pulse["alternating_hf_jump_pct"], 25.0)
        self.assertLess(st_ghost["min_detail_corr"], 0.55)
        self.assertGreater(st_ghost["detail_drift_rms"], st_steady["detail_drift_rms"] * 3.0)

        with tempfile.TemporaryDirectory(prefix="td_row10_") as rdir:
            row_png = os.path.join(rdir, "shown_row10.png")
            rmeta = build_ten_frame_row_sheet(
                [("steady (film+drawn)", steady_row), ("pulsing neg-ctrl", pulsing_row), ("ghosting neg-ctrl", ghost_row)],
                crop_box=crop_box,
                out_path=row_png,
                title="CHANGE #13 — 10 SHOWN PICTURES (COLOR, FILM + DRAWN INTERLEAVED)",
            )
            self.assertTrue(rmeta["rendered_color"])
            im = cv2.imread(row_png)
            self.assertIsNotNone(im)
            self.assertLessEqual(im.shape[1], TD_SHEET_MAX_W)
            # Confirm genuine color (B != R) inside tile image area (Should-Fix #7!)
            tile_area = im[90:180, 20:160, :]
            self.assertGreater(float(np.abs(tile_area[:, :, 2].astype(np.float32) - tile_area[:, :, 0].astype(np.float32)).mean()), 15.0)

    # ------------------------------------------------------------------
    # 14. End-to-end runner smoke: OFF, CORE, ENGINE, codec, AND Part 2b real `.nvf` runner
    # ------------------------------------------------------------------
    def test_14_runner_end_to_end_part2a_off_core_engine_codec_and_part2b_real(self) -> None:
        with tempfile.TemporaryDirectory(prefix="td_run_smoke_") as tmp_dir:
            out_dir = os.path.join(tmp_dir, "results")
            cache_dir = os.path.join(tmp_dir, "cache")

            # Part 2a: OFF + CORE_exact + CORE_exact_mean_4 + CORE_standin_ours + ENGINE with real libx264 codec on 2 scenes
            res_a = run_part_a_evaluation(
                configs=[
                    ("OFF", "OFF", {}),
                    ("CORE_exact", "CORE", {"motion_source": "exact", "neighbour_n": 2}),
                    ("CORE_exact_mean_4", "CORE", {"motion_source": "exact", "neighbour_n": 4, "weight_mode": "mean"}),
                    ("CORE_standin_ours", "CORE", {"motion_source": "ours", "neighbour_n": 2}),
                    ("ENGINE_exact", "ENGINE", {"motion_source": "exact", "neighbour_n": 2}),
                ],
                split="build",
                scene_ids=["exact_pan_build", "exact_crossing_build"],
                height=96,
                width=144,
                n_frames=6,
                codec="libx264",
                bitrate_tier="ordinary",
                grain_mode="grain_after_spoil",
                allow_standin_motion=True,
                device=CPU,
                out_dir=out_dir,
                run_tag="cpu_smoke_2a",
                use_cache=True,
                make_sheets=True,
                cache_dir=cache_dir,
            )
            self.assertEqual(len(res_a["rows"]), 10)
            for k in ("json", "csv", "md"):
                self.assertTrue(os.path.isfile(res_a["report_paths"][k]))
            # Verify honest actual motion source labeling in rows (MUST-FIX #3)
            standin_rows = [r for r in res_a["rows"] if r["label"] == "CORE_standin_ours"]
            self.assertEqual(len(standin_rows), 2)
            for sr in standin_rows:
                self.assertEqual(sr["motion_source_actual"], "standin_opencv_dis")
            for row in res_a["rows"]:
                self.assertGreaterEqual(row["grain_proj_pct"], 90.0)
                self.assertTrue(math.isfinite(row["real_recovered_share"]))
            # Entry #23 untouched chroma & positive recovery on exact_pan_build vs OFF negative control
            pan_by_lbl = {r["label"]: r for r in res_a["rows"] if r["scene_id"] == "exact_pan_build"}
            self.assertEqual(pan_by_lbl["OFF"]["real_recovered_share"], 0.0)
            self.assertEqual(pan_by_lbl["OFF"]["real_rec_L"], 0.0)
            self.assertGreater(pan_by_lbl["CORE_exact"]["real_recovered_share"], 0.0)
            self.assertGreater(pan_by_lbl["CORE_exact"]["real_share_of_added"], 0.50)
            self.assertGreater(pan_by_lbl["CORE_exact_mean_4"]["real_recovered_share"], 0.02)
            self.assertGreater(pan_by_lbl["CORE_exact_mean_4"]["real_rec_L"], 0.15)
            self.assertGreater(pan_by_lbl["CORE_exact_mean_4"]["real_share_of_added"], 0.50)
            for core_lbl in ("CORE_exact", "CORE_exact_mean_4", "ENGINE_exact"):
                self.assertAlmostEqual(
                    pan_by_lbl[core_lbl]["chroma_U_mae"], pan_by_lbl["OFF"]["chroma_U_mae"], places=6
                )
                self.assertAlmostEqual(
                    pan_by_lbl[core_lbl]["chroma_V_mae"], pan_by_lbl["OFF"]["chroma_V_mae"], places=6
                )

            # Part 2b (MUST-FIX #7): real cropped Jockey_247 race clip with REAL .nvf raw_nvidia vectors!
            res_b = run_part_b_evaluation(
                configs=[
                    ("OFF", "OFF", {}),
                    ("CORE_nvf", "CORE", {"motion_source": "raw_nvidia", "neighbour_n": 2}),
                ],
                split="build",
                group="races",
                clip_ids=["Jockey_247"],
                max_frames=4,
                crop_override=(1184, 224, 128, 96),
                codec=None,
                grain_mode="grain_after_spoil",
                device=CPU,
                out_dir=out_dir,
                run_tag="cpu_smoke_2b",
                use_cache=True,
                make_sheets=True,
                cache_dir=cache_dir,
            )
            self.assertEqual(len(res_b["rows"]), 2)
            nv_row = [r for r in res_b["rows"] if r["label"] == "CORE_nvf"][0]
            self.assertEqual(nv_row["part"], "2b_races")
            self.assertEqual(nv_row["motion_source_actual"], "raw_nvidia_nvf")
            self.assertGreaterEqual(nv_row["grain_proj_pct"], 90.0)
            for k in ("json", "csv", "md"):
                self.assertTrue(os.path.isfile(res_b["report_paths"][k]))

    # ------------------------------------------------------------------
    # 15. Entry #20, #21, #37, #38: All 8 slots default OFF = 0.0 ULP, empty ON = EmptySlotError, band_max [0,1]
    # ------------------------------------------------------------------
    def test_15_entry20_all_six_slots_off_zero_ulp_empty_slot_error_and_band_max(self) -> None:
        reg = load_td_registry()
        self.assertEqual(
            SLOT_ORDER,
            ("chooser", "carry", "band_max", "motion_dial", "protect", "chroma", "pulse", "after"),
        )
        self.assertEqual(reg.slot_order, SLOT_ORDER)

        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=96, width=144, n_frames=6, seed=2200)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=9.0)
        src = MaterialTdSource(bundle, device=CPU)
        pipe = TdPipeline(registry=reg, device=CPU)

        # Baseline CORE (all 8 slots default OFF) vs explicit off switches == 0.0 ULP bit-for-bit
        base_out = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "engine"})
        off_slots_out = pipe.run(
            src,
            3,
            preset="CORE",
            overrides={
                "motion_source": "exact",
                "weight_mode": "engine",
                "chooser": "nearest",
                "carry": "none",
                "band_max": {"H": 1.0, "M": 1.0, "L": 1.0},
                "motion_dial": "none",
                "protect_face": False,
                "protect_darkness": False,
                "protect_focus": False,
                "protect_flat": False,
                "protect_edge": False,
                "chroma": "none",
                "pulse": "none",
                "after": "none",
            },
        )
        self.assertTrue(torch.equal(base_out.out_y, off_slots_out.out_y))
        self.assertTrue(torch.equal(base_out.out_uv, off_slots_out.out_uv))
        self.assertTrue(torch.equal(base_out.clean_out_y, off_slots_out.clean_out_y))
        self.assertTrue(torch.equal(base_out.t3.weights_band, off_slots_out.t3.weights_band))
        self.assertEqual(set(base_out.slot_time_ms.keys()), set(SLOT_ORDER))
        for sk in SLOT_ORDER:
            self.assertGreaterEqual(float(base_out.slot_time_ms[sk]), 0.0)

        # EVERY empty slot switched ON without a registered handler MUST raise EmptySlotError (zero silent passes!)
        empty_slot_cases = [
            ("chooser", "engine", {"chooser": "engine"}),
            ("chooser", "best", {"chooser": "best"}),
            ("carry", "picture", {"carry": "picture"}),
            ("carry", "address", {"carry": "address"}),
            ("motion_dial", "certainty", {"motion_dial": "certainty"}),
            ("motion_dial", "object_speed", {"motion_dial": "object_speed"}),
            ("motion_dial", "certainty", {"motion_dial": "certainty+object_speed"}),
            ("motion_dial", "engine_speed", {"motion_dial": "engine_speed"}),
            ("protect", "protect_face", {"protect_face": True}),
            ("protect", "protect_darkness", {"protect_darkness": True}),
            ("protect", "protect_focus", {"protect_focus": True}),
            ("protect", "protect_flat", {"protect_flat": True}),
            ("protect", "protect_edge", {"protect_edge": True}),
            ("chroma", "with_luma", {"chroma": "with_luma"}),
            ("chroma", "own", {"chroma": "own"}),
            ("chroma", "keyframe", {"chroma": "keyframe"}),
            ("pulse", "product", {"pulse": "product"}),
            ("pulse", "product_after_deband", {"pulse": "product_after_deband"}),
            ("after", "deband", {"after": "deband"}),
        ]
        for exp_slot, exp_val, ov in empty_slot_cases:
            with self.assertRaises(EmptySlotError) as ctx:
                pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", **ov})
            self.assertEqual(ctx.exception.slot, exp_slot)
            self.assertEqual(ctx.exception.value, exp_val)
            self.assertIn(exp_slot, str(ctx.exception))
            self.assertIn(exp_val, str(ctx.exception))

        # Filled slot `band_max`: 0/0/0 == 0.0 ULP identical to OFF on BOTH Y and UV!
        off_out = pipe.run(src, 3, preset="OFF")
        bm_zero = pipe.run(
            src,
            3,
            preset="CORE",
            overrides={"motion_source": "exact", "band_max": {"H": 0.0, "M": 0.0, "L": 0.0}},
        )
        self.assertTrue(torch.equal(bm_zero.out_y, off_out.out_y), "band_max=0/0/0 must match OFF at 0.0 ULP (Y)")
        self.assertTrue(torch.equal(bm_zero.out_uv, off_out.out_uv), "band_max=0/0/0 must match OFF at 0.0 ULP (UV)")
        self.assertEqual(float(bm_zero.t3.weights_band.abs().max()), 0.0)

        # Intermediate band_max (H=0.5, M=1.0, L=1.0): attenuates ONLY H leaving M, L, and chroma 0.0 ULP unchanged!
        bm_half_h = pipe.run(
            src,
            3,
            preset="CORE",
            overrides={"motion_source": "exact", "band_max": {"H": 0.5, "M": 1.0, "L": 1.0}},
        )
        self.assertTrue(torch.equal(bm_half_h.t3.weights_band[0], base_out.t3.weights_band[0]), "L band must be 0.0 ULP unchanged")
        self.assertTrue(torch.equal(bm_half_h.t3.weights_band[1], base_out.t3.weights_band[1]), "M band must be 0.0 ULP unchanged")
        self.assertTrue(torch.equal(bm_half_h.t3.chroma_weights, base_out.t3.chroma_weights), "Chroma must be 0.0 ULP unchanged")
        self.assertGreater(float(base_out.t3.weights_band[2].abs().max()), 1e-4, "Negative control: H band weights must be non-zero")
        self.assertAlmostEqual(
            float((bm_half_h.t3.weights_band[2] - 0.5 * base_out.t3.weights_band[2]).abs().max()),
            0.0,
            places=6,
        )
        # Clean H delta halved while M and L deltas stay bit-exact!
        self.assertTrue(torch.equal(bm_half_h.t4.detail_delta_bands_y[0], base_out.t4.detail_delta_bands_y[0]))
        self.assertTrue(torch.equal(bm_half_h.t4.detail_delta_bands_y[1], base_out.t4.detail_delta_bands_y[1]))
        self.assertAlmostEqual(
            float((bm_half_h.t4.detail_delta_bands_y[2] - 0.5 * base_out.t4.detail_delta_bands_y[2]).abs().max()),
            0.0,
            places=5,
        )

        # Multi-band band_max (H=0.3, M=0.6, L=0.8): attenuates each band independently by its exact factor!
        bm_multi = pipe.run(
            src,
            3,
            preset="CORE",
            overrides={"motion_source": "exact", "band_max": {"H": 0.3, "M": 0.6, "L": 0.8}},
        )
        for b_idx, b_name, factor in ((0, "L", 0.8), (1, "M", 0.6), (2, "H", 0.3)):
            self.assertGreater(
                float(base_out.t3.weights_band[b_idx].abs().max()),
                1e-4,
                f"Negative control: baseline weights for band {b_name} must be non-zero",
            )
            self.assertAlmostEqual(
                float((bm_multi.t3.weights_band[b_idx] - factor * base_out.t3.weights_band[b_idx]).abs().max()),
                0.0,
                places=6,
                msg=f"band_max {b_name}={factor} failed exact T3 weight attenuation",
            )
            self.assertAlmostEqual(
                float((bm_multi.t4.detail_delta_bands_y[b_idx] - factor * base_out.t4.detail_delta_bands_y[b_idx]).abs().max()),
                0.0,
                places=4,
                msg=f"band_max {b_name}={factor} failed exact T4 delta attenuation",
            )
        self.assertAlmostEqual(
            float((bm_multi.t3.chroma_weights - 0.8 * base_out.t3.chroma_weights).abs().max()),
            0.0,
            places=6,
            msg="Chroma weights must follow L-band band_max factor 0.8",
        )

        # Out-of-range, NaN, Inf, bool, wrong-key band_max MUST raise ValueError loudly!
        for bad_bm in (
            {"H": -0.01, "M": 1.0, "L": 1.0},
            {"H": 1.01, "M": 1.0, "L": 1.0},
            {"H": float("nan"), "M": 1.0, "L": 1.0},
            {"H": float("inf"), "M": 1.0, "L": 1.0},
            {"H": True, "M": 1.0, "L": 1.0},
            {"H": 0.5, "M": 0.5},
            "0.5/1.5/1.0",
        ):
            with self.assertRaises(ValueError):
                reg.validate_switches({"band_max": bad_bm})

    # ------------------------------------------------------------------
    # 16. Entry #20 & #21: Temporary slot stubs (protect min, motion_dial certainty+object_speed min,
    #     carry cut-reset, after pre-grain placement, single-slot ablation, clean unregistration)
    # ------------------------------------------------------------------
    def test_16_entry20_entry21_slot_stubs_protect_min_motion_dial_combo_carry_cut_after_pre_grain_and_ablation(self) -> None:
        reg = load_td_registry()
        seq = generate_exact_motion_sequence("two_things_crossing", height=96, width=144, n_frames=8, seed=2300)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.25, grain_mode="grain_after_spoil", grain_sigma_10bit=12.0)

        H4, W4 = 96, 144
        face_mask = torch.zeros((H4 // 16, W4 // 16), dtype=torch.float32)
        face_mask[:, : (W4 // 32)] = 1.0
        edge_map = torch.ones((H4, W4), dtype=torch.float32)
        cam_mot = {"dx": 0.4, "dy": 0.0}
        obj_spd = {1: 3.1, 2: 3.4}
        src = MaterialTdSource(
            bundle,
            cuts=(5,),
            shared_inputs={
                "face_mask": face_mask,
                "brightness_change": {"gain": 1.0, "offset": 0.0, "valid": True},
                "edge_map": edge_map,
                "camera_motion": cam_mot,
                "object_speed_rel_cam": obj_spd,
            },
            device=CPU,
        )
        pipe = TdPipeline(registry=reg, device=CPU)

        # A. `protect` strict elementwise min combination (NEVER product!)
        cap_face = torch.ones((3, H4, W4), dtype=torch.float32)
        cap_face[0, :, : W4 // 2] = 0.9
        cap_face[1, :, : W4 // 2] = 0.4
        cap_face[2, :, : W4 // 2] = 0.2
        cap_dark = torch.ones((3, H4, W4), dtype=torch.float32)
        cap_dark[0] = 0.3
        cap_dark[1] = 0.8
        cap_dark[2] = 0.5

        t_face = torch.full((H4, W4), 0.7, dtype=torch.float32)
        t_dark = torch.full((H4, W4), 0.4, dtype=torch.float32)
        expected_min_cap = torch.minimum(cap_face, cap_dark)
        product_cap = cap_face * cap_dark
        self.assertGreater(float((expected_min_cap - product_cap).abs().max()), 0.1, "Negative control: min != product")

        with temporary_slot_handler(
            "protect", "protect_face",
            lambda ctx: BandLimitMap(cap=cap_face, match_tighten=t_face, h_mode="one", source_name="protect_face"),
        ), temporary_slot_handler(
            "protect", "protect_darkness",
            lambda ctx: BandLimitMap(cap=cap_dark, match_tighten=t_dark, h_mode="blend", source_name="protect_darkness"),
        ):
            out_prot = pipe.run(
                src,
                3,
                preset="CORE",
                overrides={"motion_source": "exact", "protect_face": True, "protect_darkness": True},
            )
            self.assertEqual(out_prot.t5.combined_limit_summary["combine_rule"], "elementwise_min")
            self.assertEqual(out_prot.t5.combined_limit_summary["h_mode"], "one")  # min("one", "blend")
            self.assertAlmostEqual(float(out_prot.t5.combined_limit_summary["mean_match_tighten"]), 0.4, places=5)

        # [B4 / P1-1] Real-seam T3 DonorEvidence parity: combined two-handler output must match a single-handler
        # reference carrying (expected_min_cap, min(t_face, t_dark), h_mode="one") and differ cleanly from product!
        with temporary_slot_handler(
            "protect", "protect_face",
            lambda ctx: BandLimitMap(
                cap=expected_min_cap,
                match_tighten=torch.minimum(t_face, t_dark),
                h_mode="one",
                source_name="ref_min",
            ),
        ):
            out_ref_min = pipe.run(
                src, 3, preset="CORE", overrides={"motion_source": "exact", "protect_face": True}
            )
        with temporary_slot_handler(
            "protect", "protect_face",
            lambda ctx: BandLimitMap(
                cap=product_cap,
                match_tighten=torch.minimum(t_face, t_dark),
                h_mode="one",
                source_name="ref_prod",
            ),
        ):
            out_ref_prod = pipe.run(
                src, 3, preset="CORE", overrides={"motion_source": "exact", "protect_face": True}
            )
        self.assertLessEqual(float((out_prot.clean_out_y - out_ref_min.clean_out_y).abs().max()), 1e-5)
        self.assertLessEqual(float((out_prot.t3.weights_band - out_ref_min.t3.weights_band).abs().max()), 1e-6)
        self.assertGreater(float((out_prot.clean_out_y - out_ref_prod.clean_out_y).abs().mean()), 1e-3)
        self.assertGreater(float((out_prot.clean_out_y - out_ref_prod.clean_out_y).abs().max()), 1.0)

        # B. Entry #21 `motion_dial`: certainty + object_speed combined strictly by min + context contract check
        self.assertEqual(normalize_motion_dial_value("object_speed+certainty"), "certainty+object_speed")
        self.assertEqual(normalize_motion_dial_value(["object_speed", "certainty"]), "certainty+object_speed")
        for bad_md in ("certainty+engine_speed", "none+certainty", "object_speed+object_speed", "bogus"):
            with self.assertRaises(ValueError):
                reg.validate_switches({"motion_dial": bad_md})

        cap_cert = torch.ones((3, H4, W4), dtype=torch.float32)
        cap_cert[0] = 0.8
        cap_cert[1] = 0.5
        cap_cert[2] = 0.6
        cap_obj = torch.ones((3, H4, W4), dtype=torch.float32)
        cap_obj[0] = 0.6
        cap_obj[1] = 0.9
        cap_obj[2] = 0.25

        # Negative control: only `certainty` registered while `object_speed` still empty -> MUST raise EmptySlotError!
        with temporary_slot_handler(
            "motion_dial", "certainty",
            lambda ctx: BandLimitMap(cap=cap_cert, source_name="motion_dial:certainty"),
        ):
            with self.assertRaises(EmptySlotError) as md_err:
                pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "motion_dial": "certainty+object_speed"})
            self.assertEqual(md_err.exception.slot, "motion_dial")
            self.assertEqual(md_err.exception.value, "object_speed")

        observed_obj_ctx = {}

        def _obj_speed_stub(ctx):
            observed_obj_ctx["thing_numbers"] = ctx.thing_numbers
            observed_obj_ctx["thing_sizes_px"] = dict(ctx.thing_sizes_px)
            observed_obj_ctx["camera_motion"] = ctx.camera_motion
            observed_obj_ctx["object_speed_rel_cam"] = ctx.object_speed_rel_cam
            return BandLimitMap(cap=cap_obj, source_name="motion_dial:object_speed")

        with temporary_slot_handler(
            "motion_dial", "certainty",
            lambda ctx: BandLimitMap(cap=cap_cert, source_name="motion_dial:certainty"),
        ), temporary_slot_handler("motion_dial", "object_speed", _obj_speed_stub):
            out_md = pipe.run(
                src,
                3,
                preset="CORE",
                overrides={"motion_source": "exact", "motion_dial": "certainty+object_speed"},
            )
            self.assertIsNotNone(observed_obj_ctx["thing_numbers"])
            self.assertEqual(set(observed_obj_ctx["thing_sizes_px"].keys()), {0, 1, 2})
            self.assertEqual(observed_obj_ctx["camera_motion"], cam_mot)
            self.assertEqual(observed_obj_ctx["object_speed_rel_cam"], obj_spd)
            exp_md_min = torch.minimum(cap_cert, cap_obj)
            exp_md_prod = cap_cert * cap_obj
        # [B4 / P1-1] Real-seam T3 DonorEvidence parity for motion_dial min vs product
        with temporary_slot_handler(
            "motion_dial", "certainty",
            lambda ctx: BandLimitMap(cap=exp_md_min, source_name="ref_md_min"),
        ):
            out_md_min = pipe.run(
                src, 3, preset="CORE", overrides={"motion_source": "exact", "motion_dial": "certainty"}
            )
        with temporary_slot_handler(
            "motion_dial", "certainty",
            lambda ctx: BandLimitMap(cap=exp_md_prod, source_name="ref_md_prod"),
        ):
            out_md_prod = pipe.run(
                src, 3, preset="CORE", overrides={"motion_source": "exact", "motion_dial": "certainty"}
            )
        self.assertLessEqual(float((out_md.clean_out_y - out_md_min.clean_out_y).abs().max()), 1e-5)
        self.assertLessEqual(float((out_md.t3.weights_band - out_md_min.t3.weights_band).abs().max()), 1e-6)
        self.assertGreater(float((out_md.clean_out_y - out_md_prod.clean_out_y).abs().mean()), 1e-3)
        self.assertGreater(float((out_md.clean_out_y - out_md_prod.clean_out_y).abs().max()), 1.0)

        # C. `carry` temporary stub proves strict cut reset (prev_state=None at cut=5) & proven_anew check!
        carry_calls = []

        def _carry_stub(ctx):
            carry_calls.append({"cur_idx": ctx.cur_idx, "is_cut": ctx.is_cut, "prev": ctx.prev_state})
            ns = CarryState(last_frame_idx=ctx.cur_idx, mode="picture", scene_start_idx=ctx.scene_lo, carried_frame_idx=ctx.cur_idx)
            return CarryResult(extra_donors=(), next_state=ns, reset_at_cut=ctx.is_cut, proven_anew=True)

        with temporary_slot_handler("carry", "picture", _carry_stub):
            r_f3 = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "carry": "picture"}, carry_state=None)
            self.assertIsNotNone(r_f3.carry_state_out)
            self.assertEqual(r_f3.carry_state_out.carried_frame_idx, 3)

            r_f4 = pipe.run(
                src, 4, preset="CORE", overrides={"motion_source": "exact", "carry": "picture"}, carry_state=r_f3.carry_state_out
            )
            self.assertFalse(r_f4.t1.carry_reset_at_cut)
            self.assertIsNotNone(carry_calls[-1]["prev"])
            self.assertEqual(carry_calls[-1]["prev"].carried_frame_idx, 3)

            # Cut at frame 5: prev_state MUST be strictly wiped to None!
            r_f5 = pipe.run(
                src, 5, preset="CORE", overrides={"motion_source": "exact", "carry": "picture"}, carry_state=r_f4.carry_state_out
            )
            self.assertTrue(r_f5.t1.carry_reset_at_cut)
            self.assertTrue(carry_calls[-1]["is_cut"])
            self.assertIsNone(carry_calls[-1]["prev"], "Carry slot leaked pre-cut state across scene cut!")

        # Negative control: carry stub returning proven_anew=False MUST fail loudly
        with temporary_slot_handler("carry", "picture", lambda ctx: CarryResult(proven_anew=False)):
            with self.assertRaises(RuntimeError):
                pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "carry": "picture"})

        # D. `after` temporary stub proves execution strictly on CLEAN picture BEFORE present frame's own grain goes back!
        cur_sp3 = src.grain_split(3)
        self.assertGreater(float(cur_sp3.grain_y.std()), 8.0, "Negative control: grain_y must be non-trivial")
        after_seen = {}

        def _after_stub(actx):
            after_seen["clean_in"] = actx.clean_y.clone()
            after_seen["t4_clean"] = actx.t4_out.clean_out_y.clone()
            after_seen["t4_grainy"] = actx.t4_out.out_y.clone()
            return AfterResult(clean_y=actx.clean_y + 7.0, clean_uv=actx.clean_uv, diagnostics={"shift": 7.0})

        with temporary_slot_handler("after", "deband", _after_stub):
            out_af = pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})
            # `after` received strictly T4's CLEAN picture (0.0 ULP), NOT the grainy output!
            self.assertTrue(torch.equal(after_seen["clean_in"], after_seen["t4_clean"]))
            self.assertGreater(float((after_seen["clean_in"] - after_seen["t4_grainy"]).std()), 8.0)
            # Final output re-attached present frame's own grain AFTER `after`!
            exp_final_y = (after_seen["t4_clean"] + 7.0 + cur_sp3.grain_y).clamp(0.0, 1023.0)
            self.assertAlmostEqual(float((out_af.out_y - exp_final_y).abs().max()), 0.0, places=4)
            self.assertEqual(out_af.t5.after_applied, "deband")

        # E. Single-slot ablation runner + slot_time_ms populated across active slots
        with temporary_slot_handler(
            "motion_dial", "certainty", lambda ctx: BandLimitMap(cap=cap_cert, source_name="motion_dial:certainty")
        ), temporary_slot_handler(
            "motion_dial", "object_speed", _obj_speed_stub
        ), temporary_slot_handler(
            "protect", "protect_face", lambda ctx: BandLimitMap(cap=cap_face, source_name="protect_face")
        ), temporary_slot_handler(
            "after", "deband", _after_stub
        ):
            _, sw_active = reg.resolve_preset(
                "CORE",
                overrides={
                    "motion_source": "exact",
                    "band_max": {"H": 0.5, "M": 1.0, "L": 1.0},
                    "motion_dial": "certainty+object_speed",
                    "protect_face": True,
                    "after": "deband",
                },
            )
            abl = run_single_slot_ablation(
                src, 3, sw_active, orig_y=seq.orig_frames[3][0], orig_uv=seq.orig_frames[3][1], device=CPU
            )
            abl_labels = [r["label"] for r in abl["rows"]]
            for req_lbl in (
                "BASE",
                "BASE_without_band_max",
                "BASE_without_motion_dial",
                "BASE_without_motion_dial_certainty",
                "BASE_without_motion_dial_object_speed",
                "BASE_without_protect_face",
                "BASE_without_after",
            ):
                self.assertIn(req_lbl, abl_labels)
            base_row = [r for r in abl["rows"] if r["label"] == "BASE"][0]
            self.assertEqual(set(base_row["slot_time_ms"].keys()), set(SLOT_ORDER))
            after_drop = [r for r in abl["rows"] if r["label"] == "BASE_without_after"][0]
            self.assertGreater(after_drop["mean_abs_diff_vs_base"], 5.0)

        # Clean unregistration verified
        self.assertEqual(list_registered_slot_handlers(), ())
        with self.assertRaises(EmptySlotError):
            pipe.run(src, 3, preset="CORE", overrides={"motion_source": "exact", "after": "deband"})

    # ------------------------------------------------------------------
    # 17. Entry #20, #18, #36, #37, #38: All 13 shared input contracts, fail-closed missing errors, single-frame rejection
    # ------------------------------------------------------------------
    def test_17_entry20_entry18_ten_shared_input_contracts_missing_error_and_single_frame_rejection(self) -> None:
        self.assertEqual(len(SHARED_INPUT_ORDER), 13)
        self.assertEqual(
            SHARED_INPUT_ORDER,
            (
                "face_mask",
                "blur_width",
                "edge_map",
                "coding_evidence",
                "brightness_change",
                "cuts",
                "grain_split_multiframe",
                "thing_numbers",
                "motion_trust",
                "layer_behind",
                "keyframe_distance",
                "grain_split_chroma_multiframe",
                "chroma_grid",
            ),
        )
        manifest = load_inputs_contract_manifest()
        self.assertEqual(manifest["vpv_multiframe_separator"]["product_commit"], VPV_MULTIFRAME_SEPARATOR_COMMIT)
        self.assertTrue(manifest["vpv_multiframe_separator"]["luma_only_in_product"])
        self.assertIn("GrainSplitVariantOwner.h:147, 372-385, 906", manifest["vpv_multiframe_separator"]["luma_only_citation"])
        self.assertTrue(manifest["vpv_multiframe_separator"]["single_frame_forbidden"])
        self.assertEqual(SHARED_INPUT_CONTRACTS["cuts"].product_id, 5)
        self.assertIn("id 5", SHARED_INPUT_CONTRACTS["cuts"].product_name)

        for pk in SHARED_INPUT_ORDER:
            spec = SHARED_INPUT_CONTRACTS[pk]
            self.assertTrue(spec.product_name.strip())
            self.assertTrue(spec.form.strip())
            self.assertTrue(spec.dtype.strip())
            self.assertTrue(spec.size.strip())
            self.assertTrue(spec.owner.strip())
            self.assertTrue(spec.test_producer.strip())
        md_tbl = format_shared_inputs_markdown_table()
        for pk in SHARED_INPUT_ORDER:
            self.assertIn(f"`{pk}`", md_tbl)

        # Fail-closed MissingSharedProductError naming exact missing product for every switched-on slot!
        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=6, seed=2400)
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        pipe = TdPipeline(device=CPU)
        ones_cap = lambda ctx: BandLimitMap(cap=torch.ones((3, 64, 96), dtype=torch.float32), source_name="stub")
        chroma_stub = lambda ctx: ChromaResult(clean_uv=ctx.clean_uv)
        pulse_stub = lambda ctx: PulseResult(clean_y=ctx.clean_y)
        fake_chroma_gs = GrainSplitFrame(
            frame_idx=3,
            film_y=bundle.split_frames[3].film_y,
            film_uv=bundle.split_frames[3].film_uv,
            clean_y=bundle.split_frames[3].clean_y,
            grain_y=bundle.split_frames[3].grain_y,
            clean_uv=bundle.split_frames[3].film_uv.clone(),
            grain_uv=torch.zeros_like(bundle.split_frames[3].film_uv),
            separator_tag="vpv_multiframe_chroma_test",
            split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
            separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
            separator_mode="Temporal",
            neighbours_used=12,
            back_frames=8,
            ahead_frames=4,
            law_version=5,
        )

        missing_cases = [
            ("protect", "protect_face", {"protect_face": True}, ones_cap, "face_mask", None),
            ("protect", "protect_focus", {"protect_focus": True}, ones_cap, "blur_width", None),
            ("protect", "protect_edge", {"protect_edge": True}, ones_cap, "edge_map", None),
            ("protect", "protect_flat", {"protect_flat": True}, ones_cap, "edge_map", None),
            ("protect", "protect_darkness", {"protect_darkness": True}, ones_cap, "brightness_change", None),
            ("chooser", "engine", {"chooser": "engine"}, lambda ctx: ChooserResult(selected_donors=(2,)), "coding_evidence", None),
            ("carry", "address", {"carry": "address"}, lambda ctx: CarryResult(proven_anew=True), "layer_behind", None),
            ("chroma", "with_luma", {"chroma": "with_luma"}, chroma_stub, "grain_split_chroma_multiframe", None),
            ("pulse", "product", {"pulse": "product"}, pulse_stub, "keyframe_distance", None),
            ("after", "deband", {"after": "deband"}, lambda ctx: AfterResult(ctx.clean_y, ctx.clean_uv), "edge_map", None),
            ("motion_dial", "object_speed", {"motion_dial": "object_speed"}, ones_cap, "thing_numbers", ["thing_numbers"]),
            ("motion_dial", "certainty", {"motion_dial": "certainty"}, ones_cap, "motion_trust", ["motion_trust"]),
        ]
        for slot_n, slot_v, ov, stub_fn, exp_missing_key, force_miss in missing_cases:
            extra_sh = {"coding_evidence": {"role": "I"}} if slot_n == "pulse" else None
            src_m = MaterialTdSource(bundle, shared_inputs=extra_sh, missing_shared_inputs=force_miss, device=CPU)
            with temporary_slot_handler(slot_n, slot_v, stub_fn):
                with self.assertRaises(MissingSharedProductError) as merr:
                    pipe.run(src_m, 3, preset="CORE", overrides={"motion_source": "exact", **ov})
                self.assertIn(exp_missing_key, str(merr.exception))

        # When `grain_split_chroma_multiframe` IS present, `chroma` must still fail closed on missing `keyframe_distance`!
        src_ch_no_kf = MaterialTdSource(
            bundle,
            shared_inputs={
                "grain_split_chroma_multiframe": fake_chroma_gs,
                "coding_evidence": {"role": "non_reference", "score": 0.45},
                "chroma_grid": ChromaGridSpec(subsampling="4:2:0", siting="left"),
            },
            device=CPU,
        )
        with temporary_slot_handler("chroma", "with_luma", chroma_stub):
            with self.assertRaises(MissingSharedProductError) as merr_ch_kf:
                pipe.run(src_ch_no_kf, 3, preset="CORE", overrides={"motion_source": "exact", "chroma": "with_luma"})
            self.assertIn("keyframe_distance", str(merr_ch_kf.exception))

        # Cover remaining 2 of the 12 shared products: `cuts` (chooser="nearest") and `grain_split_multiframe`!
        src_no_cuts = MaterialTdSource(bundle, missing_shared_inputs=["cuts"], device=CPU)
        with self.assertRaises(MissingSharedProductError) as merr_cuts:
            pipe.run(src_no_cuts, 3, preset="CORE", overrides={"motion_source": "exact", "chooser": "nearest"})
        self.assertIn("cuts", str(merr_cuts.exception))

        src_no_gs = MaterialTdSource(bundle, drop_grain_split=True, device=CPU)
        with self.assertRaises(MissingSharedProductError):
            pipe.run(src_no_gs, 3, preset="CORE", overrides={"motion_source": "exact"})

        # Owner Change #18: single-frame grain split MUST be rejected everywhere (runtime + disk load + multi-frame check)!
        for bad_tag, bad_law in (("vpv_single_frame", ""), ("external", "kSplitLawSingle"), ("single-frame-fallback", "")):
            b_sf = copy.deepcopy(bundle)
            b_sf.split_frames[3].separator_tag = bad_tag
            b_sf.split_frames[3].split_law = bad_law
            with self.assertRaises(MissingSharedProductError):
                assert_not_single_frame_grain_split(b_sf.split_frames[3])
            with self.assertRaises(MissingSharedProductError):
                pipe.run(MaterialTdSource(b_sf, device=CPU), 3, preset="CORE", overrides={"motion_source": "exact"})
            with self.assertRaises(MissingSharedProductError):
                pipe.run(MaterialTdSource(b_sf, device=CPU), 3, preset="ENGINE", overrides={"motion_source": "exact"})

        # Disk loader preserves real luma-only Entry #18 metadata and refuses tampered/single-frame manifests loudly!
        with tempfile.TemporaryDirectory(prefix="td_sf_reject_") as sdir:
            sf3 = bundle.split_frames[3]
            paths = save_grain_split_files(
                sdir, 3, film_y=sf3.film_y, film_uv=sf3.film_uv, clean_y=sf3.clean_y, grain_y=sf3.grain_y,
                clean_uv=None,
                grain_uv=None,
                separator_tag="vpv_multiframe_8back_4ahead",
                split_law=VPV_MULTIFRAME_SPLIT_LAW_TAG,
                separator_commit=VPV_MULTIFRAME_SEPARATOR_COMMIT,
                separator_mode="Temporal",
                neighbours_used=12,
                back_frames=8,
                ahead_frames=4,
                law_version=5,
            )
            loaded_ok = load_grain_split_files(sdir, 3, device=CPU)
            assert_multiframe_grain_split(loaded_ok)
            self.assertIsNone(loaded_ok.clean_uv)
            self.assertIsNone(loaded_ok.grain_uv)
            self.assertEqual(loaded_ok.separator_mode, "Temporal")
            self.assertEqual(loaded_ok.neighbours_used, 12)
            self.assertEqual(loaded_ok.law_version, 5)

            # Tamper checks: single_frame split_law, SingleFrame mode, zero neighbours, wrong commit, non-null clean_uv
            import json as _json
            with open(paths["meta"], "r", encoding="utf-8") as fh:
                base_meta = _json.load(fh)
            for tamper_field, tamper_val in (
                ("split_law", "single_frame"),
                ("separator_mode", "SingleFrame"),
            ):
                bad_m = dict(base_meta)
                bad_m[tamper_field] = tamper_val
                with open(paths["meta"], "w", encoding="utf-8") as fh:
                    _json.dump(bad_m, fh)
                with self.assertRaises(MissingSharedProductError):
                    load_grain_split_files(sdir, 3, device=CPU)

            for attr_name, bad_val in (
                ("separator_mode", "SingleFrame"),
                ("neighbours_used", 0),
                ("back_frames", 0),
                ("ahead_frames", 0),
                ("separator_commit", "deadbeef9"),
                ("clean_uv", sf3.film_uv.clone()),
            ):
                bad_mf = copy.deepcopy(loaded_ok)
                setattr(bad_mf, attr_name, bad_val)
                with self.assertRaises(MissingSharedProductError):
                    assert_multiframe_grain_split(bad_mf)

        # assert_multiframe_grain_split rejects known_paired and missing commit!
        with self.assertRaises(MissingSharedProductError):
            assert_multiframe_grain_split(bundle.split_frames[3])
        mf_no_commit = copy.deepcopy(bundle.split_frames[3])
        mf_no_commit.split_law = VPV_MULTIFRAME_SPLIT_LAW_TAG
        mf_no_commit.separator_commit = ""
        with self.assertRaises(MissingSharedProductError):
            assert_multiframe_grain_split(mf_no_commit)

    # ------------------------------------------------------------------
    # 18. Entry #19: Per-band (H / M / L) metrics + motion-error shift curve [0.1, 0.25, 0.5, 1.0, 2.0] px
    # ------------------------------------------------------------------
    def test_18_entry19_per_band_hml_metrics_and_motion_error_tolerance_curve(self) -> None:
        self.assertEqual(MOTION_ERROR_SHIFT_PX, (0.1, 0.25, 0.5, 1.0, 2.0))
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=128, width=192, n_frames=8, seed=2500, params={"dx_4k": 0.4, "dy_4k": 0.25}
        )
        orig_y = seq.orig_frames[4][0]
        bands = split_luma_bands_lmh(orig_y)
        self.assertEqual(set(bands.keys()), {"H", "M", "L"})
        self.assertLess(float((bands["H"] + bands["M"] + bands["L"] - orig_y).abs().max()), 1e-4)

        # Selective band recovery on true Fourier frequency-separated components proves H, M, L
        # are scored cleanly apart under BandFromBase.h Gaussian MTF (sigma=1.0, 2.5)!
        yy_s, xx_s = torch.meshgrid(
            torch.arange(128, dtype=torch.float32),
            torch.arange(192, dtype=torch.float32),
            indexing="ij",
        )
        base_s = torch.full((128, 192), 512.0, dtype=torch.float32)
        w_l = 40.0 * torch.cos(2.0 * math.pi * xx_s / 48.0) * torch.cos(2.0 * math.pi * yy_s / 48.0)
        w_m = 40.0 * torch.cos(2.0 * math.pi * xx_s / 10.0) * torch.cos(2.0 * math.pi * yy_s / 10.0)
        w_h = 40.0 * torch.cos(2.0 * math.pi * xx_s / 2.5)
        orig_spec = base_s + w_l + w_m + w_h

        # Mode 2 success: recover ONLY coarse+middle structures (w_l + w_m), leaving fine w_h spoiled
        pb_ml = measure_real_vs_invented_per_band(base_s + w_l + w_m, base_s, orig_spec)
        pb_h = measure_real_vs_invented_per_band(base_s + w_h, base_s, orig_spec)
        self.assertGreater(pb_ml["L"]["real_recovered_share"], 0.95)
        self.assertGreater(pb_ml["M"]["real_recovered_share"], 0.90)
        self.assertLess(pb_ml["H"]["real_recovered_share"], 0.15)
        self.assertGreater(pb_h["H"]["real_recovered_share"], 0.85)
        self.assertLess(pb_h["M"]["real_recovered_share"], 0.10)
        self.assertLess(pb_h["L"]["real_recovered_share"], 0.05)
        for bk in ("H", "M", "L"):
            self.assertAlmostEqual(
                pb_ml[bk]["real_recovered_share"] + pb_h[bk]["real_recovered_share"], 1.0, places=4
            )

        b_sp = spoil_exact_sequence(
            seq, soften_sigma_px=1.0, codec="libx264", bitrate_tier="poor", gop=4, grain_mode="clean_only"
        )

        # Flicker per band: inject H-only alternating perturbation -> H flicker jumps while L stays calm!
        frames_clean = [seq.orig_frames[i][0] for i in range(6)]
        h_pattern = split_luma_bands_lmh(frames_clean[0])["H"]
        frames_h_fl = [
            f + (0.6 * h_pattern if (i % 2 == 0) else -0.6 * h_pattern) for i, f in enumerate(frames_clean)
        ]
        fl_pb = measure_temporal_flicker_per_band(frames_h_fl, frames_clean)
        self.assertGreater(fl_pb["H"]["first_diff_mean"], fl_pb["L"]["first_diff_mean"] * 5.0)

        # Motion-error shift curve across [0.1, 0.25, 0.5, 1.0, 2.0] px: fine band H MUST lose before coarse band L!
        curve = measure_motion_error_curve(
            b_sp,
            4,
            preset="CORE",
            overrides={"weight_mode": "mean", "neighbour_n": 4},
            shifts_px=MOTION_ERROR_SHIFT_PX,
            device=CPU,
        )
        self.assertEqual(tuple(curve["shifts_px"]), (0.0,) + MOTION_ERROR_SHIFT_PX)
        pts_by_shift = {float(pt["shift_px"]): pt for pt in curve["points"]}
        for s_px in (0.0,) + MOTION_ERROR_SHIFT_PX:
            self.assertIn(s_px, pts_by_shift)
            for bk in ("H", "M", "L"):
                self.assertIn(bk, pts_by_shift[s_px]["bands"])

        # Verify physics: at 0.0 px, H gains; at 2.0 px, H loses sharply and H's loss threshold < L's loss threshold!
        self.assertGreater(pts_by_shift[0.0]["bands"]["H"]["net_mae_gain_vs_spoiled"], 0.0)
        self.assertLess(pts_by_shift[2.0]["bands"]["H"]["net_mae_gain_vs_spoiled"], 0.0)
        loss_h = curve["band_loss_threshold_px"]["H"]
        loss_l = curve["band_loss_threshold_px"]["L"]
        self.assertIsNotNone(loss_h, f"Fine band H must lose within 2.0 px shift: {curve['band_loss_threshold_px']}")
        self.assertTrue(
            loss_l is None or float(loss_h) < float(loss_l),
            f"Fine band H ({loss_h} px) must lose strictly before coarse band L ({loss_l} px)!",
        )

    # ------------------------------------------------------------------
    # 19. Entry #19: Banding material (10/12-bit -> 8-bit poor + 10 local streams), disjointness, metrics,
    #     contrast-raised eye sheet, and prepared (not run yet) debander schema
    # ------------------------------------------------------------------
    def test_19_entry19_banding_material_disjointness_metrics_eye_sheet_and_prepared_debander(self) -> None:
        manifest = load_td_material_manifest()
        summary = validate_build_fresh_disjoint(manifest)
        self.assertIn("part_2d_banding", summary)

        p2d = manifest["part_2d_banding"]
        for sp in ("build", "fresh_held_out"):
            self.assertEqual({x["category"] for x in p2d["made_10_12bit_to_8bit_poor"][sp]}, set(BANDING_CATEGORIES))
            self.assertEqual({x["category"] for x in p2d["real_local_streams"][sp]}, set(BANDING_CATEGORIES))
            for item in p2d["real_local_streams"][sp]:
                self.assertTrue(os.path.isfile(item["path"]), f"Missing real local banding clip: {item['path']}")
                self.assertGreaterEqual(os.path.getsize(item["path"]), 500_000)

        # Negative controls: leaking a part_2d_banding film, path, or seed MUST raise AssertionError!
        bad_film = copy.deepcopy(manifest)
        bad_film["part_2d_banding"]["real_local_streams"]["fresh_held_out"][0]["source_film"] = "meridian"
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_film)

        bad_seed = copy.deepcopy(manifest)
        bad_seed["part_2d_banding"]["made_10_12bit_to_8bit_poor"]["fresh_held_out"][0]["seed"] = 3000
        with self.assertRaises(AssertionError):
            validate_build_fresh_disjoint(bad_seed)

        # Synthetic 10-bit & 12-bit clean gradient -> poor 8-bit ffmpeg encode (both libx264 and libx265)
        for bits_i, cat_i, codec_i in ((10, "sky", "libx264"), (12, "dark_wall", "libx265"), (10, "lamp_glow", "libx264")):
            seq_b = generate_banding_gradient_sequence(
                cat_i, height=128, width=192, n_frames=6, seed=3100 + bits_i, source_bits=bits_i
            )
            self.assertEqual(seq_b.source_bits, bits_i)
            b_band = spoil_banding_sequence(seq_b, codec=codec_i, crf=32, gop=4, grain_mode="clean_only")
            src_b = MaterialTdSource(b_band, device=CPU)
            self.assertEqual(src_b.source_bits, bits_i)

            orig_y, orig_uv = seq_b.orig_frames[3]
            sp_y, sp_uv = b_band.split_frames[3].clean_y, b_band.split_frames[3].film_uv
            out_td = TdPipeline(device=CPU).run(
                src_b, 3, preset="CORE", overrides={"motion_source": "exact", "weight_mode": "mean", "neighbour_n": 4}
            )
            bm = measure_banding_metrics(out_td.clean_out_y, sp_y, orig_y, source_bits=bits_i)
            # Negative control: poor 8-bit encode genuinely created banding steps!
            self.assertGreater(bm["wrong_steps_spoiled"], 0.01, f"{cat_i} ({bits_i}b/{codec_i}) had no 8-bit banding steps")
            # Multi-frame TD smooths 8-bit steps WITHOUT any debander!
            self.assertLess(bm["wrong_steps_left"], bm["wrong_steps_spoiled"])
            self.assertGreater(bm["real_gradation_back"], 0.05)

            if bits_i == 12:
                # False-structure negative control: injecting synthetic steps NOT in source triggers false_structure!
                step_8 = float((1 << bits_i) - 1) / 255.0
                fake_steps = sp_y.clone()
                yy_s = torch.arange(fake_steps.shape[0], dtype=torch.float32)[:, None]
                fake_steps = (fake_steps + step_8 * 1.5 * ((yy_s % 6) < 3).float()).clamp(0.0, float((1 << bits_i) - 1))
                bm_fake = measure_banding_metrics(fake_steps, sp_y, orig_y, source_bits=bits_i)
                self.assertGreater(bm_fake["false_structure"], 0.05)
                self.assertGreater(bm_fake["steps_not_in_source_pct"], 5.0)

                # Contrast-raised eye sheet + prepared debander schema
                with tempfile.TemporaryDirectory(prefix="td_band_sheet_") as bdir:
                    sheet_p = os.path.join(bdir, "banding_sheet.png")
                    smeta = build_banding_contact_sheet(
                        spoiled_yu=(sp_y, sp_uv),
                        cand_yu=(out_td.clean_out_y, out_td.out_uv),
                        orig_yu=(orig_y, orig_uv),
                        out_path=sheet_p,
                        title=f"BANDING TEST {cat_i} ({bits_i}-bit -> 8-bit {codec_i})",
                        contrast_gain=8.0,
                        source_bits=bits_i,
                    )
                    self.assertTrue(os.path.isfile(sheet_p))
                    im = cv2.imread(sheet_p)
                    self.assertIsNotNone(im)
                    self.assertLessEqual(im.shape[1], TD_SHEET_MAX_W)
                    self.assertEqual(smeta["views"], ["enlarged_normal", "contrast_raised"])
                    self.assertEqual(smeta["contrast_gain"], 8.0)

                schema = build_prepared_debander_comparison_schema(
                    [
                        {
                            "scene_id": seq_b.scene_id,
                            "wrong_steps_left": bm["wrong_steps_left"],
                            "false_structure": bm["false_structure"],
                            "steps_not_in_source_pct": bm["steps_not_in_source_pct"],
                            "real_gradation_back": bm["real_gradation_back"],
                        }
                    ]
                )
                self.assertEqual(schema["status"], DEBANDER_PREPARED_STATUS)
                self.assertEqual(schema["columns"], ["td_alone", "debander_alone", "td_then_debander"])
                self.assertEqual(schema["rows"][0]["debander_alone"]["status"], DEBANDER_PREPARED_STATUS)
                self.assertEqual(schema["rows"][0]["td_then_debander"]["status"], DEBANDER_PREPARED_STATUS)
                self.assertIn("steps_not_in_source_pct", schema["rows"][0]["td_alone"])

    # ------------------------------------------------------------------
    # 20. Entry #17: Preset ENGINE unmodified BestCarriedNeighbours (8 back / 6 ahead) + exact chosen_donors
    # ------------------------------------------------------------------
    def test_20_entry17_preset_engine_best_carried_neighbours_8back_6ahead_and_chosen_donors(self) -> None:
        seq = generate_exact_motion_sequence(
            "slow_part_pixel_pan", height=64, width=96, n_frames=20, seed=2600, params={"dx_4k": 0.25, "dy_4k": 0.1}
        )
        bundle = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        pipe = TdPipeline(device=CPU)

        # Case A: Explicit frame qualities -> Peak at 2 (span=+10 > maxBack=8 -> Carried!),
        # Peak at 17 (span=-5 > old maxAhead=4 -> Best!), ordinary frames elsewhere -> Neighbour at 11!
        qual_explicit = {}
        for fi in range(20):
            if fi == 2:
                qual_explicit[fi] = {"role": "peak", "score": 0.96}
            elif fi == 17:
                qual_explicit[fi] = {"role": "peak", "score": 0.93}
            else:
                qual_explicit[fi] = {"role": "non_reference", "score": 0.45}

        src_ex = MaterialTdSource(bundle, frame_qualities=qual_explicit, device=CPU)
        out_eng = pipe.run(src_ex, 12, preset="ENGINE", overrides={"motion_source": "exact"})
        self.assertEqual(out_eng.diagnostics["donor_plan"], "best+carried+neighbours")
        self.assertEqual(out_eng.diagnostics["max_back"], 8)
        self.assertEqual(out_eng.diagnostics["max_ahead"], 6)
        self.assertGreater(out_eng.diagnostics["warmup_frames_fed"], 0)
        chosen = list(out_eng.chosen_donors)
        self.assertEqual(len(chosen), 3)
        chosen_by_idx = {d["frame_idx"]: d for d in chosen}
        self.assertIn(17, chosen_by_idx)
        self.assertEqual(chosen_by_idx[17]["kind"], "best")
        self.assertEqual(chosen_by_idx[17]["span"], -5)
        self.assertIn(2, chosen_by_idx)
        self.assertEqual(chosen_by_idx[2]["kind"], "carried")
        self.assertEqual(chosen_by_idx[2]["span"], 10)
        self.assertIn(11, chosen_by_idx)
        self.assertEqual(chosen_by_idx[11]["kind"], "neighbour")
        self.assertEqual(chosen_by_idx[11]["span"], 1)
        self.assertEqual(out_eng.selected_donors, tuple(d["frame_idx"] for d in chosen))

        # Case B: QualityPattern::FrameRoleDetector(2) inside td_engine_bridge.cpp classifies peaks natively!
        qual_det = {}
        for fi in range(20):
            is_hi = fi in (2, 17)
            qual_det[fi] = {
                "use_detector": True,
                "score": 0.95 if is_hi else 0.35,
                "step_mean": 0.5 if is_hi else 6.0,
            }
        src_det = MaterialTdSource(bundle, frame_qualities=qual_det, device=CPU)
        out_det = pipe.run(src_det, 12, preset="ENGINE", overrides={"motion_source": "exact"})
        self.assertGreater(out_det.diagnostics["detector_records_count"], 10)
        self.assertEqual(out_det.diagnostics["quality_source"], "source_frame_role_detector")
        det_kinds = {d["frame_idx"]: d["kind"] for d in out_det.chosen_donors}
        self.assertEqual(det_kinds.get(17), "best")
        self.assertEqual(det_kinds.get(2), "carried")
        self.assertEqual(det_kinds.get(11), "neighbour")

    # ------------------------------------------------------------------
    # 21. Entry #16, #18 & #28: First-table columns, real VP-V multi-frame MAIN + grain-known SIDE, forbid stand-in
    # ------------------------------------------------------------------
    def test_21_entry16_entry18_first_table_columns_multiframe_main_and_standin_forbid(self) -> None:
        cfgs = build_first_table_configs()
        self.assertEqual(
            [c[0] for c in cfgs],
            [
                "mean_3",
                "mean_12",
                "engine_3",
                "ENGINE",
                "mean_8b_4a",
                "mean_8b_3a",
                "mean_8b_2a",
                "mean_8b_1a",
                "mean_8b_0a",
            ],
        )

        seq = generate_exact_motion_sequence("slow_part_pixel_pan", height=64, width=96, n_frames=15, seed=2700)
        b_known = spoil_exact_sequence(seq, soften_sigma_px=1.0, grain_mode="grain_after_spoil", grain_sigma_10bit=6.0)
        # Real VP-V multi-frame luma-only grain separator output (8 back / 4 ahead -> 12 neighbours at cur_idx=8)
        real_mf_splits = run_vpv_multiframe_grain_split(
            [(sf.film_y, sf.film_uv) for sf in b_known.split_frames],
            seq.exact_flows_half[0],
            source_bits=10,
            source_hz=24.0,
            max_back=8,
            max_ahead=4,
            device=CPU,
        )
        self.assertEqual(len(real_mf_splits), 15)
        self.assertIsNone(real_mf_splits[8].clean_uv)
        self.assertIsNone(real_mf_splits[8].grain_uv)
        self.assertEqual(real_mf_splits[8].neighbours_used, 12)
        b_mf = copy.deepcopy(b_known)
        b_mf.split_frames = real_mf_splits

        # Negative control fixture: relabeled known_paired spoof (stamped tag/law/commit, but zero real neighbours)
        b_spoof = copy.deepcopy(b_known)
        for sf in b_spoof.split_frames:
            sf.separator_tag = "vpv_multiframe_8back_4ahead"
            sf.split_law = VPV_MULTIFRAME_SPLIT_LAW_TAG
            sf.separator_commit = VPV_MULTIFRAME_SEPARATOR_COMMIT

        src_known = MaterialTdSource(b_known, device=CPU)
        src_mf = MaterialTdSource(b_mf, device=CPU)
        src_spoof = MaterialTdSource(b_spoof, device=CPU)

        # Hard guard 1 (Entry #16): forbid_standin_in_handover=True rejects allow_standin_motion=True!
        with self.assertRaises(ValueError):
            run_first_table(
                {"vpv_multiframe": [{"source": src_mf, "cur_idx": 8, "scene_id": "s_mf"}]},
                motion_sources=("exact",),
                forbid_standin_in_handover=True,
                allow_standin_motion=True,
                include_motion_curve=False,
                use_cache=False,
                device=CPU,
            )

        # Hard guard 2 (Entry #16): stand-in source with forbid_standin_in_handover=True MUST raise ValueError!
        src_standin = MaterialTdSource(b_mf, allow_standin_motion=True, device=CPU)
        with self.assertRaises(ValueError):
            run_first_table(
                {"vpv_multiframe": [{"source": src_standin, "cur_idx": 8, "scene_id": "s_st"}]},
                motion_sources=("ours",),
                forbid_standin_in_handover=True,
                allow_standin_motion=False,
                include_motion_curve=False,
                use_cache=False,
                device=CPU,
            )

        # Hard guard 3 (Entry #18): MAIN column rejects known_paired AND relabeled spoof with MissingSharedProductError!
        for bad_src, bad_id in ((src_known, "s_wrong"), (src_spoof, "s_spoof")):
            with self.assertRaises(MissingSharedProductError):
                run_first_table(
                    {"vpv_multiframe": [{"source": bad_src, "cur_idx": 8, "scene_id": bad_id}]},
                    motion_sources=("exact",),
                    include_motion_curve=False,
                    use_cache=False,
                    device=CPU,
                )

        # Full first-table run: MAIN (vpv_multiframe) + SIDE (grain known), 9 methods + plain sharpen beside each!
        with tempfile.TemporaryDirectory(prefix="td_first_tbl_") as tdir:
            res = run_first_table(
                {
                    "vpv_multiframe": [{"source": src_mf, "cur_idx": 8, "scene_id": "exact_pan_s"}],
                    "grain_known": [{"source": src_known, "cur_idx": 8, "scene_id": "exact_pan_s"}],
                },
                motion_sources=("exact",),
                forbid_standin_in_handover=True,
                allow_standin_motion=False,
                include_motion_curve=True,
                out_dir=tdir,
                run_tag="unit_first_table",
                device=CPU,
                make_sheets=False,
                cache_dir=os.path.join(tdir, "cache"),
            )
            # 2 grain columns x 9 methods x 2 (method + plain_sharpen beside it) = 36 rows
            self.assertEqual(len(res["rows"]), 36)
            self.assertEqual(len(res["method_rows"]), 18)
            self.assertEqual(len(res["plain_sharpen_rows"]), 18)
            grain_cols = {r["grain_column"] for r in res["rows"]}
            self.assertIn("grain known", grain_cols)
            self.assertIn("vpv_multiframe", grain_cols)
            eng_rows = [r for r in res["rows"] if r["preset"] == "ENGINE"]
            self.assertEqual(len(eng_rows), 2)
            for er in eng_rows:
                self.assertIn("frames_used", er)
                self.assertIn("chosen_donors", er)
                self.assertGreater(er["frames_used"], 0)
            for r in res["rows"]:
                for bk in ("H", "M", "L"):
                    self.assertIn(f"real_rec_{bk}", r)
                    self.assertIn(f"inv_{bk}", r)
                    self.assertIn(f"kf_jump_{bk}_pct", r)
                    self.assertIn(f"kf_abs_jump_{bk}_pct", r)
                    self.assertIn(f"kf_slope_{bk}_pct", r)
                    self.assertIsNone(r[f"kf_jump_{bk}_pct"])
                    self.assertIsNone(r[f"kf_abs_jump_{bk}_pct"])
                    self.assertIsNone(r[f"kf_slope_{bk}_pct"])
                self.assertEqual(r["kf_pulsing_status"], "N/A (<2 keyframes)")
                self.assertIn("flicker_full_d1", r)
                self.assertIn("neighbours_used", r)

            # MUST-FIX #3: clean-plane flicker is NOT inflated by own grain, AND plain sharpen has REAL computed flicker!
            for mr in res["method_rows"]:
                self.assertLess(
                    mr["flicker_d1"],
                    mr["flicker_full_d1"],
                    f"Clean-plane flicker ({mr['flicker_d1']}) must stay strictly below grainy full flicker ({mr['flicker_full_d1']})!",
                )
            for psr in res["plain_sharpen_rows"]:
                self.assertGreater(psr["flicker_d1"], 0.0, "Plain-sharpen flicker must be computed, never hardcoded 0.0!")
                self.assertGreater(psr["flicker_H"], 0.0, "Plain-sharpen H-band flicker must be computed, never hardcoded 0.0!")

            # MUST-FIX #2: Chosen Donors Markdown cell formatted cleanly (`f<idx>(<kind>,span=<s>)`), ZERO raw dict `{`!
            # Entry #18: `Sep Nb` column renders real `neighbours_used` (12 for vpv_multiframe at cur_idx=8).
            with open(res["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_txt = fh.read()
            self.assertIn(VPV_MULTIFRAME_SEPARATOR_COMMIT, md_txt)
            self.assertIn("grain known", md_txt)
            self.assertIn(DEBANDER_PREPARED_STATUS, md_txt)
            self.assertIn("Sep Nb", md_txt)
            self.assertIn("KF Jump", md_txt)
            self.assertIn("KF Slope", md_txt)
            hdr_lines = [ln for ln in md_txt.splitlines() if ln.startswith("| Label |")]
            self.assertEqual(len(hdr_lines), 1)
            hdr_cells = [c.strip() for c in hdr_lines[0].strip().strip("|").split("|")]
            chosen_col_idx = hdr_cells.index("Chosen Donors")
            sep_nb_col_idx = hdr_cells.index("Sep Nb")
            md_eng_lines = [ln for ln in md_txt.splitlines() if ln.startswith("| ENGINE |")]
            self.assertEqual(len(md_eng_lines), 2)
            mf_eng_seen = False
            for eln in md_eng_lines:
                cells = [c.strip() for c in eln.strip().strip("|").split("|")]
                chosen_cell = cells[chosen_col_idx]
                self.assertNotIn("{", chosen_cell, f"Raw dict repr leaked into Chosen Donors cell: {chosen_cell!r}")
                self.assertNotIn("}", chosen_cell, f"Raw dict repr leaked into Chosen Donors cell: {chosen_cell!r}")
                self.assertRegex(chosen_cell, r"f\d+\((neighbour|best|carried),span=-?\d+\)")
                if cells[1] == "vpv_multiframe":
                    self.assertEqual(cells[sep_nb_col_idx], "12")
                    mf_eng_seen = True
            self.assertTrue(mf_eng_seen)

            # SHOULD-FIX #3 + H1: run_first_table emits banding contact sheet AND keyframe pulsing metrics/sheet when >=2 KFs!
            seq_bd = generate_banding_gradient_sequence("sky", height=96, width=144, n_frames=9, seed=3200, source_bits=10)
            b_bd = spoil_banding_sequence(seq_bd, codec="libx264", crf=32, gop=4, grain_mode="clean_only")
            self.assertGreaterEqual(len(b_bd.keyframe_indices), 2)
            with mock.patch("td.run_td.build_keyframe_row_sheet", wraps=build_keyframe_row_sheet) as spy_kf_sheet:
                res_bd = run_first_table(
                    {
                        "grain_known": [
                            {
                                "source": MaterialTdSource(b_bd, device=CPU),
                                "cur_idx": 4,
                                "scene_id": "sky_bd_s",
                                "keyframe_indices": list(b_bd.keyframe_indices),
                            }
                        ]
                    },
                    motion_sources=("exact",),
                    forbid_standin_in_handover=True,
                    include_motion_curve=False,
                    out_dir=os.path.join(tdir, "band_out"),
                    run_tag="unit_band_first_table",
                    device=CPU,
                    make_sheets=True,
                    cache_dir=os.path.join(tdir, "cache_bd"),
                )
            self.assertGreaterEqual(
                spy_kf_sheet.call_count,
                1,
                "run_first_table(make_sheets=True) with >=2 keyframes must invoke build_keyframe_row_sheet!",
            )
            for r_bd in res_bd["rows"]:
                self.assertEqual(r_bd["kf_pulsing_status"], "measured")
                for bk in ("H", "M", "L"):
                    self.assertIsNotNone(r_bd[f"kf_jump_{bk}_pct"])
                    self.assertIsNotNone(r_bd[f"kf_abs_jump_{bk}_pct"])
                    self.assertIsNotNone(r_bd[f"kf_slope_{bk}_pct"])
                    self.assertTrue(math.isfinite(float(r_bd[f"kf_jump_{bk}_pct"])))
                    self.assertTrue(math.isfinite(float(r_bd[f"kf_abs_jump_{bk}_pct"])))
                    self.assertTrue(math.isfinite(float(r_bd[f"kf_slope_{bk}_pct"])))
                    # Row dicts currently carry mean kf_abs_jump_*; direct measure_keyframe_pulsing(...) assertions below check max_abs_jump_pct >= mean_abs_jump_pct unconditionally.
                    if f"kf_max_abs_jump_{bk}_pct" in r_bd and r_bd[f"kf_max_abs_jump_{bk}_pct"] is not None:
                        max_j = float(r_bd[f"kf_max_abs_jump_{bk}_pct"])
                        self.assertTrue(math.isfinite(max_j))
                        self.assertGreaterEqual(max_j, float(r_bd[f"kf_abs_jump_{bk}_pct"]))
            # Directly verify measure_keyframe_pulsing max_abs_jump_pct contract on the multi-KF banding sequence.
            from td.metrics_td import measure_keyframe_pulsing
            kp_bd = measure_keyframe_pulsing(
                [f.clean_y for f in b_bd.split_frames],
                keyframe_indices=list(b_bd.keyframe_indices),
                orig_frames_y=[f[0] for f in b_bd.seq.orig_frames],
            )
            for bk in ("H", "M", "L"):
                max_j = float(kp_bd[bk]["max_abs_jump_pct"])
                mean_j = float(kp_bd[bk]["mean_abs_jump_pct"])
                self.assertTrue(math.isfinite(max_j))
                self.assertGreaterEqual(max_j, mean_j)
            with open(res_bd["report_paths"]["md"], "r", encoding="utf-8") as fh:
                md_bd_txt = fh.read()
            self.assertIn("KF Jump", md_bd_txt)
            self.assertIn("KF Abs Jump H/M/L", md_bd_txt)
            self.assertIn("KF Slope", md_bd_txt)
            bd_hdr_lines = [ln for ln in md_bd_txt.splitlines() if ln.startswith("| Label |")]
            self.assertEqual(len(bd_hdr_lines), 1)
            bd_hdr_cells = [c.strip() for c in bd_hdr_lines[0].strip().strip("|").split("|")]
            kf_abs_idx = bd_hdr_cells.index("KF Abs Jump H/M/L")
            for r_bd in res_bd["rows"]:
                exp_abs = f"{r_bd['kf_abs_jump_H_pct']}/{r_bd['kf_abs_jump_M_pct']}/{r_bd['kf_abs_jump_L_pct']}"
                matched_ln = [
                    ln for ln in md_bd_txt.splitlines()
                    if ln.startswith(f"| {r_bd.get('label', '')} |")
                    and [c.strip() for c in ln.strip().strip("|").split("|")][kf_abs_idx] == exp_abs
                ]
                self.assertGreaterEqual(
                    len(matched_ln), 1, f"Missing KF Abs Jump H/M/L cell {exp_abs!r} in Markdown table for {r_bd.get('label')}"
                )
            band_sheets = [p for k, p in res_bd["sheet_paths"].items() if k.endswith(":banding")]
            self.assertGreater(len(band_sheets), 0, "Expected automatic banding contact sheets when is_banding=True!")
            for bp in band_sheets:
                self.assertTrue(os.path.isfile(bp), f"Missing emitted banding sheet: {bp}")
            kf_sheet_files = [
                call_args.kwargs.get("out_path") or (call_args.args[3] if len(call_args.args) >= 4 else None)
                for call_args in spy_kf_sheet.call_args_list
            ]
            self.assertGreater(len(kf_sheet_files), 0)
            for kfp in kf_sheet_files:
                self.assertIsNotNone(kfp)
                self.assertTrue(os.path.isfile(str(kfp)), f"Missing emitted keyframe row sheet: {kfp}")

        # MUST-FIX #1: Verify ZERO stray cache files were written into td/cache/!
        default_cache_dir = os.path.join(_TD_DIR, "cache")
        stray_cache = []
        if os.path.isdir(default_cache_dir):
            for dp, _, fns in os.walk(default_cache_dir):
                for fn in fns:
                    stray_cache.append(os.path.join(dp, fn))
        self.assertEqual(stray_cache, [], f"Stray files written to default td/cache/: {stray_cache}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
