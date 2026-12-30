#!/usr/bin/env python3
"""
Pure-Python Red Team unit tests for Soak V3 harness fixes (Findings 1-5).

Run with:
    python.exe -I -B tools/soak/v3/test_harness_unit.py

Zero GPU, zero VideoProcessor.exe, zero MSBuild, zero third-party deps.
"""

from __future__ import annotations

import array
import dataclasses
import json
import math
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import soak_v3_stamp_live as stamp_live  # noqa: E402
import test_exe_lifecycle as lifecycle  # noqa: E402
import dump_vpvocap_png as dump_png  # noqa: E402


def _make_clean_frames(count: int = 20, width: int = 640, height: int = 360, fps: int = 30):
    """Generate a list of clean CapturedOutputFrame objects from a real VPVSEQ01 file."""
    with tempfile.TemporaryDirectory() as td:
        seq_path = os.path.join(td, "clean.vpvseq")
        stamp_live.write_stamped_vpvseq(seq_path, width, height, fps, 1, count, fault_mode="clean")
        return _read_vpvseq_as_captured_frames(seq_path, fps=fps)


def _read_vpvseq_as_captured_frames(seq_path: str, fps: int = 30, qpc_freq: int = 10_000_000):
    """Read a real VPVSEQ01 file on disk and decode its frames into CapturedOutputFrame objects."""
    with open(seq_path, "rb") as f:
        raw = f.read()
    hdr = stamp_live.VPVSEQ_HEADER_STRUCT.unpack_from(raw, 0)
    fc = hdr[5]
    ft_off = hdr[6]
    step = qpc_freq // fps
    qpc = 1_000_000_000
    frames = []
    for i in range(fc):
        rec = stamp_live.VPVSEQ_FRAME_STRUCT.unpack_from(raw, ft_off + i * 64)
        p_off, p_bytes, _, w, h = rec[0], rec[1], rec[2], rec[3], rec[4]
        bgra = raw[p_off : p_off + p_bytes]
        luma = array.array("H", (0,)) * (w * h)
        for px in range(w * h):
            b = bgra[px * 4]
            g = bgra[px * 4 + 1]
            r = bgra[px * 4 + 2]
            y8 = int(round(0.2126 * r + 0.7152 * g + 0.0722 * b))
            luma[px] = (y8 << 2) | (y8 >> 6)
        frames.append(
            stamp_live.CapturedOutputFrame(
                present_qpc=qpc,
                frame_generation=1,
                source_sequence=i + 1,
                pathway=0,
                width=w,
                height=h,
                crop_x0=0.0,
                crop_y0=0.0,
                crop_x1=float(w),
                crop_y1=float(h),
                src_width=w,
                src_height=h,
                luma_bits=10,
                luma=luma,
            )
        )
        qpc += step
    return qpc_freq, frames


def _blank_frame(fr: stamp_live.CapturedOutputFrame) -> stamp_live.CapturedOutputFrame:
    return dataclasses.replace(fr, luma=array.array("H", (0,)) * (fr.width * fr.height))


def _mixed_frame_at(frame_id: int, width: int = 640, height: int = 360) -> stamp_live.CapturedOutputFrame:
    """Create a real Mixed frame (alpha=0.30 linear blend) at frame_id."""
    with tempfile.TemporaryDirectory() as td:
        seq_path = os.path.join(td, "mix.vpvseq")
        stamp_live.write_stamped_vpvseq(
            seq_path, width, height, 30, 1, frame_id + 2,
            fault_mode="mixed", fault_frame_index=frame_id, mix_alpha=0.30,
        )
        with open(seq_path, "rb") as f:
            raw = f.read()
    hdr = stamp_live.VPVSEQ_HEADER_STRUCT.unpack_from(raw, 0)
    ft_off = hdr[6]
    rec = stamp_live.VPVSEQ_FRAME_STRUCT.unpack_from(raw, ft_off + frame_id * 64)
    p_off, p_bytes, _, w, h = rec[0], rec[1], rec[2], rec[3], rec[4]
    bgra = raw[p_off : p_off + p_bytes]
    luma = array.array("H", (0,)) * (w * h)
    for px in range(w * h):
        b = bgra[px * 4]
        g = bgra[px * 4 + 1]
        r = bgra[px * 4 + 2]
        y8 = int(round(0.2126 * r + 0.7152 * g + 0.0722 * b))
        luma[px] = (y8 << 2) | (y8 >> 6)
    return stamp_live.CapturedOutputFrame(
        present_qpc=0,
        frame_generation=1,
        source_sequence=frame_id + 1,
        pathway=0,
        width=w,
        height=h,
        crop_x0=0.0,
        crop_y0=0.0,
        crop_x1=float(w),
        crop_y1=float(h),
        src_width=w,
        src_height=h,
        luma_bits=10,
        luma=luma,
    )


def _retime(frames, qpc_freq: int = 10_000_000, fps: int = 30):
    step = qpc_freq // fps
    qpc = 1_000_000_000
    out = []
    for fr in frames:
        out.append(dataclasses.replace(fr, present_qpc=qpc))
        qpc += step
    return out


def _write_vpvocap1(path: str, qpc_freq: int, frames) -> None:
    with open(path, "wb") as out:
        out.write(stamp_live.VPVOCAP_FILE_HEADER_STRUCT.pack(stamp_live.VPVOCAP_MAGIC, 1, 24, qpc_freq))
        for fr in frames:
            fh = stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                fr.present_qpc,
                fr.frame_generation,
                fr.source_sequence,
                fr.pathway,
                fr.width,
                fr.height,
                fr.crop_x0,
                fr.crop_y0,
                fr.crop_x1,
                fr.crop_y1,
                fr.src_width,
                fr.src_height,
                fr.luma_bits,
                len(fr.luma) * 2,
                0,
            )
            out.write(fh)
            out.write(fr.luma.tobytes())


def _make_run_result(**overrides) -> lifecycle.RunResult:
    base = dict(
        pid=123,
        exit_code=0,
        closed_method="wm_close(posted=1)",
        close_posted=1,
        hung=False,
        marker_found=True,
        window_titles=["VideoProcessor [VIRTUAL CAPTURE]"],
        log_offset_start=0,
        log_offset_end=100,
        log_delta_bytes=100,
        capture_running=True,
        frames_shown=95,
        present_summaries=[],
        gpu_adapter="NVIDIA GeForce RTX 3050 Ti",
        player_dropped_total=0,
        backlog_recovery_events=0,
        render_stall_count=0,
        max_render_cycle_ms=8.0,
        hard_overflow_hits=[],
        vc_delivered=100,
        vc_achieved_fps=60.0,
        vc_expected_fps=60.0,
        vc_window_s=2.0,
        vc_behind_frames=0,
        vc_max_held_buffers=12,
        vc_ring_size=32,
        output_capture_closed_count=0,
        output_capture_frames=0,
        output_capture_errors=0,
        new_crash_files=[],
        idcancel_routed=False,
        max_renderer_generation=1,
        renderer_generations_seen=[1],
        extra_restarts=0,
        build_identity={"ok": True, "issues": []},
        pool_exhausted_hits=[],
        delivery_fault_hits=[],
        restart_hits=[],
        live_config_hits=[],
        fallback_hits=[],
        keyboard_close_hits=[],
        duration_sec=5.0,
        clean_shutdown_complete=True,
        summary_has_accounting=True,
        summary_dropped_total=0,
        summary_queue_depth=0,
        summary_repeated_frames=0,
        summary_scene_repeats=0,
        backlog_recovery_drops=0,
        held_backlog_shed_events=0,
        held_backlog_shed_frames=0,
        fatal_error_dialogs=[],
        fatal_error_log_hits=[],
        startup_steady={
            "split_basis": "first_live_frame_reveal+1.00s",
            "startup": {"time_to_first_picture_ms": 500.0, "shader_compile_events": 0, "max_stall_ms": 0.0, "drops": 0},
            "steady": {"duration_sec": 3.0, "max_stall_ms": 0.0, "stall_count": 0, "drops": 0, "shader_compile_events": 0},
        },
    )
    base.update(overrides)
    return lifecycle.RunResult(**base)


class _DummyProc:
    pid = 9999
    returncode = 0


