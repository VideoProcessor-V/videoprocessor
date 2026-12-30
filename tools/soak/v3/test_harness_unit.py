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


def _make_clean_frames(count: int = 20, width: int = 640, height: int = 360, fps: int = 30):
    """Generate a list of clean CapturedOutputFrame objects from a real VPVSEQ01 file."""
    with tempfile.TemporaryDirectory() as td:
        seq_path = os.path.join(td, "clean.vpvseq")
        stamp_live.write_stamped_vpvseq(seq_path, width, height, fps, 1, count, fault_mode="clean")
        with open(seq_path, "rb") as f:
            raw = f.read()
    hdr = stamp_live.VPVSEQ_HEADER_STRUCT.unpack_from(raw, 0)
    fc = hdr[5]
    ft_off = hdr[6]
    qpc_freq = 10_000_000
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


class Finding2OcclusionParityTests(unittest.TestCase):
    def setUp(self):
        self.layout = stamp_live.make_stamp_layout(640, 360)
        assert self.layout is not None
        self.u = self.layout.u_px  # 4
        self.copy = self.layout.copy_a  # 72 x 28 = 2016 px

    def test_sync_row_sliver_not_excused(self):
        # 10% of sync row (row 0, width 64 = 64x4 = 256 px): 7x4 = 28 px = 1.39% of box, 0% of payload.
        sliver = stamp_live.Rect(self.copy.x + self.u, self.copy.y, 7, self.u)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [sliver]))

    def test_entire_sync_row_not_excused(self):
        # Full row 0 (quiet + sync + quiet): 72x4 = 288 px = 14.29% of box (< 25%), 0% of payload.
        row0 = stamp_live.Rect(self.copy.x, self.copy.y, self.copy.w, self.u)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [row0]))

    def test_decoder_rejects_sync_row_only_occlusion(self):
        _, frames = _make_clean_frames(count=4)
        fr = frames[2]
        luma_mod = array.array("H", fr.luma)
        for y in range(self.copy.y, self.copy.y + self.u):
            for x in range(self.copy.x, self.copy.x + self.copy.w):
                luma_mod[y * fr.width + x] = 0
        damaged = dataclasses.replace(fr, luma=luma_mod)
        sync_panel = stamp_live.Rect(self.copy.x, self.copy.y, self.copy.w, self.u)
        dec = stamp_live.decode_dual_stamp_from_output(damaged, 640, 360, manifest_src_boxes=[sync_panel])
        self.assertEqual(dec.status, "FaultUnoccludedDrop", f"sync-row sliver must NOT be excused: {dec.status}")

    def test_exact_box_threshold_25_percent(self):
        # copy_a area = 72 * 28 = 2016; 25% = 504 exact px.
        # Put box along left quiet column (x = copy.x, width 1) and row 0 so payload overlap is 0 px!
        # Full row 0 = 72*4 = 288 px; add 18 rows of left quiet column (4*18 = 72) -> wait, need 504 non-payload px.
        # Quiet border around payload is: row0=288, left=4*24=96, right=4*24=96 -> total non-payload = 480 < 504.
        # So any >=504 px box overlaps payload; verify non-payload 480 px (23.81% box, 0% payload) is False,
        # and verify 25% using a copy covering left 18 cols of full height (18*28 = 504 px, overlaps payload).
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

        # Exact 503 vs 504 px box boundary using row 0 + row 1.. (non-overlapping with payload threshold):
        # Row 0 = 288 px; add left quiet strip (4x24=96) + right quiet strip (4x24=96) = 480 px (0 payload).
        border_480 = [
            stamp_live.Rect(self.copy.x, self.copy.y, self.copy.w, self.u),
            stamp_live.Rect(self.copy.x, self.copy.y + self.u, self.u, self.copy.h - self.u),
            stamp_live.Rect(self.copy.x + self.copy.w - self.u, self.copy.y + self.u, self.u, self.copy.h - self.u),
        ]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, border_480))
        # Adding 24 px of payload (still < 10% payload = 153.6) gives 504 px total == exact 25% of 2016!
        # Adding 23 px of payload gives 503 px total < 25% of 2016!
        box_503 = border_480 + [stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 23, 1)]
        box_504 = border_480 + [stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 24, 1)]
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, box_503))
        self.assertTrue(stamp_live._is_substantially_occluded(self.copy, self.u, box_504))

    def test_duplicate_manifest_boxes_not_double_counted(self):
        # 100 px inside payload (< 10% of 1536 and < 25% of 2016); repeating it 5 times must still be False.
        one = stamp_live.Rect(self.copy.x + self.u, self.copy.y + self.u, 10, 10)
        self.assertFalse(stamp_live._is_substantially_occluded(self.copy, self.u, [one] * 5))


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
        self.assertEqual(lifecycle.check_delivery_accounting(res_ok), [])
        # Unexplained deficit MUST still fail!
        res_bad = dataclasses.replace(res_ok, vc_delivered=112)
        errs = lifecycle.check_delivery_accounting(res_bad)
        self.assertTrue(any("accounting mismatch" in e for e in errs), errs)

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


if __name__ == "__main__":
    unittest.main(verbosity=2)