class Finding1ColdCacheCopyPasteTests(unittest.TestCase):
    def _run_scenario_with_mocks(self, scenario_fn, shader_compile_events: int, extra_args=None):
        with tempfile.TemporaryDirectory() as td:
            vc_cfg = os.path.join(td, "vc.json")
            with open(vc_cfg, "w", encoding="utf-8") as f:
                json.dump({"width": 640, "height": 360, "fps_num": 30, "fps_den": 1}, f)
            vp_log = os.path.join(td, "vp.log")
            with open(vp_log, "w", encoding="utf-8") as f:
                f.write("")
            args = lifecycle.parse_args(
                ["--exe", "VideoProcessor.exe", "--vp-log", vp_log, "--cfg-path", os.path.join(td, "vpv.cfg"),
                 "--virtual-capture-cfg", vc_cfg] + (extra_args or [])
            )
            seen_cache_dirs = []

            def fake_launch(*l_args, **l_kwargs):
                seen_cache_dirs.append(l_kwargs.get("shader_cache_dir"))
                return _DummyProc()

            res = _make_run_result(
                vc_ring_size=32,
                vc_max_held_buffers=10,
                startup_steady={
                    "split_basis": "first_live_frame_reveal+1.00s",
                    "startup": {"time_to_first_picture_ms": 800.0, "shader_compile_events": shader_compile_events, "max_stall_ms": 0.0, "drops": 0},
                    "steady": {"duration_sec": 25.0, "max_stall_ms": 0.0, "stall_count": 0, "drops": 0, "shader_compile_events": 0},
                },
            )
            with mock.patch.object(lifecycle, "launch_exe", side_effect=fake_launch), \
                 mock.patch.object(lifecycle, "wait_for_proof_of_life", return_value=(True, ["VideoProcessor [VIRTUAL CAPTURE]"])), \
                 mock.patch.object(lifecycle, "sleep_watching_for_fatal"), \
                 mock.patch.object(lifecycle, "close_pid_gracefully", return_value=("wm_close(posted=1)", False, 1)), \
                 mock.patch.object(lifecycle, "collect_run_result", return_value=(res, "")), \
                 mock.patch.object(lifecycle, "check_common_run_health", return_value=[]), \
                 mock.patch.object(lifecycle, "check_proof_of_life_assertions", return_value=[]), \
                 mock.patch.object(lifecycle, "check_drop_and_rate_health", return_value=([], False, [])):
                out = scenario_fn(args)
            return out, seen_cache_dirs

    def test_1e_warm_cache_accepts_zero_cold_compiles(self):
        out, seen = self._run_scenario_with_mocks(lifecycle.scenario_1e_laptop_holdable_zero_drop, shader_compile_events=0)
        self.assertIsNone(seen[0], "1e must remain a warm-cache leg (no empty shader_cache_dir)")
        self.assertEqual(out["status"], lifecycle.STATUS_PASS, f"1e wrongly failed on warm cache: {out['failures']}")

    def test_1d_still_enforces_cold_cache_compile(self):
        out_fail, seen_fail = self._run_scenario_with_mocks(lifecycle.scenario_1d_magewell_4k_buffer_limit, shader_compile_events=0)
        self.assertTrue(seen_fail[0], "1d must pass an empty shader_cache_dir")
        self.assertEqual(out_fail["status"], lifecycle.STATUS_FAIL)
        self.assertTrue(any("COLD CACHE FAILED (1d)" in f for f in out_fail["failures"]), out_fail["failures"])

        out_ok, _ = self._run_scenario_with_mocks(lifecycle.scenario_1d_magewell_4k_buffer_limit, shader_compile_events=3)
        self.assertEqual(out_ok["status"], lifecycle.STATUS_PASS, out_ok["failures"])

    def test_1g_still_enforces_cold_cache_compile(self):
        out_fail, seen_fail = self._run_scenario_with_mocks(lifecycle.scenario_1g_empty_shader_cache_cold_start, shader_compile_events=0)
        self.assertTrue(seen_fail[0], "1g must pass an empty shader_cache_dir")
        self.assertEqual(out_fail["status"], lifecycle.STATUS_FAIL)
        self.assertTrue(any("COLD CACHE FAILED" in f for f in out_fail["failures"]), out_fail["failures"])

        out_ok, _ = self._run_scenario_with_mocks(lifecycle.scenario_1g_empty_shader_cache_cold_start, shader_compile_events=2)
        self.assertEqual(out_ok["status"], lifecycle.STATUS_PASS, out_ok["failures"])

    def test_parse_proof_of_life_counts_cold_vs_warm_cache_compiles(self):
        warm_log = (
            "libplacebo persistent shader cache loaded: 42 objects, 12345 bytes\n"
            "Using cached DXBC shaders\n"
        )
        cold_log = (
            "Shader compile while playing: +3 objects at source seq 1 (stage: render_image pass 'tone map' x 1)\n"
            "Shader compile between frames: +1 objects before source seq 2 (stage: preview)\n"
        )
        pol_warm = lifecycle.parse_proof_of_life(warm_log)
        pol_cold = lifecycle.parse_proof_of_life(cold_log)
        self.assertEqual(pol_warm["startup_steady"]["startup"]["shader_compile_events"], 0)
        self.assertEqual(pol_cold["startup_steady"]["startup"]["shader_compile_events"], 2)


class Finding2OcclusionParityTests(unittest.TestCase):
    def setUp(self):
        self.layout = stamp_live.make_stamp_layout(640, 360)
        assert self.layout is not None
        self.u = self.layout.u_px  # 4
        self.copy = self.layout.copy_a  # 72 x 28 = 2016 px

    def test_sync_row_sliver_not_excused_and_exact_10_percent_boundary(self):
        # M7 / R4: sync row = 16 data cols x 1 row = 64 x 4 = 256 px.
        # 1u x 1u = 4 x 4 = 16 px (6.25% of sync row < 10%) MUST NOT be excused.
        tiny_sliver = stamp_live.Rect(self.copy.x + self.u, self.copy.y, self.u, self.u)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [tiny_sliver]))

        # Exact numerator-1 vs numerator boundary on sync row (25/256 = 9.766% < 10%; 26/256 = 10.156% >= 10%).
        sync_25 = [
            stamp_live.Rect(self.copy.x + self.u, self.copy.y, 6, 4),       # 24
            stamp_live.Rect(self.copy.x + self.u + 6, self.copy.y, 1, 1),   # +1 = 25
        ]
        sync_26 = [
            stamp_live.Rect(self.copy.x + self.u, self.copy.y, 6, 4),       # 24
            stamp_live.Rect(self.copy.x + self.u + 6, self.copy.y, 2, 1),   # +2 = 26
        ]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, sync_25))
        self.assertTrue(stamp_live._is_substantially_occluded(self.copy, self.u, sync_26))

    def test_entire_sync_row_excused(self):
        # M7 / R4: Full row 0 covers 100% of the alternating sync bar (>= 10%) -> IS excused.
        row0 = stamp_live.Rect(self.copy.x, self.copy.y, self.copy.w, self.u)
        self.assertTrue(stamp_live._is_substantially_occluded(self.copy, self.u, [row0]))

    def test_decoder_sync_row_occlusion_parity(self):
        _, frames = _make_clean_frames(count=4)
        fr = frames[2]
        luma_mod = array.array("H", fr.luma)
        for y in range(self.copy.y, self.copy.y + self.u):
            for x in range(self.copy.x, self.copy.x + self.copy.w):
                luma_mod[y * fr.width + x] = 0
        damaged = dataclasses.replace(fr, luma=luma_mod)

        # Negative control: 1u x 1u (6.25% of sync row) must NOT excuse damaged sync bar.
        tiny_panel = stamp_live.Rect(self.copy.x + self.u, self.copy.y, self.u, self.u)
        dec_tiny = stamp_live.decode_dual_stamp_from_output(damaged, 640, 360, manifest_src_boxes=[tiny_panel])
        self.assertEqual(dec_tiny.status, "FaultUnoccludedDrop", f"sync < 10% sliver must NOT be excused: {dec_tiny.status}")

        # Full sync row (>= 10% of sync row) IS excused via R4 sync_sub.
        sync_panel = stamp_live.Rect(self.copy.x, self.copy.y, self.copy.w, self.u)
        dec_full = stamp_live.decode_dual_stamp_from_output(damaged, 640, 360, manifest_src_boxes=[sync_panel])
        self.assertEqual(dec_full.status, "OkCopyB_A_Occluded", f"full sync row must be excused: {dec_full.status}")

    def test_exact_box_and_payload_thresholds_with_sync_sub_restored(self):
        # Test exact 153 vs 154 px payload boundary first (payload = 64*24 = 1536 px; 153/1536 < 0.10, 154/1536 >= 0.10).
        px_153 = [
            stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 15, 10),  # 150
            stamp_live.Rect(self.copy.x + self.u + 15, self.copy.y + self.u, 3, 1),  # +3 = 153
        ]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, px_153))
        px_154 = [
            stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 15, 10),  # 150
            stamp_live.Rect(self.copy.x + self.u + 15, self.copy.y + self.u, 4, 1),  # +4 = 154
        ]
        self.assertTrue(stamp_live._is_substantially_occluded(self.copy, self.u, px_154))

        # Non-sync-row quiet borders around copy_a (72x28 = 2016 px; 25% = 504 px):
        # Left quiet column (4x28 = 112 px) + right quiet column (4x28 = 112 px) = 224 px (0 sync, 0 payload).
        # With R4 sync_sub restored, max unexcused pixels across copy_a is:
        #   224 (quiet borders) + 25 (max unexcused sync < 25.6) + 153 (max unexcused payload < 153.6) = 402 px < 504.
        non_sync_borders = [
            stamp_live.Rect(self.copy.x, self.copy.y, self.u, self.copy.h),
            stamp_live.Rect(self.copy.x + self.copy.w - self.u, self.copy.y, self.u, self.copy.h),
        ]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, non_sync_borders))

        max_unexcused_402 = non_sync_borders + [
            stamp_live.Rect(self.copy.x + self.u, self.copy.y, 25, 1),               # 25 px sync (< 10%)
            stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 64, 2),      # 128 px payload
            stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u + 2, 25, 1),  # +25 = 153 px payload (< 10%)
        ]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, max_unexcused_402))
        # Exact +1 px into sync triggers sync_sub; exact +1 px into payload triggers data_sub.
        self.assertTrue(stamp_live._is_substantially_occluded(
            self.copy, self.u,
            max_unexcused_402 + [stamp_live.Rect(self.copy.x + self.u + 25, self.copy.y, 1, 1)],
        ))
        self.assertTrue(stamp_live._is_substantially_occluded(
            self.copy, self.u,
            max_unexcused_402 + [stamp_live.Rect(self.copy.x + self.u + 25, self.copy.y + self.u + 2, 1, 1)],
        ))
        # Exact 25% box area (18 x 28 = 504 px) IS excused.
        exact_box_504 = [stamp_live.Rect(self.copy.x, self.copy.y, 18, self.copy.h)]
        self.assertTrue(stamp_live._is_substantially_occluded(self.copy, self.u, exact_box_504))

    def test_duplicate_manifest_boxes_not_double_counted(self):
        # 100 px inside payload (< 10% of 1536 and < 25% of 2016); repeating it 5 times must still be False.
        one = stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 10, 10)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [one] * 5))
        # 20 px inside sync row (< 10% of 256); repeating it 5 times must still be False.
        sync_one = stamp_live.Rect(self.copy.x + self.u, self.copy.y, 5, 4)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [sync_one] * 5))


class Finding3RepeatAcrossUnreadableTests(unittest.TestCase):
    def setUp(self):
        self.qpc_freq, self.base_frames = _make_clean_frames(count=20)

    def test_repeat_after_blank_reports_both_faults(self):
        # [0..9, BLANK, 9, 10..15]
        seq = self.base_frames[:10] + [_blank_frame(self.base_frames[10]), self.base_frames[9]] + self.base_frames[10:16]
        seq = _retime(seq, self.qpc_freq)
        rep = stamp_live.check_captured_output_sequence(self.qpc_freq, seq, 30.0, 640, 360, min_decoded=10)
        self.assertIn("DecodeFailure", rep["fault_kinds"])
        self.assertIn("UnexpectedRepeat", rep["fault_kinds"], f"masked repeat after blank: {rep['faults_all']}")
        self.assertEqual(rep["counts"]["unexpected_repeat"], 1)

    def test_repeat_after_mixed_reports_both_faults(self):
        mixed = _mixed_frame_at(10)
        seq = self.base_frames[:10] + [mixed, self.base_frames[9]] + self.base_frames[10:16]
        seq = _retime(seq, self.qpc_freq)
        rep = stamp_live.check_captured_output_sequence(self.qpc_freq, seq, 30.0, 640, 360, min_decoded=10)
        self.assertIn("MixedFrame", rep["fault_kinds"])
        self.assertIn("UnexpectedRepeat", rep["fault_kinds"], f"masked repeat after mixed: {rep['faults_all']}")
        self.assertEqual(rep["counts"]["unexpected_repeat"], 1)

    def test_normal_progression_after_blank_only_decode_failure(self):
        # [0..9, BLANK, 11..16] — readable IDs match expected_step=2, so NO drop and NO repeat.
        seq = self.base_frames[:10] + [_blank_frame(self.base_frames[10])] + self.base_frames[11:17]
        seq = _retime(seq, self.qpc_freq)
        rep = stamp_live.check_captured_output_sequence(self.qpc_freq, seq, 30.0, 640, 360, min_decoded=10)
        self.assertEqual(rep["fault_kinds"], ["DecodeFailure"], rep["faults_all"])
        self.assertEqual(rep["counts"]["dropped"], 0)
        self.assertEqual(rep["counts"]["unexpected_repeat"], 0)

    def test_repeat_across_multiple_blanks_and_frozen_streak(self):
        # [0..9, BLANK, BLANK, 9, 10..15]
        seq = self.base_frames[:10] + [_blank_frame(self.base_frames[10]), _blank_frame(self.base_frames[11]), self.base_frames[9]] + self.base_frames[10:16]
        seq = _retime(seq, self.qpc_freq)
        rep = stamp_live.check_captured_output_sequence(self.qpc_freq, seq, 30.0, 640, 360, min_decoded=10)
        self.assertEqual(rep["counts"]["decode_failure"], 2)
        self.assertEqual(rep["counts"]["unexpected_repeat"], 1, rep["faults_all"])

        # [0..9, BLANK, 9, BLANK, 9, 10..15] -> 2 repeats => Frozen!
        seq_fz = (
            self.base_frames[:10]
            + [_blank_frame(self.base_frames[10]), self.base_frames[9], _blank_frame(self.base_frames[11]), self.base_frames[9]]
            + self.base_frames[10:16]
        )
        seq_fz = _retime(seq_fz, self.qpc_freq)
        rep_fz = stamp_live.check_captured_output_sequence(self.qpc_freq, seq_fz, 30.0, 640, 360, min_decoded=10)
        self.assertEqual(rep_fz["counts"]["unexpected_repeat"], 2, rep_fz["faults_all"])
        self.assertEqual(rep_fz["counts"]["frozen"], 1, rep_fz["faults_all"])

    def test_drop_after_repeated_id_following_blank_not_excused(self):
        # [0..9, BLANK, 9, 11, 12..17] -> unreadable_since_prev_valid MUST reset after repeated 9 so 11 flags missing 10!
        seq = self.base_frames[:10] + [_blank_frame(self.base_frames[10]), self.base_frames[9]] + self.base_frames[11:18]
        seq = _retime(seq, self.qpc_freq)
        rep = stamp_live.check_captured_output_sequence(self.qpc_freq, seq, 30.0, 640, 360, min_decoded=10)
        self.assertIn("DecodeFailure", rep["fault_kinds"])
        self.assertIn("UnexpectedRepeat", rep["fault_kinds"])
        self.assertIn("DroppedFrame", rep["fault_kinds"], f"drop after repeat+blank was excused: {rep['faults_all']}")
        self.assertEqual(rep["counts"]["dropped"], 1)

    def test_leading_blank_and_backward_jump_after_blank(self):
        # [BLANK, 9, 10..19]
        seq_lead = [_blank_frame(self.base_frames[0])] + self.base_frames[9:20]
        seq_lead = _retime(seq_lead, self.qpc_freq)
        rep_lead = stamp_live.check_captured_output_sequence(self.qpc_freq, seq_lead, 30.0, 640, 360, min_decoded=10)
        self.assertTrue(rep_lead["passed"], rep_lead["faults_all"])

        # [0..9, BLANK, 8, 9..15]
        seq_back = self.base_frames[:10] + [_blank_frame(self.base_frames[10]), self.base_frames[8]] + self.base_frames[9:16]
        seq_back = _retime(seq_back, self.qpc_freq)
        rep_back = stamp_live.check_captured_output_sequence(self.qpc_freq, seq_back, 30.0, 640, 360, min_decoded=10)
        self.assertIn("DecodeFailure", rep_back["fault_kinds"])
        self.assertIn("SwappedOrder", rep_back["fault_kinds"])
        self.assertEqual(rep_back["counts"]["unexpected_repeat"], 0)


class Finding4FaultLegStrictnessTests(unittest.TestCase):
    def test_partial_hit_rejected_for_all_four_legs(self):
        cases = [
            ("neg_frozen_frame", {"decoded_ids": list(range(10, 40)), "faults_all": [{"kind": "Frozen", "frame_id": 18}]}, [18, 36]),
            ("neg_dropped_frame", {"decoded_ids": [10, 12, 22, 24], "faults_all": [{"kind": "DroppedFrame", "missing_frame_ids": [11]}]}, [11, 23]),
            ("neg_mixed_frame", {"decoded_ids": [10, 12, 22, 24], "faults_all": [{"kind": "MixedFrame", "inferred_frame_id": 11}]}, [11, 23]),
            ("neg_late_frame", {"decoded_ids": list(range(10, 30)), "faults_all": [{"kind": "LateFrame", "frame_id": 11}]}, [11, 23]),
        ]
        for leg, summary, injected in cases:
            ok, errs, _ = lifecycle.verify_fault_leg_exact_frames(leg, summary, injected)
            self.assertFalse(ok, f"{leg} wrongly accepted partial hit: {errs}")

    def test_full_hit_passes_including_frozen_accompanying_repeats(self):
        cases = [
            (
                "neg_frozen_frame",
                {
                    "decoded_ids": list(range(10, 40)),
                    "faults_all": [
                        {"kind": "UnexpectedRepeat", "frame_id": 18},
                        {"kind": "UnexpectedRepeat", "frame_id": 18},
                        {"kind": "Frozen", "frame_id": 18},
                        {"kind": "UnexpectedRepeat", "frame_id": 36},
                        {"kind": "UnexpectedRepeat", "frame_id": 36},
                        {"kind": "Frozen", "frame_id": 36},
                    ],
                },
                [18, 36],
            ),
            (
                "neg_dropped_frame",
                {
                    "decoded_ids": [10, 12, 22, 24],
                    "faults_all": [
                        {"kind": "DroppedFrame", "missing_frame_ids": [11]},
                        {"kind": "DroppedFrame", "missing_frame_ids": [23]},
                    ],
                },
                [11, 23],
            ),
            (
                "neg_mixed_frame",
                {
                    "decoded_ids": [10, 12, 22, 24],
                    "faults_all": [
                        {"kind": "MixedFrame", "inferred_frame_id": 11},
                        {"kind": "MixedFrame", "inferred_frame_id": 23},
                    ],
                },
                [11, 23],
            ),
            (
                "neg_late_frame",
                {
                    "decoded_ids": list(range(10, 30)),
                    "faults_all": [
                        {"kind": "LateFrame", "frame_id": 11},
                        {"kind": "LateFrame", "frame_id": 23},
                    ],
                },
                [11, 23],
            ),
        ]
        for leg, summary, injected in cases:
            ok, errs, _ = lifecycle.verify_fault_leg_exact_frames(leg, summary, injected)
            self.assertTrue(ok, f"{leg} should pass on full exact hit: {errs}")

    def test_cross_kind_unexpected_faults_fail_every_leg(self):
        cross_faults = [
            {"kind": "DecodeFailure", "slot": 5, "detail": "blank"},
            {"kind": "DroppedFrame", "missing_frame_ids": [15]},
            {"kind": "LateFrame", "frame_id": 15},
            {"kind": "MixedFrame", "inferred_frame_id": 15},
            {"kind": "UnexpectedRepeat", "frame_id": 15},
            {"kind": "SwappedOrder", "frame_id": 15},
        ]
        for extra in cross_faults:
            if extra["kind"] != "Frozen":
                ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                    "neg_frozen_frame",
                    {"decoded_ids": list(range(10, 30)), "faults_all": [{"kind": "Frozen", "frame_id": 18}, extra]},
                    [18],
                )
                self.assertFalse(ok, f"neg_frozen_frame allowed cross-fault {extra}")
            if extra["kind"] != "DroppedFrame":
                ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                    "neg_dropped_frame",
                    {"decoded_ids": [10, 12, 20], "faults_all": [{"kind": "DroppedFrame", "missing_frame_ids": [11]}, extra]},
                    [11],
                )
                self.assertFalse(ok, f"neg_dropped_frame allowed cross-fault {extra}")
            if extra["kind"] != "MixedFrame":
                ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                    "neg_mixed_frame",
                    {"decoded_ids": [10, 12, 20], "faults_all": [{"kind": "MixedFrame", "inferred_frame_id": 11}, extra]},
                    [11],
                )
                self.assertFalse(ok, f"neg_mixed_frame allowed cross-fault {extra}")
            if extra["kind"] != "LateFrame":
                ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                    "neg_late_frame",
                    {"decoded_ids": list(range(10, 25)), "faults_all": [{"kind": "LateFrame", "frame_id": 11}, extra]},
                    [11],
                )
                self.assertFalse(ok, f"neg_late_frame allowed cross-fault {extra}")


class Finding5AccountingCompileAndGenTests(unittest.TestCase):
    def test_multi_gen_queue_depth_summed_not_max_gen(self):
        log = (
            "SoakV3PresentSummary: presented_frames=50 pathway=vpv generation=1 dropped_total=2 queue_depth=4 repeated_frames=1 scene_repeats=0\n"
            "SoakV3PresentSummary: presented_frames=45 pathway=vpv generation=2 dropped_total=3 queue_depth=2 repeated_frames=1 scene_repeats=0\n"
        )
        pol = lifecycle.parse_proof_of_life(log)
        # gen1: 49 unique + 2 dropped + 4 queued = 55; gen2: 44 unique + 3 dropped + 2 queued = 49; total = 104
        self.assertEqual(pol["summary_queue_depth"], 6, f"must sum queue_depth across gens, got {pol['summary_queue_depth']}")
        res = _make_run_result(
            frames_shown=pol["frames_shown"],
            present_summaries=pol["present_summaries"],
            summary_dropped_total=pol["summary_dropped_total"],
            summary_queue_depth=pol["summary_queue_depth"],
            summary_repeated_frames=pol["summary_repeated_frames"],
            vc_delivered=104,
        )
        self.assertEqual(lifecycle.check_delivery_accounting(res), [])

    def test_ingress_rejected_recovered_reconciled_explicitly(self):
        log = (
            "Capture frame ingress rejected: ordinal=1 streak=1 counter=10 timing_timestamp=1 capture_timestamp=1 reason=awaiting-state-ack latest_change_class=format published=2 required=2 acknowledged=1 admission=1\n"
            "Capture frame ingress recovered: rejected=4 first_counter=10 last_counter=13 total_rejected=4\n"
            "SoakV3PresentSummary: presented_frames=95 pathway=vpv generation=1 dropped_total=5 queue_depth=8 repeated_frames=2 scene_repeats=0\n"
        )
        pol = lifecycle.parse_proof_of_life(log)
        self.assertEqual(pol.get("ingress_rejected_total"), 4, pol)
        self.assertEqual(pol.get("ingress_rejected_open_streak"), 0, pol)
        # 93 unique + 5 dropped + 8 queued + 4 ingress_rejected = 110
        res_ok = _make_run_result(
            frames_shown=95,
            present_summaries=pol["present_summaries"],
            summary_dropped_total=5,
            summary_queue_depth=8,
            summary_repeated_frames=2,
            ingress_rejected_total=pol["ingress_rejected_total"],
            vc_delivered=110,
        )
        # M9: Default cap=0 MUST FAIL when ingress_rejected_total=4 (prevents silent drop absorption).
        errs_default = lifecycle.check_delivery_accounting(res_ok)
        self.assertTrue(any("ingress_rejected_total=4 exceeded cap 0" in e for e in errs_default), errs_default)
        # Explicit cap=4 reconciles cleanly.
        self.assertEqual(lifecycle.check_delivery_accounting(res_ok, max_allowed_ingress_rejects=4), [])
        # ingress_rejected_total=5 with cap=4 MUST FAIL.
        res_over = dataclasses.replace(res_ok, ingress_rejected_total=5, vc_delivered=111)
        errs_over = lifecycle.check_delivery_accounting(res_over, max_allowed_ingress_rejects=4)
        self.assertTrue(any("ingress_rejected_total=5 exceeded cap 4" in e for e in errs_over), errs_over)
        # Unrecovered open streak MUST FAIL even when total <= cap.
        res_open = dataclasses.replace(res_ok, ingress_rejected_open_streak=2)
        errs_open = lifecycle.check_delivery_accounting(res_open, max_allowed_ingress_rejects=4)
        self.assertTrue(any("unrecovered !ingressLease rejection streak open" in e for e in errs_open), errs_open)
        rate_hard, _, _ = lifecycle.check_drop_and_rate_health(res_open, 0.05)
        self.assertTrue(any("unrecovered !ingressLease rejection streak open" in e for e in rate_hard), rate_hard)
        # Unexplained deficit MUST still fail!
        res_bad = dataclasses.replace(res_ok, vc_delivered=112)
        errs = lifecycle.check_delivery_accounting(res_bad, max_allowed_ingress_rejects=4)
        self.assertTrue(any("accounting mismatch" in e for e in errs), errs)

    def test_enhanced_logging_disabled_fails_common_health(self):
        pol_off = lifecycle.parse_proof_of_life("Startup diagnostics: enhanced_logging=0\n")
        pol_on = lifecycle.parse_proof_of_life("Startup diagnostics: enhanced_logging=1\n")
        self.assertIs(pol_off["enhanced_logging_enabled"], False)
        self.assertIs(pol_on["enhanced_logging_enabled"], True)

        args = lifecycle.parse_args(["--exe", "VideoProcessor.exe", "--vp-log", "vp.log", "--cfg-path", "vpv.cfg"])
        res_off = _make_run_result(enhanced_logging_enabled=False)
        errs = lifecycle.check_common_run_health(res_off, args)
        self.assertTrue(any("enhanced logging is DISABLED" in e for e in errs), errs)
        res_on = _make_run_result(enhanced_logging_enabled=True)
        errs_on = lifecycle.check_common_run_health(res_on, args)
        self.assertFalse(any("enhanced logging is DISABLED" in e for e in errs_on), errs_on)

    def test_shader_compile_rx_positive_and_negative(self):
        positives = [
            "Shader compile while playing: +3 objects at source seq 1 (stage: render_image pass 'tone map' x 1)",
            "Shader compile between frames: +1 objects before source seq 2 (stage: preview)",
            "Shader compile while playing: further events are counted, not logged (5 so far)",
            "translating GLSL to SPIR-V",
            "translating HLSL to DXBC",
        ]
        negatives = [
            "Using cached DXBC shader",
            "Using cached DXBC shaders",
            "D3DCompiler version: 10.0.22621.1",
            "libplacebo persistent shader cache loaded: 42 objects, 12345 bytes",
            "libplacebo persistent shader cache saved: 42 objects, 12345 bytes",
            "libplacebo renderer reset: new queue generation; shader cache retained",
            "Re-base warm-up: 1920x1080 already satisfied by shader cache; skipping background compile",
            "UI-originated control changes never wait behind shader compilation",
            "Shader compile while playing: +0 objects at source seq 1 (stage: none)",
            "Shader rule aspect ratio changed; restarting renderer to renegotiate media type",
            "pl_cache_objects: 42",
        ]
        for line in positives:
            self.assertTrue(bool(lifecycle.SHADER_COMPILE_RX.search(line)), f"should match real compile: {line!r}")
        for line in negatives:
            self.assertFalse(bool(lifecycle.SHADER_COMPILE_RX.search(line)), f"false positive match: {line!r}")

    def test_gen_output_capture_session_discovery_and_concat(self):
        qpc_freq, frames = _make_clean_frames(count=6)
        with tempfile.TemporaryDirectory() as td:
            base = os.path.join(td, "clean_stamped_live.vpvocap1")
            g1 = base + ".gen1"
            g2 = base + ".gen2"
            g10 = base + ".gen10"
            _write_vpvocap1(base, qpc_freq, frames[:2])
            _write_vpvocap1(g1, qpc_freq, frames[2:4])
            _write_vpvocap1(g2, qpc_freq, frames[4:5])
            _write_vpvocap1(g10, qpc_freq, frames[5:6])
            # Unrelated sibling should be ignored.
            with open(base + ".genX", "wb") as f:
                f.write(b"junk")

            found = lifecycle.discover_output_capture_sessions(base)
            self.assertEqual(found, [base, g1, g2, g10], f"wrong numeric order: {found}")
            qf_out, combined, used = lifecycle.read_vpvocap1_sessions(base)
            self.assertEqual(qf_out, qpc_freq)
            self.assertEqual(len(combined), 6)
            self.assertEqual(used, [base, g1, g2, g10])

            # Missing base (only .gen1 present) still works.
            os.unlink(base)
            found_no_base = lifecycle.discover_output_capture_sessions(base)
            self.assertEqual(found_no_base, [g1, g2, g10])


class RealChainedFaultLegE2ETests(unittest.TestCase):
    """M20 + M1 + M2 + M3: Real end-to-end chain:
    write_stamped_vpvseq -> decode frames -> check_captured_output_sequence -> verify_fault_leg_exact_frames."""

    def test_neg_frozen_frame_real_chain_and_negative_controls(self):
        fps = 30
        frame_count = 45
        freeze_repeat_count = 3
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "neg_frozen.vpvseq")
            meta = stamp_live.write_stamped_vpvseq(
                seq_path, 640, 360, fps, 1, frame_count,
                fault_mode="frozen", fault_every_n=18, freeze_repeat_count=freeze_repeat_count,
            )
            qpc_freq, frames = _read_vpvseq_as_captured_frames(seq_path, fps=fps)

        injected = list(meta["injected_indices"])
        self.assertEqual(injected, [18, 36])
        summary = stamp_live.check_captured_output_sequence(
            qpc_freq, frames, float(fps), 640, 360, min_decoded=12
        )
        self.assertFalse(summary["passed"])
        # Exact real-chain assertion: 18 -> 18 -> 18 -> 18 -> 22 produces Frozen(18), UnexpectedRepeat(18),
        # and DroppedFrame([19, 20, 21]).
        self.assertTrue(any(f.get("kind") == "Frozen" and f.get("frame_id") == 18 for f in summary["faults_all"]))
        self.assertTrue(any(f.get("kind") == "UnexpectedRepeat" and f.get("frame_id") == 18 for f in summary["faults_all"]))
        self.assertTrue(
            any(f.get("kind") == "DroppedFrame" and f.get("missing_frame_ids") == [19, 20, 21] for f in summary["faults_all"]),
            summary["faults_all"],
        )
        ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
            "neg_frozen_frame", summary, injected,
            freeze_repeat_count=freeze_repeat_count, expected_fps=float(fps),
        )
        self.assertTrue(ok, f"neg_frozen_frame real chain must PASS: {errs} / {detail}")
        self.assertIn([19, 20, 21], detail["frozen_drop_matched_ids"])

        # Negative controls: extra dropped ID, subset, and non-injected DroppedFrame([30]) MUST FAIL.
        for bad_missing in ([19, 20, 21, 22], [19, 20], [30]):
            bad_summary = dict(summary)
            bad_summary["faults_all"] = list(summary["faults_all"]) + [
                {"kind": "DroppedFrame", "prev_frame_id": 18, "missing_frame_ids": bad_missing}
            ]
            bad_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                "neg_frozen_frame", bad_summary, injected,
                freeze_repeat_count=freeze_repeat_count, expected_fps=float(fps),
            )
            self.assertFalse(bad_ok, f"neg_frozen_frame must reject unexpected drop {bad_missing}")

    def test_neg_dropped_frame_real_chain_and_negative_control(self):
        fps = 30
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "clean_for_drop.vpvseq")
            stamp_live.write_stamped_vpvseq(seq_path, 640, 360, fps, 1, 48, fault_mode="clean")
            qpc_freq, clean = _read_vpvseq_as_captured_frames(seq_path, fps=fps)

        drop_ids = [12, 24, 36]
        kept = _retime([fr for i, fr in enumerate(clean) if i not in drop_ids], qpc_freq=qpc_freq, fps=fps)
        summary = stamp_live.check_captured_output_sequence(
            qpc_freq, kept, float(fps), 640, 360, min_decoded=12
        )
        self.assertFalse(summary["passed"])
        ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
            "neg_dropped_frame", summary, drop_ids, expected_fps=float(fps)
        )
        self.assertTrue(ok, f"neg_dropped_frame real chain must PASS: {errs} / {detail}")

        # Negative control: unexpected drop at non-injected ID MUST FAIL.
        kept_extra = _retime([fr for i, fr in enumerate(clean) if i not in (drop_ids + [30])], qpc_freq=qpc_freq, fps=fps)
        bad_summary = stamp_live.check_captured_output_sequence(
            qpc_freq, kept_extra, float(fps), 640, 360, min_decoded=12
        )
        bad_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
            "neg_dropped_frame", bad_summary, drop_ids, expected_fps=float(fps)
        )
        self.assertFalse(bad_ok, "neg_dropped_frame must FAIL on non-injected drop ID 30")

    def test_neg_mixed_frame_real_chain_and_negative_control(self):
        fps = 30
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "neg_mixed.vpvseq")
            meta = stamp_live.write_stamped_vpvseq(
                seq_path, 640, 360, fps, 1, 45,
                fault_mode="mixed", fault_every_n=12, mix_alpha=0.30,
            )
            qpc_freq, frames = _read_vpvseq_as_captured_frames(seq_path, fps=fps)

        injected = list(meta["injected_indices"])
        self.assertEqual(injected, [12, 24, 36])
        summary = stamp_live.check_captured_output_sequence(
            qpc_freq, frames, float(fps), 640, 360, min_decoded=12
        )
        self.assertFalse(summary["passed"])
        ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
            "neg_mixed_frame", summary, injected, expected_fps=float(fps)
        )
        self.assertTrue(ok, f"neg_mixed_frame real chain must PASS: {errs} / {detail}")

        # Negative control: missing an injected ID from expectation MUST FAIL.
        bad_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
            "neg_mixed_frame", summary, injected[:-1], expected_fps=float(fps)
        )
        self.assertFalse(bad_ok, "neg_mixed_frame must FAIL when injected set mismatches")

    def test_neg_late_frame_real_chain_2x_recovery_and_negative_controls(self):
        fps = 30
        period_ms = 1000.0 / float(fps)
        late_delay_ms = 200.0
        injected = [12]
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "clean_for_late.vpvseq")
            stamp_live.write_stamped_vpvseq(seq_path, 640, 360, fps, 1, 45, fault_mode="clean")
            qpc_freq, clean = _read_vpvseq_as_captured_frames(seq_path, fps=fps)

        # Synthesize arrival QPCs matching VirtualCaptureDevice.cpp M1 2x catch-up recovery:
        # frame 12 delayed by 200 ms; subsequent frames paced at >= 0.5 * period back to nominal +0 ms.
        def _apply_late_schedule(src_frames, permanent_drift: bool = False):
            period_ticks = qpc_freq // fps
            min_gap_ticks = max(1, period_ticks // 2)
            delay_ticks = int(round((late_delay_ms / 1000.0) * qpc_freq))
            t0 = 1_000_000_000
            prev_t = None
            out = []
            for i, fr in enumerate(src_frames):
                nominal_t = t0 + i * period_ticks
                if i in injected:
                    target_t = nominal_t + delay_ticks
                elif permanent_drift and i > injected[0]:
                    target_t = nominal_t + delay_ticks
                else:
                    target_t = nominal_t
                    if prev_t is not None:
                        target_t = max(target_t, prev_t + min_gap_ticks)
                out.append(dataclasses.replace(fr, present_qpc=target_t))
                prev_t = target_t
            return out

        late_frames = _apply_late_schedule(clean, permanent_drift=False)
        summary = stamp_live.check_captured_output_sequence(
            qpc_freq, late_frames, float(fps), 640, 360, min_decoded=12
        )
        self.assertFalse(summary["passed"])
        ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", summary, injected,
            late_delay_ms=late_delay_ms, expected_fps=float(fps),
        )
        self.assertTrue(ok, f"neg_late_frame real chain must PASS with M1 recovery tail: {errs} / {detail}")
        expected_max_tail = int(math.ceil(late_delay_ms / (0.5 * period_ms)))
        self.assertTrue(detail["recovery_tail_late_ids"], f"expected cumulative recovery tail IDs: {detail}")
        self.assertTrue(all(0 < (fid - 12) <= expected_max_tail for fid in detail["recovery_tail_late_ids"]))

        # Negative control 1: permanent drift (never catches up past recovery tail) MUST FAIL.
        drift_frames = _apply_late_schedule(clean, permanent_drift=True)
        drift_summary = stamp_live.check_captured_output_sequence(
            qpc_freq, drift_frames, float(fps), 640, 360, min_decoded=12
        )
        drift_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", drift_summary, injected,
            late_delay_ms=late_delay_ms, expected_fps=float(fps),
        )
        self.assertFalse(drift_ok, "neg_late_frame must FAIL on permanent drift past recovery tail")

        # Negative control 2: late_kind='gap' on non-injected frame MUST FAIL.
        gap_summary = dict(summary)
        gap_summary["faults_all"] = list(summary["faults_all"]) + [
            {"kind": "LateFrame", "late_kind": "gap", "frame_id": 14}
        ]
        gap_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", gap_summary, injected,
            late_delay_ms=late_delay_ms, expected_fps=float(fps),
        )
        self.assertFalse(gap_ok, "neg_late_frame must FAIL on late_kind='gap' at non-injected frame")

        # Negative control 3: cross-kind faults MUST FAIL.
        for cross in ({"kind": "DroppedFrame", "missing_frame_ids": [20]}, {"kind": "DecodeFailure", "slot": 5}):
            cross_summary = dict(summary)
            cross_summary["faults_all"] = list(summary["faults_all"]) + [cross]
            cross_ok, _, _ = lifecycle.verify_fault_leg_exact_frames(
                "neg_late_frame", cross_summary, injected,
                late_delay_ms=late_delay_ms, expected_fps=float(fps),
            )
            self.assertFalse(cross_ok, f"neg_late_frame must FAIL on cross-kind fault {cross}")


class AuditRemediationRegressionTests(unittest.TestCase):
    """Red Team tests for M8, M16, M17, M19, M30, and M31."""

    def test_m8_discover_sessions_authoritative_log_excludes_stray_gen99(self):
        qpc_freq, frames = _make_clean_frames(count=4)
        with tempfile.TemporaryDirectory() as td:
            base = os.path.join(td, "leg.vpvocap1")
            g1 = base + ".gen1"
            g2 = base + ".gen2"
            g10 = base + ".gen10"
            g99 = base + ".gen99"
            for p in (base, g1, g2, g10, g99):
                _write_vpvocap1(p, qpc_freq, frames[:1])

            log_text = (
                f"SoakV3OutputCapture: closed path={base} frames_captured=1 errors=0 session=0\n"
                f"SoakV3OutputCapture: closed path={g1} frames_captured=1 errors=0 session=1\n"
            )
            found_logged = lifecycle.discover_output_capture_sessions(base, log_text=log_text)
            self.assertEqual(found_logged, [os.path.abspath(base), os.path.abspath(g1)])
            self.assertNotIn(os.path.abspath(g99), found_logged)

            # Empty log_text falls back to numeric directory discovery.
            found_offline = lifecycle.discover_output_capture_sessions(base, log_text="")
            self.assertEqual(found_offline, [base, g1, g2, g10, g99])

    def test_m16_fatal_dialog_patterns_and_sample_process_metrics(self):
        positives = [
            "Fatal error",
            "Microsoft Visual C++ Runtime Library",
            "VideoProcessor.exe has stopped working",
            "Application Error",
        ]
        for title in positives:
            low = title.lower()
            self.assertTrue(
                any(pat in low for pat in lifecycle.FATAL_DIALOG_TITLE_PATTERNS),
                f"expected fatal pattern match for {title!r}",
            )
        benign = "VideoProcessor Settings"
        self.assertFalse(
            any(pat in benign.lower() for pat in lifecycle.FATAL_DIALOG_TITLE_PATTERNS),
            "benign window title must not match fatal patterns",
        )

        with tempfile.TemporaryDirectory() as td:
            log_path = os.path.join(td, "vp.log")
            with open(log_path, "wb") as f:
                f.write(b"hello")
            m = lifecycle.sample_process_metrics(os.getpid(), vp_log_path=log_path)
            for key in ("ts", "pid", "working_set_bytes", "handle_count", "gdi_objects", "log_size_bytes", "is_iconic", "dwm_cloaked"):
                self.assertIn(key, m)
            self.assertEqual(m["pid"], os.getpid())
            self.assertEqual(m["log_size_bytes"], 5)
            if lifecycle.IS_WINDOWS:
                self.assertGreater(int(m["working_set_bytes"]), 0)
                self.assertGreater(int(m["handle_count"]), 0)

    def test_m17_vc_stats_run_token_sum_and_periodic_window_dip(self):
        log = (
            "VirtualCaptureDevice: delivery stats phase=periodic delivered=150 achieved_fps=30.000 expected_fps=30.000 window_s=5.000 missed=0 injected_drops=0 pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=4 ring_size=16 mode=synthetic run=1\n"
            "VirtualCaptureDevice: delivery stats phase=periodic delivered=280 achieved_fps=25.000 expected_fps=30.000 window_s=5.000 missed=0 injected_drops=0 pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=4 ring_size=16 mode=synthetic run=1\n"
            "VirtualCaptureDevice: delivery stats phase=complete delivered=300 achieved_fps=29.500 expected_fps=30.000 window_s=10.169 missed=0 injected_drops=0 pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=4 ring_size=16 mode=synthetic run=1\n"
            "VirtualCaptureDevice: delivery stats phase=complete delivered=120 achieved_fps=30.000 expected_fps=30.000 window_s=4.000 missed=0 injected_drops=0 pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=4 ring_size=16 mode=synthetic run=2\n"
        )
        pol = lifecycle.parse_proof_of_life(log)
        self.assertEqual(pol["vc_delivered"], 420, pol)
        self.assertEqual(pol["vc_delivered_by_run"], {"1": 300, "2": 120})
        self.assertAlmostEqual(pol["vc_min_window_fps"], 25.0, places=3)

        # Even though cumulative achieved_fps (29.5) >= 27.0 (90% of 30.0), periodic dip to 25.0 MUST FAIL!
        res = _make_run_result(
            vc_delivered=420,
            vc_achieved_fps=29.5,
            vc_expected_fps=30.0,
            vc_min_window_fps=pol["vc_min_window_fps"],
        )
        hard_errs, _, _ = lifecycle.check_drop_and_rate_health(res, 0.05)
        self.assertTrue(any("M17 feeder periodic window dip" in e for e in hard_errs), hard_errs)

        # Negative control: healthy periodic window (29.5) passes.
        res_ok = dataclasses.replace(res, vc_min_window_fps=29.5)
        hard_ok, _, _ = lifecycle.check_drop_and_rate_health(res_ok, 0.05)
        self.assertFalse(any("M17 feeder periodic window dip" in e for e in hard_ok), hard_ok)

    def test_m19_check_output_pixel_liveness(self):
        _, frames = _make_clean_frames(count=4)
        ok, errs, info = lifecycle.check_output_pixel_liveness(frames)
        self.assertTrue(ok, errs)
        self.assertGreaterEqual(info["distinct_frames"], 2)

        blacks = [_blank_frame(fr) for fr in frames]
        ok_b, errs_b, _ = lifecycle.check_output_pixel_liveness(blacks)
        self.assertFalse(ok_b)
        self.assertTrue(any("near-black" in e for e in errs_b), errs_b)

        frozen = [frames[0]] * 4
        ok_f, errs_f, _ = lifecycle.check_output_pixel_liveness(frozen)
        self.assertFalse(ok_f)
        self.assertTrue(any("distinct sampled frame hash" in e for e in errs_f), errs_f)

    def test_m30_osd_panels_to_src_rects_for_frame_respects_per_frame_crop(self):
        panels = [{"x0": 100.0, "y0": 40.0, "x1": 200.0, "y1": 140.0}]
        empty_luma = array.array("H", (0,))
        fr_full = stamp_live.CapturedOutputFrame(
            0, 1, 1, 0, 640, 360, 0.0, 0.0, 640.0, 360.0, 640, 360, 10, empty_luma
        )
        fr_crop = stamp_live.CapturedOutputFrame(
            0, 1, 2, 0, 640, 360, 50.0, 20.0, 450.0, 220.0, 640, 360, 10, empty_luma
        )
        rects_full = lifecycle.osd_panels_to_src_rects_for_frame(panels, fr_full, 640, 360)
        rects_crop = lifecycle.osd_panels_to_src_rects_for_frame(panels, fr_crop, 640, 360)
        self.assertEqual(len(rects_full), 1)
        self.assertEqual(len(rects_crop), 1)
        self.assertEqual((rects_full[0].x, rects_full[0].y, rects_full[0].w, rects_full[0].h), (100, 40, 100, 100))
        self.assertEqual((rects_crop[0].x, rects_crop[0].y, rects_crop[0].w, rects_crop[0].h), (80, 36, 160, 180))

    def test_m31_dump_vpvocap_png_bounds_and_multigen_export(self):
        self.assertEqual(dump_png.find_out_of_range_indices(5, [-1, 0, 4, 5, 99]), [-1, 5, 99])
        self.assertEqual(dump_png.find_out_of_range_indices(5, [0, 2, 4]), [])

        qpc_freq = 10_000_000
        w, h = 32, 18
        frames = [
            stamp_live.CapturedOutputFrame(
                1_000_000_000 + i * 333_333, 1, i + 1, 0, w, h,
                0.0, 0.0, float(w), float(h), w, h, 10,
                array.array("H", ((i * 200) % 1024,)) * (w * h),
            )
            for i in range(4)
        ]
        with tempfile.TemporaryDirectory() as td:
            base = os.path.join(td, "cap.vpvocap1")
            g1 = base + ".gen1"
            out_dir = os.path.join(td, "pngs")
            _write_vpvocap1(base, qpc_freq, frames[:2])
            _write_vpvocap1(g1, qpc_freq, frames[2:4])

            with self.assertRaises(IndexError):
                dump_png.export_vpvocap_frames(base, out_dir, [0, 4])
            with self.assertRaises(IndexError):
                dump_png.export_vpvocap_frames(base, out_dir, [-1])

            written = dump_png.export_vpvocap_frames(base, out_dir, [0, 3])
            self.assertEqual(len(written), 2)
            for p in written:
                self.assertTrue(os.path.isfile(p) and os.path.getsize(p) > 0)


class Bh2RegressionTests(unittest.TestCase):
    """BH2 #1, #2, #3, #4, #6, #7 regression tests."""

    def test_bh2_1_leading_late_frame_anchored_and_drain_measured(self):
        qpc_freq = 10_000_000
        fps_num, fps_den = 30, 1
        period_ms = 1000.0 / 30.0
        period_qpc = int(round(qpc_freq * fps_den / fps_num))
        w, h = 640, 360
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "clean.vpvseq")
            stamp_live.write_stamped_vpvseq(
                seq_path, width=w, height=h, fps_num=fps_num, fps_den=fps_den,
                frame_count=30, fault_mode="clean", loop_hint=False,
            )
            _, raw_frames = _read_vpvseq_as_captured_frames(seq_path, fps=fps_num, qpc_freq=qpc_freq)
            # Slot 0 (frame_id=0) starts +200 ms late, draining at 0.5*period back to 0 by frame 12.
            late_delay_ms = 200.0
            late_ticks = int(round(late_delay_ms * qpc_freq / 1000.0))
            min_gap = max(1, period_qpc // 2)
            base = 1_000_000_000
            prev = None
            timed = []
            for i, fr in enumerate(raw_frames):
                nom = base + i * period_qpc
                t = nom + late_ticks if i == 0 else max(nom, prev + min_gap)
                prev = t
                timed.append(dataclasses.replace(fr, present_qpc=t))
            summary = stamp_live.check_captured_output_sequence(
                qpc_freq, timed, expected_fps=30.0, src_width=w, src_height=h,
            )
            ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
                "neg_late_frame", summary, [0], late_delay_ms=late_delay_ms, expected_fps=30.0,
            )
            self.assertTrue(ok, f"Leading late frame must be caught and pass: {errs}")
            self.assertEqual(detail["matched_injected_ids"], [0])
            self.assertIsNotNone(detail["measured_drain_ms_per_frame"])
            self.assertGreater(detail["measured_drain_ms_per_frame"], 0.4 * period_ms)

    def test_bh2_2_trailing_unbracketed_mixed_frame_inferred(self):
        qpc_freq = 10_000_000
        fps_num, fps_den = 30, 1
        w, h = 640, 360
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "mix_tail.vpvseq")
            stamp_live.write_stamped_vpvseq(
                seq_path, width=w, height=h, fps_num=fps_num, fps_den=fps_den,
                frame_count=14, fault_mode="mixed", fault_every_n=12, mix_alpha=0.30, loop_hint=False,
            )
            _, frames = _read_vpvseq_as_captured_frames(seq_path, fps=fps_num, qpc_freq=qpc_freq)
            frames = frames[:13]  # end capture right on the injected Mixed frame 12 (trailing/unbracketed)
            summary = stamp_live.check_captured_output_sequence(
                qpc_freq, frames, expected_fps=30.0, src_width=w, src_height=h, min_decoded=5,
            )
            mixed_faults = [f for f in summary["faults_all"] if f["kind"] == "MixedFrame"]
            self.assertEqual(len(mixed_faults), 1)
            self.assertEqual(mixed_faults[0]["inferred_frame_id"], 12)
            self.assertTrue(mixed_faults[0]["trailing_inferred"])
            self.assertTrue(mixed_faults[0]["unbracketed_trailing"])
            ok, errs, _ = lifecycle.verify_fault_leg_exact_frames("neg_mixed_frame", summary, [12])
            self.assertTrue(ok, f"Trailing injected Mixed frame must pass: {errs}")
            ok_neg, _, _ = lifecycle.verify_fault_leg_exact_frames("neg_mixed_frame", summary, [6])
            self.assertFalse(ok_neg, "Trailing Mixed at non-injected ID must still fail")

    def test_bh2_3_scrgb_pq_oetf_separates_hdr_stamp_and_mix_blend(self):
        # Exact mirror of SoakOutputCapture.h BH2 #3 ST 2084 PQ OETF for R16G16B16A16_FLOAT.
        def scrgb_to_pq10(lin):
            y_norm = max(0.0, min(1.0, (lin * 80.0) / 10000.0))
            m1 = 2610.0 / 16384.0
            m2 = (2523.0 / 4096.0) * 128.0
            c1 = 3424.0 / 4096.0
            c2 = (2413.0 / 4096.0) * 32.0
            c3 = (2392.0 / 4096.0) * 32.0
            p = y_norm ** m1
            pq = ((c1 + c2 * p) / (1.0 + c3 * p)) ** m2
            return max(0, min(1023, int(round(pq * 1023.0))))

        hi_151 = scrgb_to_pq10(1.8875)      # 151 nits PQ stamp high rail
        mix_30 = scrgb_to_pq10(1.331)       # mix_alpha=0.30 blend
        sdr_80 = scrgb_to_pq10(1.0)         # 80 nits SDR peak white
        self.assertLess(hi_151, 1023, "151 nits scRGB must NOT saturate to 1023")
        self.assertGreater(hi_151 - mix_30, 15, "mix_alpha=0.30 blend must stay clearly separated from hi rail")
        self.assertGreater(sdr_80 / 1023.0, 0.2125, "80 nits SDR must cleanly clear min_contrast=0.2125")

    def test_bh2_4_frozen_leading_tail_not_false_fail(self):
        qpc_freq = 10_000_000
        fps_num, fps_den = 30, 1
        w, h = 640, 360
        with tempfile.TemporaryDirectory() as td:
            seq_path = os.path.join(td, "frz_lead.vpvseq")
            stamp_live.write_stamped_vpvseq(
                seq_path, width=w, height=h, fps_num=fps_num, fps_den=fps_den,
                frame_count=45, fault_mode="frozen", fault_every_n=18, freeze_repeat_count=3, loop_hint=False,
            )
            _, frames = _read_vpvseq_as_captured_frames(seq_path, fps=fps_num, qpc_freq=qpc_freq)
            # Start capture at slot 21 (the 4th/last copy of freeze run for id=18) so lo_id=18.
            sliced = frames[21:]
            summary = stamp_live.check_captured_output_sequence(
                qpc_freq, sliced, expected_fps=30.0, src_width=w, src_height=h,
            )
            ok, errs, detail = lifecycle.verify_fault_leg_exact_frames(
                "neg_frozen_frame", summary, [18, 36], freeze_repeat_count=3,
            )
            self.assertNotIn(18, detail.get("expected_in_window", []))
            self.assertIn(36, detail.get("expected_in_window", []))
            self.assertTrue(
                not any("missing expected Frozen frame(s) [18]" in e for e in errs),
                f"Must not false-fail on incomplete leading freeze at lo_id=18: {errs}",
            )

    def test_bh2_6_read_vpvocap1_validates_dimensions_and_luma_bytes(self):
        with tempfile.TemporaryDirectory() as td:
            bad_path = os.path.join(td, "bad.vpvocap1")
            file_hdr = stamp_live.VPVOCAP_FILE_HEADER_STRUCT.pack(
                b"VPVOCAP1", 1, stamp_live.VPVOCAP_FILE_HEADER_STRUCT.size, 10_000_000
            )
            # Valid header but wrong luma_bytes (10 instead of 4*4*2=32)
            bad_len_hdr = stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                1000, 1, 1, 0, 4, 4, 0.0, 0.0, 4.0, 4.0, 4, 4, 10, 10, 0
            )
            with open(bad_path, "wb") as f:
                f.write(file_hdr + bad_len_hdr + b"\x00" * 10)
            with self.assertRaises(ValueError):
                stamp_live.read_vpvocap1(bad_path)

            # Zero width
            zero_w_hdr = stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                1000, 1, 1, 0, 0, 4, 0.0, 0.0, 0.0, 4.0, 0, 4, 10, 0, 0
            )
            with open(bad_path, "wb") as f:
                f.write(file_hdr + zero_w_hdr)
            with self.assertRaises(ValueError):
                stamp_live.read_vpvocap1(bad_path)

    def test_bh2_7_cold_cache_reports_ambiguous_compiles(self):
        log_text = (
            "12:00:00.000 Shader compile ambiguous (overlapped worker/gen change): +3 objects at source seq 1 (total ambiguous=3)\n"
            "12:00:01.000 first live frame revealed\n"
        )
        ss = lifecycle.parse_startup_vs_steady_metrics(log_text, 1.0)
        self.assertEqual(ss["startup"]["shader_compile_events"], 0)
        self.assertEqual(ss["startup"]["ambiguous_compile_events"], 1)
        res = _make_run_result(startup_steady=ss)
        errs = lifecycle.check_startup_and_steady_health(res, require_cold_shader_compile=True)
        self.assertTrue(
            any("COLD CACHE AMBIGUOUS" in e and "ambiguous_compile_events=1" in e for e in errs),
            f"Expected explicit ambiguous diagnostic, got: {errs}",
        )

    def test_f3_01_neg_late_frame_requires_positive_drain_rate_on_tail(self):
        # Tail frames exist (24, 25, 26) after injected 23, but no positive drain delta -> MUST FAIL.
        bad_summary = {
            "decoded_ids": list(range(0, 48)),
            "faults_truncated": False,
            "faults_all": [
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 23, "lateness_ms": 200.0, "slot": 23},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 24, "lateness_ms": 200.0, "slot": 24},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 25, "lateness_ms": 200.0, "slot": 25},
            ],
        }
        ok_bad, errs_bad, det_bad = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", bad_summary, [23], late_delay_ms=200.0, expected_fps=30.0
        )
        self.assertFalse(ok_bad)
        self.assertEqual(det_bad["measured_drain_ms_per_frame"], 0.0)
        self.assertTrue(any("measured_drain_ms_per_frame" in e for e in errs_bad), f"Unexpected errs: {errs_bad}")

        # Same tail with positive drain deltas -> MUST PASS.
        good_summary = {
            "decoded_ids": list(range(0, 48)),
            "faults_truncated": False,
            "faults_all": [
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 23, "lateness_ms": 200.0, "slot": 23},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 24, "lateness_ms": 183.3, "slot": 24},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 25, "lateness_ms": 166.7, "slot": 25},
            ],
        }
        ok_good, errs_good, det_good = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", good_summary, [23], late_delay_ms=200.0, expected_fps=30.0
        )
        self.assertTrue(ok_good, f"Expected pass, got: {errs_good}")
        self.assertGreater(det_good["measured_drain_ms_per_frame"], 0.0)

    def test_f3_02_faults_all_untruncated_and_fail_closed_on_truncated(self):
        # Verify verify_fault_leg_exact_frames fails closed when faults_truncated=True.
        ok, errs, _ = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame",
            {"decoded_ids": [0, 1, 2], "faults_truncated": True, "faults_all": []},
            [1],
        )
        self.assertFalse(ok)
        self.assertTrue(any("truncated" in e.lower() for e in errs), f"Unexpected errs: {errs}")

        # Verify check_captured_output_sequence emits >200 faults untruncated with faults_truncated=False.
        w, h = 640, 360
        luma = array.array("H", (0,)) * (w * h)
        frames = [
            stamp_live.CapturedOutputFrame(
                present_qpc=i * 333333,
                frame_generation=1,
                source_sequence=i + 1,
                pathway=0,
                width=w,
                height=h,
                crop_x0=0.0,
                crop_y0=0.0,
                crop_x1=float(w),
                crop_y1=float(h),
                src_width=w,
                src_height=h,
                luma_bits=10,
                luma=luma,
            )
            for i in range(215)
        ]
        # Give frame 0 a valid stamp so loop inspects all 214 remaining blank frames.
        _qf_tmp, clean_fr = _make_clean_frames(1, width=w, height=h, fps=30)
        frames[0] = clean_fr[0]
        res = stamp_live.check_captured_output_sequence(10_000_000, frames, expected_fps=30.0)
        self.assertFalse(res["faults_truncated"])
        self.assertGreater(len(res["faults_all"]), 200)

    def test_f3_03_vc_min_window_fps_none_sentinel_catches_zero_fps_stall(self):
        # No periodic sample -> None sentinel (does not trigger false dip).
        pol_empty = lifecycle.parse_proof_of_life(
            "12:00:00.000 VirtualCaptureDevice: delivery stats phase=complete delivered=30 "
            "achieved_fps=30.000 expected_fps=30.000 window_s=1.000 missed=0 injected_drops=0 "
            "pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=2 ring_size=32\n"
        )
        self.assertIsNone(pol_empty["vc_min_window_fps"])

        # Real 0.0 FPS periodic sample -> preserved as 0.0 and flagged as hard error.
        pol_stall = lifecycle.parse_proof_of_life(
            "12:00:00.000 VirtualCaptureDevice: delivery stats phase=periodic delivered=30 "
            "achieved_fps=0.000 expected_fps=30.000 window_s=1.000 missed=0 injected_drops=0 "
            "pool_exhausted_drops=0 late=0 behind_frames=0 max_held_buffers=2 ring_size=32\n"
        )
        self.assertEqual(pol_stall["vc_min_window_fps"], 0.0)
        rr = _make_run_result(
            vc_delivered=30,
            vc_achieved_fps=30.0,
            vc_expected_fps=30.0,
            vc_window_s=1.0,
            vc_min_window_fps=0.0,
        )
        hard_errs, _, _ = lifecycle.check_drop_and_rate_health(rr)
        self.assertTrue(any("min_window_fps=0.000" in e for e in hard_errs), f"Expected stall error, got: {hard_errs}")

    def test_f3_05_read_vpvocap1_rejects_truncated_tail_and_bad_luma_bits(self):
        with tempfile.TemporaryDirectory() as td:
            p = os.path.join(td, "cap.vpvocap1")
            file_hdr = stamp_live.VPVOCAP_FILE_HEADER_STRUCT.pack(
                b"VPVOCAP1", 1, stamp_live.VPVOCAP_FILE_HEADER_STRUCT.size, 10_000_000
            )
            # Valid luma_bytes=32, but only 16 bytes written -> truncated trailing frame.
            trunc_hdr = stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                1000, 1, 1, 0, 4, 4, 0.0, 0.0, 4.0, 4.0, 4, 4, 10, 32, 0
            )
            with open(p, "wb") as f:
                f.write(file_hdr + trunc_hdr + b"\x00" * 16)
            with self.assertRaises(ValueError):
                stamp_live.read_vpvocap1(p)

            # Invalid luma_bits=7.
            bad_bits_hdr = stamp_live.VPVOCAP_FRAME_HEADER_STRUCT.pack(
                1000, 1, 1, 0, 4, 4, 0.0, 0.0, 4.0, 4.0, 4, 4, 7, 32, 0
            )
            with open(p, "wb") as f:
                f.write(file_hdr + bad_bits_hdr + b"\x00" * 32)
            with self.assertRaises(ValueError):
                stamp_live.read_vpvocap1(p)

            # R3-02: Truncated trailing frame header (fewer bytes than header struct size).
            with open(p, "wb") as f:
                f.write(file_hdr + b"\x01" * 10)
            with self.assertRaises(ValueError):
                stamp_live.read_vpvocap1(p)

    def test_f4_01_keep_failed_1f_artifacts_clears_stale_gen_files(self):
        with tempfile.TemporaryDirectory() as td:
            rep = os.path.join(td, "report.json")
            seq = os.path.join(td, "neg_late_frame.vpvseq")
            cap = os.path.join(td, "neg_late_frame.vpvocap1")
            for p in (seq, cap):
                with open(p, "wb") as f:
                    f.write(b"fresh")
            dst_dir = os.path.join(td, "report_artifacts", "1f_neg_late_frame")
            os.makedirs(dst_dir, exist_ok=True)
            stale_gen = os.path.join(dst_dir, "neg_late_frame.vpvocap1.gen99")
            with open(stale_gen, "wb") as f:
                f.write(b"stale")
            log_text = f"SoakV3OutputCapture: closed path={cap} frames_captured=10 errors=0 session=0\n"
            lifecycle._keep_failed_1f_artifacts(rep, "neg_late_frame", seq, cap, log_text=log_text)
            self.assertFalse(os.path.exists(stale_gen), "Stale .gen99 artifact must be deleted")
            self.assertTrue(os.path.isfile(os.path.join(dst_dir, "neg_late_frame.vpvocap1")))

    def test_f4_04_build_child_env_strips_inherited_vp_test_adapter(self):
        old_val = os.environ.get("VP_TEST_ADAPTER")
        try:
            os.environ["VP_TEST_ADAPTER"] = "stale_gpu"
            env = lifecycle.build_child_env("vc.json", gpu_adapter="")
            self.assertNotIn("VP_TEST_ADAPTER", env)
            env_set = lifecycle.build_child_env("vc.json", gpu_adapter="RTX 4090")
            self.assertEqual(env_set["VP_TEST_ADAPTER"], "RTX 4090")
        finally:
            if old_val is None:
                os.environ.pop("VP_TEST_ADAPTER", None)
            else:
                os.environ["VP_TEST_ADAPTER"] = old_val

    def test_r3_01_worsening_tail_with_tiny_jitter_fails(self):
        worsening = {
            "decoded_ids": list(range(0, 48)),
            "faults_truncated": False,
            "faults_all": [
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 23, "lateness_ms": 200.0, "slot": 23},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 24, "lateness_ms": 250.0, "slot": 24},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 25, "lateness_ms": 300.0, "slot": 25},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 26, "lateness_ms": 350.0, "slot": 26},
                {"kind": "LateFrame", "late_kind": "cumulative", "frame_id": 27, "lateness_ms": 349.9, "slot": 27},
            ],
        }
        ok, errs, det = lifecycle.verify_fault_leg_exact_frames(
            "neg_late_frame", worsening, [23], late_delay_ms=200.0, expected_fps=30.0
        )
        self.assertFalse(ok)
        self.assertLess(det["measured_drain_ms_per_frame"], 0.0)
        self.assertTrue(any("measured_drain_ms_per_frame" in e for e in errs), f"Unexpected errs: {errs}")

    def test_r2_03_no_session_line_counts_errors_not_session(self):
        pol = lifecycle.parse_proof_of_life(
            "12:00:00.000 SoakV3OutputCapture: closed (no_session) path=C:\\tmp\\cap.vpvocap1 "
            "frames_captured=0 errors=3 session=0\n"
        )
        self.assertEqual(pol["output_capture_closed_count"], 0)
        self.assertEqual(pol["output_capture_errors"], 3)


if __name__ == "__main__":
    unittest.main(verbosity=2)
