# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Adversarial Red-Team tests for shadow_watch.py, shadow_digest.py, and run_soak.ps1 -ShadowObserve.

Run from any cwd:
    python -I -B tools/soak/test_shadow_observer.py
    python -I -B tools/run_py_suites.py --only tools/soak --no-skips
"""

import ctypes
import datetime
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

_HERE = os.path.dirname(os.path.abspath(__file__))
_VPLOG = os.path.join(os.path.dirname(_HERE), "vplog")
if _VPLOG not in sys.path:
    sys.path.insert(0, _VPLOG)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

import report  # noqa: E402
import shadow_digest  # noqa: E402
import shadow_watch  # noqa: E402

MB = 1024 * 1024
CSV_HEADER = (
    "utc,elapsed_s,private_bytes,working_set,handles,threads,gdi_objects,user_objects,"
    "gpu_dedicated,gpu_shared,nvidia_util,nvidia_temp,nvidia_clk_gr,nvidia_clk_mem,log_offset"
)


def _wall_str(base_local, offset_s):
    return (base_local + datetime.timedelta(seconds=offset_s)).strftime("%Y-%m-%d %H:%M:%S")


def _utc_str(base_utc, offset_s):
    return (base_utc + datetime.timedelta(seconds=offset_s)).strftime("%Y-%m-%dT%H:%M:%SZ")


def _hash_tree(root_dir):
    """Deterministic recursive listing + SHA-256 digest of every file in root_dir."""
    entries = []
    root_abs = os.path.abspath(root_dir)
    for dp, dn, fn in os.walk(root_abs):
        dn.sort()
        fn.sort()
        rel_dp = os.path.relpath(dp, root_abs).replace(os.sep, "/")
        entries.append(("D", rel_dp))
        for name in fn:
            full = os.path.join(dp, name)
            rel_f = os.path.relpath(full, root_abs).replace(os.sep, "/")
            with open(full, "rb") as fh:
                data = fh.read()
            digest = hashlib.sha256(data).hexdigest()
            entries.append(("F", rel_f, len(data), digest))
    return entries


def _decode_png_independently(png_bytes):
    """Independent RFC 2083 PNG verifier (signature, chunks, CRC32s, zlib IDAT, scanline unfilter).

    Returns (width, height, rgb_bytes, chunk_types). Raises ValueError on any format/CRC error.
    """
    sig = b"\x89PNG\r\n\x1a\n"
    if len(png_bytes) < 8 or png_bytes[:8] != sig:
        raise ValueError("invalid PNG signature")

    pos = 8
    n = len(png_bytes)
    chunks = []
    while pos < n:
        if pos + 8 > n:
            raise ValueError("truncated chunk header")
        length, ctype = struct.unpack(">I4s", png_bytes[pos:pos + 8])
        pos += 8
        if pos + length + 4 > n:
            raise ValueError("truncated chunk payload/CRC")
        cdata = png_bytes[pos:pos + length]
        pos += length
        (stored_crc,) = struct.unpack(">I", png_bytes[pos:pos + 4])
        pos += 4
        calc_crc = zlib.crc32(ctype + cdata) & 0xFFFFFFFF
        if calc_crc != stored_crc:
            raise ValueError("CRC mismatch in %r: %08x != %08x" % (ctype, calc_crc, stored_crc))
        chunks.append((ctype, cdata))
        if ctype == b"IEND":
            break

    if pos != n:
        raise ValueError("trailing bytes after IEND: %d" % (n - pos))
    if not chunks or chunks[0][0] != b"IHDR" or chunks[-1][0] != b"IEND":
        raise ValueError("missing IHDR or IEND")
    if chunks[-1][1] != b"":
        raise ValueError("non-empty IEND payload")

    ihdr = chunks[0][1]
    if len(ihdr) != 13:
        raise ValueError("bad IHDR length: %d" % len(ihdr))
    width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", ihdr)
    if (bit_depth, color_type, comp, filt, interlace) != (8, 2, 0, 0, 0):
        raise ValueError("unexpected IHDR fields")

    idat_parts = [cdata for ctype, cdata in chunks if ctype == b"IDAT"]
    if not idat_parts:
        raise ValueError("no IDAT chunks")
    raw = zlib.decompress(b"".join(idat_parts))
    row_bytes = 1 + width * 3
    if len(raw) != height * row_bytes:
        raise ValueError("decompressed length %d != %d" % (len(raw), height * row_bytes))

    out_rgb = bytearray()
    for y in range(height):
        row = raw[y * row_bytes:(y + 1) * row_bytes]
        if row[0] != 0:
            raise ValueError("unsupported scanline filter byte %d at row %d" % (row[0], y))
        out_rgb.extend(row[1:])
    return width, height, bytes(out_rgb), [ct for ct, _ in chunks]


def _read_jsonl_file(path):
    rows = []
    with open(path, "r", encoding="utf-8") as fh:
        for line in fh:
            s = line.strip()
            if s:
                rows.append(json.loads(s))
    return rows


def _is_pid_running(pid):
    if pid is None or int(pid) <= 0 or sys.platform != "win32":
        return False
    w32 = shadow_watch._get_win32_gdi()
    kernel32 = w32["kernel32"]
    wintypes = w32["wintypes"]
    hproc = kernel32.OpenProcess(0x1000, False, int(pid))
    if not hproc:
        return ctypes.get_last_error() == 5
    try:
        code = wintypes.DWORD(0)
        if kernel32.GetExitCodeProcess(hproc, ctypes.byref(code)):
            return code.value == 259
        return False
    finally:
        kernel32.CloseHandle(hproc)


def _make_observer(out_dir, working_dir=None, launch_utc=None, **kwargs):
    lu = launch_utc or datetime.datetime(2026, 10, 30, 12, 0, 0, tzinfo=datetime.timezone.utc)
    defaults = dict(
        out_dir=out_dir,
        working_dir=working_dir,
        pid=None,
        thresholds=dict(report.DEFAULTS),
        cooldown_s=30.0,
        screenshots_enabled=False,
        launch_utc=lu,
        utc_fn=lambda: lu,
    )
    defaults.update(kwargs)
    return shadow_watch.ShadowObserver(**defaults)


class _TempWorkspaceCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="vp-shadow-redteam-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.work_dir = os.path.join(self.tmp, "vp_work")
        self.logs_dir = os.path.join(self.work_dir, "logs")
        os.makedirs(self.logs_dir, exist_ok=True)
        self.out_dir = os.path.join(self.tmp, "soak_out")
        self.launch_utc = datetime.datetime(2026, 10, 30, 12, 0, 0, tzinfo=datetime.timezone.utc)
        self.start_local = self.launch_utc.astimezone().replace(tzinfo=None)


# ----------------------------------------------------------------------------------------------
# 1. LogTailer & SoakCsvTailer tests (session filtering, mid-run rotation, partial chunks)

class LogTailerAndCsvTailerTests(_TempWorkspaceCase):
    def test_pre_session_and_old_wall_ignored_vs_in_session_positive(self):
        log_path = os.path.join(self.logs_dir, "vp.log")
        # Negative control block: pre-marker errors (even with current wall time) AND an older
        # session's === VP LOG SESSION START === + DEVICE_REMOVED + libplacebo [error] + VPEV1 gpu_error.
        pre_lines = [
            "%s | ERROR: DXGI_ERROR_DEVICE_REMOVED before any session start" % _wall_str(self.start_local, 0),
            "%s | libplacebo [error]: pre-marker shader failure" % _wall_str(self.start_local, 0),
            "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, -3600),
            "%s | VPEV1 t=100.000 kind=session build_id=OLD_BLD commit=111" % _wall_str(self.start_local, -3599),
            "%s | ERROR: DXGI_ERROR_DEVICE_REMOVED in previous session" % _wall_str(self.start_local, -3500),
            "%s | libplacebo [error]: old session vk failure" % _wall_str(self.start_local, -3400),
            "%s | VPEV1 t=200.000 kind=gpu_error api=d3d11 code=0x887a0005 what=old_session"
            % _wall_str(self.start_local, -10),
            "   unstamped stack continuation line in old session",
        ]
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(pre_lines) + "\n")

        tailer = shadow_watch.LogTailer(log_path, session_start_local=self.start_local, require_session_marker=True)
        obs = _make_observer(self.out_dir, working_dir=self.work_dir, launch_utc=self.launch_utc, cooldown_s=0.0)

        batch1 = tailer.poll()
        self.assertEqual(batch1, [], "all pre-session and old-wall lines must be filtered out")
        self.assertEqual(tailer.ignored_pre_session, len(pre_lines))
        self.assertEqual(obs.total_incidents, 0)

        # Positive proof on the exact same error payloads once the in-run session starts.
        in_session_lines = [
            "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
            "%s | VPEV1 t=5000.000 kind=session build_id=LIVE_BLD commit=abc" % _wall_str(self.start_local, 1),
            "%s | ERROR: DXGI_ERROR_DEVICE_REMOVED in live session" % _wall_str(self.start_local, 5),
            "%s | libplacebo [error]: live session vk failure" % _wall_str(self.start_local, 6),
        ]
        with open(log_path, "a", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(in_session_lines) + "\n")

        batch2 = tailer.poll()
        self.assertEqual(len(batch2), 4)
        created = []
        for _src, lno, txt in batch2:
            created.extend(obs.process_log_line(lno, txt))
        self.assertEqual(len(created), 2)
        self.assertEqual([c["reason"] for c in created], ["gpu_error", "gpu_error"])
        self.assertEqual({c["subreason"] for c in created}, {"device_removed", "libplacebo:error"})

    def test_mid_run_rotation_drains_old_tail_and_reads_new_from_zero(self):
        log_path = os.path.join(self.logs_dir, "vp.log")
        rot_path = os.path.join(self.logs_dir, "vp.log.0")
        tailer = shadow_watch.LogTailer(
            log_path, rotated_path=rot_path, session_start_local=self.start_local, require_session_marker=True
        )
        obs = _make_observer(self.out_dir, working_dir=self.work_dir, launch_utc=self.launch_utc, cooldown_s=0.0)

        # Initial lines + an incomplete partial line right before rotation.
        head_text = (
            "%s | === VP LOG SESSION START ===\n"
            "%s | VPEV1 t=1000.000 kind=session build_id=ROT1 commit=aaa\n"
            "%s | VPEV1 t=2000.000 kind=fallback state=eng"
            % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1), _wall_str(self.start_local, 2))
        )
        with open(log_path, "wb") as fh:
            fh.write(head_text.encode("utf-8"))

        b1 = tailer.poll(flush_partial=False)
        self.assertEqual(len(b1), 2)
        for _src, lno, txt in b1:
            obs.process_log_line(lno, txt)
        self.assertEqual(obs.total_incidents, 0)

        # Complete the partial line AND write one more tail event to vp.log right before rename -> vp.log.0,
        # then open a brand-new vp.log at offset 0 (without a new SESSION START marker, matching size rotation).
        tail_before_rename = (
            "aged id=gpu_unpack reason=rot_boundary\n"
            "%s | VPEV1 t=3000.000 kind=gpu_error api=d3d11 code=0x887a0006 what=tail_before_rot\n"
            % _wall_str(self.start_local, 3)
        )
        with open(log_path, "ab") as fh:
            fh.write(tail_before_rename.encode("utf-8"))
        os.replace(log_path, rot_path)

        new_log_content = (
            "%s | VPEV1 t=4000.000 kind=resync level=full cause=none seq=42 mode=on\n"
            % _wall_str(self.start_local, 4)
        )
        with open(log_path, "wb") as fh:
            fh.write(new_log_content.encode("utf-8"))

        b2 = tailer.poll(flush_partial=False)
        self.assertGreaterEqual(tailer.rotations, 1)
        self.assertEqual(len(b2), 3, "must drain 2 tail lines from vp.log.0 + 1 new line from new vp.log")
        self.assertEqual(b2[0][0], rot_path)
        self.assertEqual(b2[1][0], rot_path)
        self.assertEqual(b2[2][0], log_path)

        created = []
        for _src, lno, txt in b2:
            created.extend(obs.process_log_line(lno, txt))
        self.assertEqual([c["reason"] for c in created], ["fallback_engaged", "gpu_error", "resync_anomaly"])

    def test_partial_chunked_writes_wait_for_newline_without_spurious_malformed(self):
        log_path = os.path.join(self.logs_dir, "vp.log")
        tailer = shadow_watch.LogTailer(log_path, session_start_local=self.start_local, require_session_marker=True)
        obs = _make_observer(self.out_dir, working_dir=self.work_dir, launch_utc=self.launch_utc)

        with open(log_path, "wb") as fh:
            fh.write(("%s | === VP LOG SESSION START ===\r\n" % _wall_str(self.start_local, 0)).encode("utf-8"))
        init_batch = tailer.poll(flush_partial=False)
        self.assertEqual(len(init_batch), 1)
        obs.process_log_line(init_batch[0][1], init_batch[0][2])

        full_line = (
            "%s | VPEV1 t=9000.000 kind=gpu_error api=vulkan code=VK_ERROR_DEVICE_LOST what=queue_submit\r\n"
            % _wall_str(self.start_local, 9)
        )
        c1 = full_line[:28].encode("utf-8")
        c2 = full_line[28:61].encode("utf-8")
        c3 = full_line[61:].encode("utf-8")

        with open(log_path, "ab") as fh:
            fh.write(c1)
        self.assertEqual(tailer.poll(flush_partial=False), [])
        # Empty poll while partial bytes sit buffered must preserve partial state cleanly.
        self.assertEqual(tailer.poll(flush_partial=False), [])

        with open(log_path, "ab") as fh:
            fh.write(c2)
        self.assertEqual(tailer.poll(flush_partial=False), [])
        self.assertEqual(obs.total_incidents, 0)

        with open(log_path, "ab") as fh:
            fh.write(c3)
        final_batch = tailer.poll(flush_partial=False)
        self.assertEqual(len(final_batch), 1)
        _src, lno, text = final_batch[0]
        self.assertEqual(text, full_line.rstrip("\r\n"))
        incs = obs.process_log_line(lno, text)
        self.assertEqual(len(incs), 1)
        self.assertEqual(incs[0]["reason"], "gpu_error")
        self.assertEqual(incs[0]["subreason"], "vulkan:VK_ERROR_DEVICE_LOST")

    def test_soak_csv_tailer_handles_partial_rows_and_optional_columns(self):
        csv_path = os.path.join(self.tmp, "soak.csv")
        ct = shadow_watch.SoakCsvTailer(csv_path)
        self.assertEqual(ct.poll(), [])

        row1 = "2026-10-30T12:00:00Z,0.0,524288000,262144000,1200,32,10,5,943718400,1048576,,,,,128\n"
        row2_part1 = "2026-10-30T12:00:10Z,10.0,524288000,2621"
        row2_part2 = "44000,1201,32,10,5,,,,,,,256\n"
        with open(csv_path, "wb") as fh:
            fh.write((CSV_HEADER + "\n" + row1 + row2_part1).encode("utf-8"))

        r1 = ct.poll(flush_partial=False)
        self.assertEqual(len(r1), 1)
        self.assertEqual(r1[0]["elapsed_s"], 0.0)
        self.assertEqual(r1[0]["gpu_dedicated"], 943718400.0)
        self.assertIsNone(r1[0]["nvidia_util"])

        with open(csv_path, "ab") as fh:
            fh.write(row2_part2.encode("utf-8"))
        r2 = ct.poll(flush_partial=False)
        self.assertEqual(len(r2), 1)
        self.assertEqual(r2[0]["elapsed_s"], 10.0)
        self.assertIsNone(r2[0]["gpu_dedicated"])

    def test_soak_csv_tailer_truncation_reset_clears_offset_partial_and_header(self):
        csv_path = os.path.join(self.tmp, "soak_trunc.csv")
        ct = shadow_watch.SoakCsvTailer(csv_path)

        initial_payload = (
            CSV_HEADER + "\n"
            "2026-10-30T12:00:00Z,0.0,524288000,262144000,1200,32,10,5,943718400,1048576,20,50,1500,7000,128\n"
            "2026-10-30T12:00:10Z,10.0,534773760,262144000,1205,32,10,5,954204160,1048576,22,51,1515,7000,256\n"
            "2026-10-30T12:00:20Z,20.0,999999999,partial_unterminated_before_trunc"
        )
        with open(csv_path, "wb") as fh:
            fh.write(initial_payload.encode("utf-8"))

        first_rows = ct.poll(flush_partial=False)
        self.assertEqual([r["elapsed_s"] for r in first_rows], [0.0, 10.0])
        old_offset = ct.offset
        self.assertGreater(old_offset, 300)
        self.assertTrue(len(ct.partial) > 0)

        # Truncate/rewrite soak.csv to a strictly smaller file with reordered columns to prove
        # st_size < offset resets offset=0, clears stale partial bytes, AND re-parses self.header!
        reordered_header = (
            "utc,elapsed_s,gpu_dedicated,private_bytes,working_set,handles,threads,"
            "gdi_objects,user_objects,gpu_shared,nvidia_util,nvidia_temp,nvidia_clk_gr,nvidia_clk_mem,log_offset"
        )
        truncated_payload = (
            reordered_header + "\n"
            "2026-10-30T13:00:05Z,5.0,805306368,402653184,201326592,900,24,8,4,0,,,,,64\n"
        ).encode("utf-8")
        self.assertLess(len(truncated_payload), old_offset)
        with open(csv_path, "wb") as fh:
            fh.write(truncated_payload)

        reset_rows = ct.poll(flush_partial=False)
        self.assertEqual(len(reset_rows), 1)
        self.assertEqual(ct.partial, b"")
        self.assertEqual(ct.offset, len(truncated_payload))
        self.assertEqual(reset_rows[0]["elapsed_s"], 5.0)
        self.assertEqual(reset_rows[0]["gpu_dedicated"], 805306368.0)
        self.assertEqual(reset_rows[0]["private_bytes"], 402653184.0)

    def test_attach_to_latest_session_unstamped_pre_attach_routed_to_warm_lines_and_mid_session_clock_sync(self):
        # Attach 2 hours (7200 s) into an active session (session launch 12:00Z, attach 14:00Z, clock_fn starting at 0).
        session_launch_utc = datetime.datetime(2026, 10, 30, 12, 0, 0, tzinfo=datetime.timezone.utc)
        attach_utc = session_launch_utc + datetime.timedelta(seconds=7200)
        marker_local = session_launch_utc.astimezone().replace(tzinfo=None)
        attach_local = attach_utc.astimezone().replace(tzinfo=None)

        log_path = os.path.join(self.logs_dir, "vp.log")
        pre_attach_lines = [
            "%s | === VP LOG SESSION START ===" % _wall_str(attach_local, -86400),
            "%s | ERROR: DXGI_ERROR_DEVICE_REMOVED yesterday" % _wall_str(attach_local, -86390),
            "%s | === VP LOG SESSION START ===" % _wall_str(attach_local, -7200),
            "%s | VPEV1 t=3600000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"
            % _wall_str(attach_local, -3600),
            "   ERROR: DXGI_ERROR_DEVICE_REMOVED unstamped continuation from 1h ago",
            "%s | benign recovery complete 1h ago" % _wall_str(attach_local, -3600),
        ]
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(pre_attach_lines) + "\n")

        tailer = shadow_watch.LogTailer(log_path, session_start_local=attach_local, require_session_marker=True)
        marker_wall, warm_lines, live_lines = tailer.attach_to_latest_session(attach_local)
        self.assertEqual(marker_wall, marker_local)
        self.assertEqual(tailer.ignored_pre_session, 2)
        self.assertEqual(len(warm_lines), 4)
        self.assertEqual(live_lines, [], "unstamped line between two -3600s lines must route to warm_lines, not live_lines")

        # Mandatory negative control: an unstamped DEVICE_REMOVED line right after an at-attach stamped line
        # MUST route to live_lines and trigger gpu_error!
        live_unstamped_log = os.path.join(self.logs_dir, "vp_live_unstamped.log")
        with open(live_unstamped_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(attach_local, -7200),
                "%s | VPEV1 t=7200000.000 kind=session build_id=LIVE_UNSTAMP commit=1" % _wall_str(attach_local, 0),
                "   ERROR: DXGI_ERROR_DEVICE_REMOVED live unstamped continuation",
            ]) + "\n")
        neg_tailer = shadow_watch.LogTailer(
            live_unstamped_log, session_start_local=attach_local, require_session_marker=True
        )
        _mw2, warm2, live2 = neg_tailer.attach_to_latest_session(attach_local)
        self.assertEqual(len(warm2), 1)
        self.assertEqual(len(live2), 2)
        neg_obs = _make_observer(os.path.join(self.tmp, "out_live_unstamp_neg"), launch_utc=session_launch_utc)
        neg_created = []
        for _src, lno, txt in live2:
            neg_created.extend(neg_obs.process_log_line(lno, txt))
        self.assertEqual([c["reason"] for c in neg_created], ["gpu_error"])

        # Hydrate mid-session observer anchored at marker_wall (+7200s offset, clock_fn starting at 0.0).
        clock = [0.0]
        obs = shadow_watch.ShadowObserver(
            out_dir=os.path.join(self.tmp, "out_mid_attach"),
            working_dir=self.work_dir,
            thresholds=dict(report.DEFAULTS),
            cooldown_s=0.0,
            heartbeat_minutes=0.5,   # 30.0 s uptime interval
            health_interval_s=30.0,  # 30.0 s uptime interval
            screenshots_enabled=False,
            capture_signal_transitions=False,
            launch_utc=attach_utc,
            clock_fn=lambda: clock[0],
            utc_fn=lambda: attach_utc + datetime.timedelta(seconds=clock[0]),
        )
        obs.anchor_session_start(
            shadow_watch._local_naive_to_utc(marker_wall),
            session_start_local=marker_wall,
            reference_utc=attach_utc,
            sync_offset=True,
        )
        obs.emit_session_start(attach_utc=attach_utc)
        for _src, lno, txt in warm_lines:
            obs.warm_log_line(lno, txt)
        self.assertEqual(obs.total_incidents, 0, "warmed pre-attach unstamped DEVICE_REMOVED must fire 0 stale alerts")
        self.assertEqual(obs.signal_state.get("dynamic_range"), "HDR10")

        # At clock=0.0 right after attach, uptime is 0.0s -> maybe_tick() must NOT prematurely emit health/heartbeat!
        self.assertEqual(obs.maybe_tick(log_lines_seen=tailer.lines_seen), [])
        self.assertEqual(
            [e for e in _read_jsonl_file(obs.events_path) if e["type"] == "health"],
            [],
        )

        # Feed 2 steady-state drops at t=7201s and t=7202s, then advance clock_fn +45s with quiet maybe_tick().
        with open(log_path, "a", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | VPEV1 t=7201000.000 kind=resync level=minor cause=missed_frames seq=1 mode=on"
                % _wall_str(marker_local, 7201),
                "%s | VPEV1 t=7202000.000 kind=repeat cause=late count=1"
                % _wall_str(marker_local, 7202),
            ]) + "\n")
        polled = tailer.poll()
        self.assertEqual(len(polled), 2)
        for _src, lno, txt in polled:
            self.assertEqual(obs.process_log_line(lno, txt), [])
        self.assertEqual(len(obs._pending_drops), 2)

        clock[0] = 45.0
        tick_created = obs.maybe_tick(
            log_lines_seen=tailer.lines_seen,
            in_session=tailer.in_session,
            ignored_pre_session=tailer.ignored_pre_session,
        )
        self.assertEqual([c["reason"] for c in tick_created], ["drops_repeats_burst", "periodic_heartbeat"])
        self.assertAlmostEqual(tick_created[0]["elapsed_s"], 7202.0, places=2)
        self.assertAlmostEqual(tick_created[1]["elapsed_s"], 7245.0, places=2)
        # Rule 2: _confirmed_drops stores strictly (dts, weight) 2-tuples (no raw strings or ring snapshots).
        self.assertEqual(list(obs._confirmed_drops), [(7201.0, 1), (7202.0, 1)])
        self.assertTrue(all(isinstance(item, tuple) and len(item) == 2 for item in obs._confirmed_drops))

        health_evs = [e for e in _read_jsonl_file(obs.events_path) if e["type"] == "health"]
        self.assertEqual(len(health_evs), 1)
        self.assertAlmostEqual(health_evs[0]["elapsed_s"], 7245.0, places=2)

    def test_same_or_larger_size_log_rotation_and_tailer_io_errors_visibility(self):
        log_path = os.path.join(self.logs_dir, "vp.log")
        rot_path = os.path.join(self.logs_dir, "vp.log.0")
        tailer = shadow_watch.LogTailer(
            log_path, rotated_path=rot_path, session_start_local=self.start_local, require_session_marker=True
        )
        obs = _make_observer(self.out_dir, working_dir=self.work_dir, launch_utc=self.launch_utc, cooldown_s=0.0)

        init_text = (
            "%s | === VP LOG SESSION START ===\n"
            "%s | VPEV1 t=1000.000 kind=session build_id=ROT_ORIG commit=111\n"
            % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1))
        )
        with open(log_path, "wb") as fh:
            fh.write(init_text.encode("utf-8"))
        b1 = tailer.poll()
        self.assertEqual(len(b1), 2)
        old_offset = tailer.offset
        self.assertGreater(old_offset, 80)

        # 1. Rotate vp.log -> vp.log.0 (with one un-polled tail event) and write a LARGER new vp.log
        # (st_size > old_offset) whose critical gpu_error starts at byte 0 (< old_offset!).
        with open(log_path, "ab") as fh:
            fh.write(
                ("%s | VPEV1 t=2000.000 kind=fallback state=engaged id=deband reason=tail_pre_rot\n"
                 % _wall_str(self.start_local, 2)).encode("utf-8")
            )
        os.replace(log_path, rot_path)

        larger_new_lines = [
            "%s | VPEV1 t=3000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=byte_zero_larger_rot"
            % _wall_str(self.start_local, 3),
        ] + [
            "%s | benign post-rotation padding line #%02d keep_size_above_old_offset"
            % (_wall_str(self.start_local, 4), k)
            for k in range(8)
        ]
        larger_bytes = ("\n".join(larger_new_lines) + "\n").encode("utf-8")
        self.assertGreater(len(larger_bytes), old_offset * 2)
        with open(log_path, "wb") as fh:
            fh.write(larger_bytes)

        b2 = tailer.poll()
        self.assertEqual(tailer.rotations, 1)
        created = []
        for _src, lno, txt in b2:
            created.extend(obs.process_log_line(lno, txt))
        self.assertEqual([c["reason"] for c in created], ["fallback_engaged", "gpu_error"])
        self.assertIn("byte_zero_larger_rot", created[1]["detail"])

        # 2. Same file_id / inode reuse AND larger size: rotation detected purely via header_sig mismatch.
        saved_id = tailer.file_id
        prev_off = tailer.offset
        reused_inode_lines = [
            "%s | VPEV1 t=6000.000 kind=resync level=full cause=none seq=99 mode=on"
            % _wall_str(self.start_local, 6),
        ] + [
            "%s | padding for header_sig rotation #%02d with identical mocked file_id"
            % (_wall_str(self.start_local, 7), k)
            for k in range(12)
        ]
        reused_bytes = ("\n".join(reused_inode_lines) + "\n").encode("utf-8")
        self.assertGreater(len(reused_bytes), prev_off)
        if os.path.exists(rot_path):
            os.remove(rot_path)
        with open(log_path, "wb") as fh:
            fh.write(reused_bytes)

        real_stat = os.stat

        def fake_same_inode_stat(p, *args, **kwargs):
            st = real_stat(p, *args, **kwargs)
            if os.path.abspath(p) == os.path.abspath(log_path):
                return os.stat_result((
                    st.st_mode, saved_id[1], saved_id[0], st.st_nlink,
                    st.st_uid, st.st_gid, st.st_size, st.st_atime, st.st_mtime, st.st_ctime,
                ))
            return st

        with mock.patch("shadow_watch.os.stat", side_effect=fake_same_inode_stat):
            b3 = tailer.poll()
        self.assertEqual(tailer.rotations, 2)
        created_sig = []
        for _src, lno, txt in b3:
            created_sig.extend(obs.process_log_line(lno, txt))
        self.assertEqual([c["reason"] for c in created_sig], ["resync_anomaly"])

        # 3. Visible io_errors & last_io_error on LogTailer, SoakCsvTailer, emit_health, and emit_session_end.
        with mock.patch("shadow_watch.os.stat", side_effect=OSError("log_stat_denied")):
            self.assertEqual(tailer.poll(), [])
        self.assertEqual(tailer.io_errors, 1)
        self.assertIn("log_stat_denied", tailer.last_io_error)

        with mock.patch("builtins.open", side_effect=OSError("log_chunk_locked")):
            out_lines, kept_off = tailer._read_chunk(log_path, 123)
        self.assertEqual(out_lines, [])
        self.assertEqual(kept_off, 123)
        self.assertEqual(tailer.io_errors, 2)
        self.assertIn("log_chunk_locked", tailer.last_io_error)

        csv_path = os.path.join(self.tmp, "io_err_soak.csv")
        with open(csv_path, "w", encoding="utf-8") as fh:
            fh.write(CSV_HEADER + "\n")
        csv_tailer = shadow_watch.SoakCsvTailer(csv_path)
        with mock.patch("shadow_watch.os.stat", side_effect=OSError("csv_stat_denied")):
            self.assertEqual(csv_tailer.poll(), [])
        self.assertEqual(csv_tailer.io_errors, 1)
        self.assertIn("csv_stat_denied", csv_tailer.last_io_error)
        with mock.patch("builtins.open", side_effect=OSError("csv_read_locked")):
            self.assertEqual(csv_tailer.poll(), [])
        self.assertEqual(csv_tailer.io_errors, 2)
        self.assertIn("csv_read_locked", csv_tailer.last_io_error)

        total_io_errs = tailer.io_errors + csv_tailer.io_errors
        obs.emit_health(
            elapsed_s=15.0,
            in_session=tailer.in_session,
            ignored_pre_session=tailer.ignored_pre_session,
            tail_io_errors=total_io_errs,
            last_tail_error=tailer.last_io_error,
        )
        obs.emit_session_end(
            elapsed_s=20.0,
            in_session=tailer.in_session,
            ignored_pre_session=tailer.ignored_pre_session,
            tail_io_errors=total_io_errs,
            last_tail_error=csv_tailer.last_io_error,
        )
        evs = _read_jsonl_file(obs.events_path)
        health_ev = [e for e in evs if e["type"] == "health"][-1]
        end_ev = [e for e in evs if e["type"] == "session_end"][-1]
        self.assertEqual(health_ev["tail_io_errors"], 4)
        self.assertIn("log_chunk_locked", health_ev["last_tail_error"])
        self.assertEqual(end_ev["tail_io_errors"], 4)
        self.assertIn("csv_read_locked", end_ev["last_tail_error"])


# ----------------------------------------------------------------------------------------------
# 2. Every anomaly detector WITH mandatory negative controls

class AnomalyDetectorTests(_TempWorkspaceCase):
    def _feed_lines(self, obs, timed_bodies):
        created = []
        for idx, (el_s, body) in enumerate(timed_bodies, start=1):
            t_ms = 100000.0 + el_s * 1000.0
            rendered = body.replace("{T}", "%.3f" % t_ms)
            raw = "%s | %s" % (_wall_str(self.start_local, el_s), rendered)
            created.extend(obs.process_log_line(idx, raw))
        return created

    def test_gpu_error_all_variants_and_clean_negative_control(self):
        # Negative control: clean log with info/warning lines and normal VPEV1 events -> 0 incidents.
        clean_obs = _make_observer(
            os.path.join(self.tmp, "out_gpu_clean"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        clean_incs = self._feed_lines(clean_obs, [
            (0, "=== VP LOG SESSION START ==="),
            (1, "VPEV1 t={T} kind=session build_id=BLD1 commit=abc"),
            (2, "libplacebo [info]: Initialized vulkan backend"),
            (3, "libplacebo [warn]: Shader cache miss, compiling"),
            (10, "VPEV1 t={T} kind=resync level=full cause=start seq=1 mode=on"),
            (60, "VPEV1 t={T} kind=frame_stats window_s=60.000 n=3600 p50_ms=16.600 p99_ms=17.100 max_ms=18.200"),
        ])
        self.assertEqual(clean_incs, [])
        self.assertEqual(clean_obs.total_incidents, 0)

        # Positive controls: VPEV1 gpu_error, legacy libplacebo [error]/[fatal], raw DXGI_ERROR_DEVICE_REMOVED.
        pos_obs = _make_observer(os.path.join(self.tmp, "out_gpu_pos"), cooldown_s=0.0)
        pos_incs = self._feed_lines(pos_obs, [
            # Includes DEVICE_REMOVED in what=... to verify VPEV1 gpu_error does NOT double-fire raw scan!
            (10, "VPEV1 t={T} kind=gpu_error api=d3d11 code=0x887a0005 what=DXGI_ERROR_DEVICE_REMOVED"),
            (20, "libplacebo [error]: vkQueueSubmit failed (VK_ERROR_OUT_OF_DEVICE_MEMORY)"),
            (30, "libplacebo [fatal]: swapchain unrecoverable"),
            (40, "ERROR: DXGI_ERROR_DEVICE_REMOVED during IDXGISwapChain::Present"),
        ])
        self.assertEqual(len(pos_incs), 4)
        for inc in pos_incs:
            self.assertEqual(inc["reason"], "gpu_error")
            self.assertEqual(inc["severity"], "critical")
        self.assertEqual(
            [inc["subreason"] for inc in pos_incs],
            ["d3d11:0x887a0005", "libplacebo:error", "libplacebo:fatal", "device_removed"],
        )

    def test_fallback_engaged_vpev_and_legacy_with_negative_controls(self):
        # Negative control: Fallbacks engaged: none + fallback state=released -> 0 incidents.
        neg_obs = _make_observer(os.path.join(self.tmp, "out_fb_neg"), cooldown_s=0.0)
        neg_incs = self._feed_lines(neg_obs, [
            (1, "Fallbacks engaged: none"),
            (2, "VPEV1 t={T} kind=fallback state=released id=gpu_unpack"),
        ])
        self.assertEqual(neg_incs, [])
        self.assertEqual(neg_obs.total_incidents, 0)

        # Positive control: VPEV1 state=engaged and legacy Fallbacks engaged: ... -> warning incidents.
        pos_obs = _make_observer(os.path.join(self.tmp, "out_fb_pos"), cooldown_s=0.0)
        pos_incs = self._feed_lines(pos_obs, [
            (5, "VPEV1 t={T} kind=fallback state=engaged id=gpu_unpack reason=fmt_unsupported"),
            (10, "Fallbacks engaged: VP deband (compile failed); sigma-delta dither (lut missing)"),
        ])
        self.assertEqual(len(pos_incs), 3)
        self.assertTrue(all(i["reason"] == "fallback_engaged" and i["severity"] == "warning" for i in pos_incs))
        self.assertEqual([i["subreason"] for i in pos_incs], ["gpu_unpack", "VP deband", "sigma-delta dither"])
        self.assertEqual(len(pos_obs.modules.engaged_fallbacks_list()), 3)

        # Releasing one fallback emits 0 incidents and removes it from active fallback list.
        rel_incs = self._feed_lines(pos_obs, [(15, "VPEV1 t={T} kind=fallback state=released id=gpu_unpack")])
        self.assertEqual(rel_incs, [])
        remaining_ids = [f["id"] for f in pos_obs.modules.engaged_fallbacks_list()]
        self.assertNotIn("gpu_unpack", remaining_ids)
        self.assertEqual(len(remaining_ids), 2)

    def test_drops_repeats_burst_and_transition_and_budget_negative_controls(self):
        drop_line = "VPEV1 t={T} kind=resync level=minor cause=missed_frames seq=10 mode=on"
        rep_line = "VPEV1 t={T} kind=repeat cause=late count=1"
        src_chg = "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"
        full_resync = "VPEV1 t={T} kind=resync level=full cause=in_place_source_change seq=11 mode=on"
        tick_line = "VPEV1 t={T} kind=frame_stats window_s=60.000 n=1440 p50_ms=41.667 p99_ms=42.000 max_ms=43.000"

        # Negative control (a1): burst BEFORE source_change AND BEFORE FULL resync (within -10 s) -> 0 incidents.
        obs_pre = _make_observer(
            os.path.join(self.tmp, "out_drop_pre"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_pre = self._feed_lines(obs_pre, [
            (100.0, drop_line),
            (102.0, rep_line),
            (109.0, src_chg),       # +9 s and +7 s after the two drops (inside +/-10 s!)
            (130.0, tick_line),
            (200.0, drop_line),
            (203.0, rep_line),
            (209.5, full_resync),   # +9.5 s and +6.5 s after the two drops (inside +/-10 s!)
            (230.0, tick_line),
        ])
        incs_pre.extend(obs_pre.flush())
        self.assertEqual(incs_pre, [], "drops within -10 s before source_change/FULL resync must trigger 0 incidents")

        # Negative control (a2): burst AFTER source_change AND AFTER FULL resync (within +10 s) -> 0 incidents.
        obs_post = _make_observer(
            os.path.join(self.tmp, "out_drop_post"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_post = self._feed_lines(obs_post, [
            (100.0, src_chg),
            (104.0, drop_line),
            (109.5, rep_line),
            (130.0, tick_line),
            (200.0, full_resync),
            (201.0, drop_line),
            (210.0, rep_line),
            (230.0, tick_line),
        ])
        incs_post.extend(obs_post.flush())
        self.assertEqual(incs_post, [], "drops within +10 s after source_change/FULL resync must trigger 0 incidents")

        # Negative control (b): isolated single drop/repeat within 1h budget (> 60 s apart) -> 0 incidents.
        obs_single = _make_observer(
            os.path.join(self.tmp, "out_drop_single"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_single = self._feed_lines(obs_single, [
            (100.0, drop_line),
            (120.0, tick_line),
            (165.0, rep_line),      # 65 s after first drop (> 60 s burst window) -> still weight 1
            (190.0, tick_line),
        ])
        incs_single.extend(obs_single.flush())
        self.assertEqual(incs_single, [], "isolated single drop/repeat within budget must trigger 0 incidents")

        # Positive control: exact same 2-drop burst outside +/-10 s of transitions -> triggers drops_repeats_burst!
        obs_burst = _make_observer(
            os.path.join(self.tmp, "out_drop_burst"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_burst = self._feed_lines(obs_burst, [
            (50.0, src_chg),
            (100.0, drop_line),     # +50 s after transition (steady state)
            (102.0, rep_line),
            (120.0, tick_line),     # advances past +10 s confirmation window
        ])
        self.assertEqual(len(incs_burst), 1)
        self.assertEqual(incs_burst[0]["reason"], "drops_repeats_burst")
        self.assertEqual(incs_burst[0]["severity"], "error")
        self.assertEqual(incs_burst[0]["subreason"], "steady_state_burst")

    def test_resync_anomaly_uncaused_full_and_settle_with_negative_controls(self):
        # Negative control: caused FULL resyncs + healthy resync_settle (including 5000 ms boundary) -> 0 anomalies.
        neg_obs = _make_observer(os.path.join(self.tmp, "out_resync_neg"), cooldown_s=0.0)
        neg_incs = self._feed_lines(neg_obs, [
            (1, "VPEV1 t={T} kind=resync level=full cause=start seq=1 mode=on"),
            (20, "VPEV1 t={T} kind=resync level=full cause=in_place_source_change seq=2 mode=on"),
            (21, "VPEV1 t={T} kind=resync_settle seq=2 settle_ms=180.0 settle_frames=11 drops=0 repeats=0 "
                 "relock=yes relock_frames=4 vectors=valid cause=in_place_source_change"),
            (40, "VPEV1 t={T} kind=resync level=full cause=renderer_reset seq=3 mode=on"),
            (45, "VPEV1 t={T} kind=resync_settle seq=3 settle_ms=5000.0 settle_frames=120 drops=1 repeats=0 "
                 "relock=na relock_frames=0 vectors=valid cause=renderer_reset"),
        ])
        neg_incs.extend(neg_obs.flush())
        self.assertEqual(neg_incs, [])

        # Positive controls: all 4 uncaused FULL causes (none, unknown, queue_generation_other, empty)
        # AND all 3 resync_settle failure conditions (relock=no, vectors=invalid, settle_ms > 5000).
        pos_obs = _make_observer(os.path.join(self.tmp, "out_resync_pos"), cooldown_s=0.0)
        pos_incs = self._feed_lines(pos_obs, [
            (10, "VPEV1 t={T} kind=resync level=full cause=none seq=10 mode=on"),
            (20, "VPEV1 t={T} kind=resync level=full cause=unknown seq=11 mode=on"),
            (30, "VPEV1 t={T} kind=resync level=full cause=queue_generation_other seq=12 mode=on"),
            (40, "VPEV1 t={T} kind=resync level=full seq=13 mode=on"),
            (50, "VPEV1 t={T} kind=resync_settle seq=20 settle_ms=200.0 settle_frames=12 drops=0 repeats=0 "
                 "relock=no relock_frames=0 vectors=valid cause=live_queue_reset"),
            (60, "VPEV1 t={T} kind=resync_settle seq=21 settle_ms=200.0 settle_frames=12 drops=0 repeats=0 "
                 "relock=yes relock_frames=4 vectors=invalid cause=live_queue_reset"),
            (70, "VPEV1 t={T} kind=resync_settle seq=22 settle_ms=5250.5 settle_frames=315 drops=0 repeats=0 "
                 "relock=yes relock_frames=4 vectors=valid cause=live_queue_reset"),
        ])
        self.assertEqual(len(pos_incs), 7)
        for inc in pos_incs:
            self.assertEqual(inc["reason"], "resync_anomaly")
            self.assertEqual(inc["severity"], "error")
        self.assertEqual(
            [inc["subreason"] for inc in pos_incs[:4]],
            [
                "uncaused_full:none",
                "uncaused_full:unknown",
                "uncaused_full:queue_generation_other",
                "uncaused_full:empty",
            ],
        )
        self.assertEqual(pos_incs[4]["subreason"], "relock=no")
        self.assertEqual(pos_incs[5]["subreason"], "vectors=invalid")
        self.assertIn("settle_ms=5250.5>5000", pos_incs[6]["subreason"])

    def test_frame_time_spike_sustained_and_severe_with_negative_controls(self):
        src_60 = "VPEV1 t={T} kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1000 transfer=bt709"
        src_24 = "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"

        def fstat(n_frames, p50, p99):
            return "VPEV1 t={T} kind=frame_stats window_s=60.000 n=%d p50_ms=%.3f p99_ms=%.3f max_ms=%.3f" % (
                n_frames, p50, p99, p99 + 1.0
            )

        # Negative controls (a), (b), and (c) on a single continuous observer:
        # (a) healthy 60 fps p99_ms=17.25 -> 0
        # (b) isolated single-window non-severe transient blips (21.5 ms < 2*16.667=33.333 ms) -> 0
        # (c) 60 Hz -> 23.976 Hz source_change followed by consecutive healthy 24p p99_ms=42.0 -> 0!
        neg_obs = _make_observer(
            os.path.join(self.tmp, "out_ft_neg"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        neg_incs = self._feed_lines(neg_obs, [
            (0, src_60),
            (60, fstat(3600, 16.66, 17.25)),
            (120, fstat(3600, 16.66, 17.25)),
            (180, fstat(3600, 16.66, 17.25)),
            (240, fstat(3600, 16.66, 21.50)),   # single transient blip (streak=1)
            (300, fstat(3600, 16.66, 17.25)),   # resets streak to 0
            (360, fstat(3600, 16.66, 22.00)),   # second isolated blip (streak=1)
            (420, fstat(3600, 16.66, 17.25)),
            (430, src_24),                      # 60 Hz -> 23.976 Hz switch resets p99 baseline!
            (490, fstat(1439, 41.71, 42.00)),
            (550, fstat(1439, 41.71, 42.00)),
            (610, fstat(1439, 41.71, 42.00)),
            (670, fstat(1439, 41.71, 42.00)),
        ])
        self.assertEqual(neg_incs, [], "healthy 60p, single non-severe blip, and 60->24p switch must trigger 0 spikes")

        # Positive 1: sustained p99 spike (2 consecutive windows > derived limit).
        sus_obs = _make_observer(
            os.path.join(self.tmp, "out_ft_sus"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        sus_incs = self._feed_lines(sus_obs, [
            (0, src_60),
            (60, fstat(3600, 16.66, 17.25)),
            (120, fstat(3600, 16.66, 17.25)),
            (180, fstat(3600, 16.66, 17.25)),
            (240, fstat(3600, 16.66, 21.50)),   # window 1 > limit (streak=1 -> 0 incidents)
            (300, fstat(3600, 16.66, 22.10)),   # window 2 > limit (streak=2 -> sustained_p99!)
        ])
        self.assertEqual(len(sus_incs), 1)
        self.assertEqual(sus_incs[0]["reason"], "frame_time_spike")
        self.assertEqual(sus_incs[0]["subreason"], "sustained_p99")
        self.assertEqual(sus_incs[0]["severity"], "error")

        # Positive 2: severe single-window spike (>= 2x frame period = 33.333 ms at 60 Hz) fires immediately.
        sev_obs = _make_observer(
            os.path.join(self.tmp, "out_ft_sev"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        sev_incs = self._feed_lines(sev_obs, [
            (0, src_60),
            (60, fstat(3600, 16.66, 17.25)),
            (120, fstat(3600, 16.66, 34.00)),  # >= 2 * 16.667 ms -> fires on single window!
        ])
        self.assertEqual(len(sev_incs), 1)
        self.assertEqual(sev_incs[0]["reason"], "frame_time_spike")
        self.assertEqual(sev_incs[0]["subreason"], "severe_p99")

    def test_vram_or_ram_climb_slope_and_jump_with_negative_controls(self):
        def mk_row(el_s, ram_mb, vram_mb):
            return {
                "utc": _utc_str(self.launch_utc, el_s),
                "elapsed_s": float(el_s),
                "private_bytes": float(ram_mb) * MB,
                "gpu_dedicated": float(vram_mb) * MB,
                "handles": 1200.0,
                "threads": 32.0,
            }

        # Negative control (a): flat RAM/VRAM with tiny noise + short-span micro-drift below min_delta -> 0 incidents.
        flat_obs = _make_observer(os.path.join(self.tmp, "out_mem_flat"), cooldown_s=0.0)
        flat_incs = []
        for idx, el in enumerate(range(1800, 3601, 300)):
            jitter = 0.1 if (idx % 2 == 0) else -0.1
            flat_incs.extend(flat_obs.process_csv_row(mk_row(el, 500.0 + jitter, 900.0 - jitter)))
        flat_incs.extend(flat_obs.flush())
        self.assertEqual(flat_incs, [])

        # Also check 60 s micro-climb (+0.2 MB RAM < 0.5 MB min_delta; +0.4 MB VRAM < 1.0 MB min_delta) -> 0 incidents.
        micro_obs = _make_observer(os.path.join(self.tmp, "out_mem_micro"), cooldown_s=0.0)
        micro_incs = []
        for el, r_mb, v_mb in ((1800, 500.0, 900.0), (1830, 500.1, 900.2), (1860, 500.2, 900.4)):
            micro_incs.extend(micro_obs.process_csv_row(mk_row(el, r_mb, v_mb)))
        micro_incs.extend(micro_obs.flush())
        self.assertEqual(micro_incs, [])

        # Negative control (b1) — PRE-transition (-5 s BEFORE source_change) VRAM jump (+40 MB >= 32 MB limit)
        # excluded symmetrically via +steady_window_s deferral, vs exact same unguarded CSV firing after flush()!
        pre_guarded = _make_observer(
            os.path.join(self.tmp, "out_vram_pre_guard"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        pre_unguarded = _make_observer(
            os.path.join(self.tmp, "out_vram_pre_unguard"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        for o in (pre_guarded, pre_unguarded):
            self.assertEqual(o.process_csv_row(mk_row(80.0, 500.0, 900.0)), [])
            # At t=95.0 (+40 MB VRAM jump >= 32 MB derived limit), confirmation is deferred (+10 s window).
            self.assertEqual(o.process_csv_row(mk_row(95.0, 500.0, 940.0)), [])
        # source_change arrives 5 s AFTER the jump (so the jump was -5 s BEFORE source_change!).
        self._feed_lines(pre_guarded, [
            (100.0, "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"),
        ])
        pre_guard_res = pre_guarded.flush()
        pre_unguard_res = pre_unguarded.flush()
        self.assertEqual(pre_guard_res, [], "VRAM jump -5 s before source_change must be excluded")
        self.assertEqual(len(pre_unguard_res), 1, "identical unguarded CSV must trigger vram_sudden_jump after flush()")
        self.assertEqual(pre_unguard_res[0]["subreason"], "vram_sudden_jump")
        self.assertAlmostEqual(pre_unguard_res[0]["elapsed_s"], 95.0, places=3)

        # Negative control (b2) — POST-transition (+6 s AFTER source_change) VRAM jump (+60 MB >= 32 MB limit):
        jump_protected = _make_observer(
            os.path.join(self.tmp, "out_vram_prot"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        jump_unprotected = _make_observer(
            os.path.join(self.tmp, "out_vram_unprot"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        self.assertEqual(jump_protected.process_csv_row(mk_row(95.0, 500.0, 900.0)), [])
        self.assertEqual(jump_unprotected.process_csv_row(mk_row(95.0, 500.0, 900.0)), [])

        self._feed_lines(jump_protected, [
            (100.0, "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"),
        ])
        self.assertEqual(jump_protected.process_csv_row(mk_row(106.0, 500.0, 960.0)), [])
        self.assertEqual(jump_unprotected.process_csv_row(mk_row(106.0, 500.0, 960.0)), [])
        # Advance past +steady_window_s (t=117.0 > 106.0 + 10.0) and flush:
        prot_res = jump_protected.process_csv_row(mk_row(117.0, 500.0, 960.0)) + jump_protected.flush()
        unprot_res = jump_unprotected.process_csv_row(mk_row(117.0, 500.0, 960.0)) + jump_unprotected.flush()
        self.assertEqual(prot_res, [], "VRAM jump within +/-10 s of source_change must trigger 0 incidents")
        self.assertEqual(len(unprot_res), 1, "same VRAM jump without source_change must trigger vram_sudden_jump")
        self.assertEqual(unprot_res[0]["reason"], "vram_or_ram_climb")
        self.assertEqual(unprot_res[0]["subreason"], "vram_sudden_jump")
        self.assertEqual(unprot_res[0]["severity"], "warning")

        # Derived SOAK_NOMINAL_HOURS = 8.0 jump boundary: 15.9 MB RAM / 31.9 MB VRAM -> 0; 16.0 MB RAM -> fires!
        below_jump_obs = _make_observer(os.path.join(self.tmp, "out_below_jump"), cooldown_s=0.0)
        below_jump_obs.process_csv_row(mk_row(100.0, 500.0, 900.0))
        below_jump_obs.process_csv_row(mk_row(110.0, 515.9, 931.9))
        self.assertEqual(below_jump_obs.flush(), [])

        ram_jump_obs = _make_observer(os.path.join(self.tmp, "out_ram_jump"), cooldown_s=0.0)
        ram_jump_obs.process_csv_row(mk_row(100.0, 500.0, 900.0))
        self.assertEqual(ram_jump_obs.process_csv_row(mk_row(110.0, 516.0, 900.0)), [])
        rj = ram_jump_obs.flush()
        self.assertEqual(len(rj), 1)
        self.assertEqual(rj[0]["subreason"], "ram_sudden_jump")

        # Positive post-warmup RAM & VRAM live slope > limits (2 MB/h RAM, 4 MB/h VRAM).
        slope_obs = _make_observer(os.path.join(self.tmp, "out_mem_slope"), cooldown_s=0.0)
        slope_incs = []
        # +2 MB RAM and +4 MB VRAM every 600 s = +12 MB/h RAM (>2) and +24 MB/h VRAM (>4), below jump limits.
        for step, el in enumerate((1800, 2400, 3000)):
            slope_incs.extend(slope_obs.process_csv_row(mk_row(el, 500.0 + 2.0 * step, 900.0 + 4.0 * step)))
        subreasons = {i["subreason"] for i in slope_incs}
        self.assertEqual(subreasons, {"ram_slope", "vram_slope"})
        self.assertTrue(all(i["reason"] == "vram_or_ram_climb" and i["severity"] == "warning" for i in slope_incs))

    def test_running_ols_exact_parity_with_report_linear_slope_and_transition_edge(self):
        # Edge cases: empty, single sample, and zero x-spread must return None cleanly.
        ols_empty = shadow_watch._RunningOLS()
        self.assertIsNone(ols_empty.slope())
        self.assertEqual(ols_empty.span(), 0.0)
        self.assertEqual(ols_empty.net_delta(), 0.0)
        ols_empty.add(0.5, 512.0)
        self.assertIsNone(ols_empty.slope())
        ols_same_x = shadow_watch._RunningOLS()
        ols_same_x.add(1.0, 500.0)
        ols_same_x.add(1.0, 505.0)
        self.assertIsNone(ols_same_x.slope())

        # Multi-hour numerical parity vs report.linear_slope across diverse series (including large epoch x0).
        series_cases = [
            [(0.5 + 0.05 * i, 512.0 + 2.35 * (0.05 * i) + (0.07 if i % 3 == 0 else -0.04)) for i in range(80)],
            [(10000.0 + 0.1 * i, 1024.0 - 1.75 * (0.1 * i) + (0.02 * (i % 5))) for i in range(60)],
            [(0.5, 900.0), (0.55, 900.25), (0.72, 901.10), (1.35, 904.20), (3.80, 915.90), (7.95, 933.40)],
        ]
        for pts in series_cases:
            xs = [p[0] for p in pts]
            ys = [p[1] for p in pts]
            ols = shadow_watch._RunningOLS()
            for x, y in pts:
                ols.add(x, y)
            ref_slope = report.linear_slope(xs, ys)
            self.assertIsNotNone(ref_slope)
            self.assertAlmostEqual(ols.slope(), ref_slope, places=11)
            self.assertAlmostEqual(ols.span(), xs[-1] - xs[0], places=11)
            self.assertAlmostEqual(ols.net_delta(), ys[-1] - ys[0], places=11)

        # Exact -10.0 s boundary (excluded) vs -10.5 s outside window (fires) before source_change at t=100.0.
        for tag, jump_ts, want_count in (("edge_in", 90.0, 0), ("edge_out", 89.5, 1)):
            obs_e = _make_observer(
                os.path.join(self.tmp, "out_vram_" + tag),
                capture_signal_transitions=False,
                cooldown_s=0.0,
            )
            obs_e.process_csv_row({
                "utc": _utc_str(self.launch_utc, 70.0),
                "elapsed_s": 70.0,
                "private_bytes": 500.0 * MB,
                "gpu_dedicated": 900.0 * MB,
            })
            obs_e.process_csv_row({
                "utc": _utc_str(self.launch_utc, jump_ts),
                "elapsed_s": jump_ts,
                "private_bytes": 500.0 * MB,
                "gpu_dedicated": 935.0 * MB,
            })
            got = list(self._feed_lines(obs_e, [
                (100.0, "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq"),
            ]))
            got.extend(obs_e.flush())
            self.assertEqual(len(got), want_count, tag)

    def test_settle_relock_fail_max_and_unsettled_max_nonzero_overrides(self):
        settle_seq = [
            (10.0, "VPEV1 t={T} kind=resync_settle seq=1 settle_ms=150.0 settle_frames=9 drops=0 repeats=0 "
                   "relock=no relock_frames=0 vectors=valid cause=live_queue_reset"),
            (20.0, "VPEV1 t={T} kind=resync_settle seq=2 settle_ms=160.0 settle_frames=10 drops=0 repeats=0 "
                   "relock=no relock_frames=0 vectors=valid cause=live_queue_reset"),
            (30.0, "VPEV1 t={T} kind=resync_settle seq=3 settle_ms=170.0 settle_frames=10 drops=0 repeats=0 "
                   "relock=yes relock_frames=4 vectors=invalid cause=live_queue_reset"),
        ]

        # Negative control: default thresholds (0 / 0) fire immediately on all 3 lines.
        default_obs = _make_observer(os.path.join(self.tmp, "out_settle_def"), cooldown_s=0.0)
        def_incs = self._feed_lines(default_obs, settle_seq)
        self.assertEqual(len(def_incs), 3)

        # Override thresholds: settle_relock_fail_max=2, settle_unsettled_max=1 -> first 2 relock=no & 1st invalid = 0!
        custom_th = dict(report.DEFAULTS)
        custom_th["settle_relock_fail_max"] = 2
        custom_th["settle_unsettled_max"] = 1
        custom_obs = _make_observer(
            os.path.join(self.tmp, "out_settle_custom"),
            thresholds=custom_th,
            cooldown_s=0.0,
        )
        self.assertEqual(self._feed_lines(custom_obs, settle_seq), [])

        # Exceeding each non-zero budget (3rd relock=no > 2; 2nd vectors=invalid > 1) fires resync_anomaly!
        over_incs = self._feed_lines(custom_obs, [
            (40.0, "VPEV1 t={T} kind=resync_settle seq=4 settle_ms=180.0 settle_frames=11 drops=0 repeats=0 "
                   "relock=no relock_frames=0 vectors=valid cause=live_queue_reset"),
            (50.0, "VPEV1 t={T} kind=resync_settle seq=5 settle_ms=190.0 settle_frames=11 drops=0 repeats=0 "
                   "relock=yes relock_frames=4 vectors=invalid cause=live_queue_reset"),
        ])
        self.assertEqual(len(over_incs), 2)
        self.assertEqual([i["subreason"] for i in over_incs], ["relock=no", "vectors=invalid"])

    def test_ivtc_pulldown_empirical_period_no_false_spikes_and_explicit_p99_override(self):
        src_5994 = "VPEV1 t={T} kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1001 transfer=bt709"
        src_2997 = "VPEV1 t={T} kind=source_change w=1920 h=1080 rate_num=30000 rate_den=1001 transfer=bt709"
        cad_lock = "VPEV1 t={T} kind=cadence state=locked pattern=3:2"
        cad_lost = "VPEV1 t={T} kind=cadence state=lost pattern=3:2"
        resync_poff = "VPEV1 t={T} kind=resync level=minor cause=pulldown_off seq=7 mode=on"

        def fstat(n_frames, p50, p99):
            return "VPEV1 t={T} kind=frame_stats window_s=60.000 n=%d p50_ms=%.3f p99_ms=%.3f max_ms=%.3f" % (
                n_frames, p50, p99, p99 + 1.0
            )

        # Mandatory negative control: WITHOUT kind=cadence state=locked, a 59.94 Hz stream dropping to
        # n=1439, p99_ms=42.0 ms MUST immediately fire severe_p99 (never auto-adapting on arbitrary n drops!).
        unannounced_obs = _make_observer(
            os.path.join(self.tmp, "out_ivtc_unannounced_neg"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        unannounced_incs = self._feed_lines(unannounced_obs, [
            (0, src_5994),
            (60, fstat(3596, 16.68, 17.10)),
            (120, fstat(1439, 41.70, 42.00)),
        ])
        self.assertEqual(len(unannounced_incs), 1)
        self.assertEqual(unannounced_incs[0]["reason"], "frame_time_spike")
        self.assertEqual(unannounced_incs[0]["subreason"], "severe_p99")

        # 59.94 Hz HDMI capture carrying 3:2 pulldown film with explicit VPEV1 kind=cadence state=locked,
        # unlocking via BOTH state=lost AND resync cause=pulldown_off -> ZERO false spikes!
        ivtc_obs = _make_observer(
            os.path.join(self.tmp, "out_ivtc_clean"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        ivtc_clean = self._feed_lines(ivtc_obs, [
            (0, src_5994),
            (60, fstat(3596, 16.68, 17.10)),
            (120, fstat(3596, 16.68, 17.15)),
            (130, cad_lock),                    # explicit 3:2 pulldown lock -> 23.976p film cadence (~41.708 ms)
            (180, fstat(1439, 41.70, 42.00)),
            (240, fstat(1439, 41.70, 42.00)),
            (300, fstat(1439, 41.70, 42.00)),
            (360, fstat(1439, 41.70, 42.00)),
            (370, cad_lost),                    # explicit cadence state=lost restores 59.94 Hz cadence
            (420, fstat(3596, 16.68, 17.20)),
            (480, fstat(3596, 16.68, 17.15)),
            (490, cad_lock),                    # relock 3:2 pulldown -> 23.976p film cadence
            (540, fstat(1439, 41.70, 42.00)),
            (600, fstat(1439, 41.70, 42.00)),
            (610, resync_poff),                 # resync cause=pulldown_off ALSO restores 59.94 Hz cadence
            (660, fstat(3596, 16.68, 17.15)),
            (720, fstat(3596, 16.68, 17.10)),
        ])
        self.assertEqual(ivtc_clean, [], "59.94 Hz HDMI with explicit 3:2 cadence lock/loss must produce 0 false spikes")

        # Verify BOTH state=lost and resync cause=pulldown_off genuinely restored 59.94 Hz authority:
        # feeding a 42.00 ms window after either unlock MUST immediately trigger severe_p99!
        for unlock_tag, unlock_line in (("after_lost", cad_lost), ("after_pulldown_off", resync_poff)):
            u_obs = _make_observer(
                os.path.join(self.tmp, "out_ivtc_" + unlock_tag),
                capture_signal_transitions=False,
                cooldown_s=0.0,
            )
            u_incs = self._feed_lines(u_obs, [
                (0, src_5994),
                (10, cad_lock),
                (60, fstat(1439, 41.70, 42.00)),
                (70, unlock_line),
                (120, fstat(1439, 41.70, 42.00)),
            ])
            self.assertEqual(len(u_incs), 1, unlock_tag)
            self.assertEqual(u_incs[0]["subreason"], "severe_p99", unlock_tag)

        # Locked IVTC stream with a genuine 2x-film-period stall (85.0 ms >= 2 * 41.708 ms) MUST fire severe_p99!
        stall_incs = self._feed_lines(ivtc_obs, [
            (730, cad_lock),
            (780, fstat(1439, 41.70, 42.00)),
            (840, fstat(1439, 41.70, 85.00)),
        ])
        self.assertEqual(len(stall_incs), 1)
        self.assertEqual(stall_incs[0]["subreason"], "severe_p99")

        # Legacy Pulldown: lock/lost lines on 29.97 Hz capture also lock 23.976p and restore 29.97 Hz on lost.
        leg_obs = _make_observer(
            os.path.join(self.tmp, "out_ivtc_legacy"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        self.assertEqual(self._feed_lines(leg_obs, [
            (0, src_2997),
            (10, "Pulldown: 23.976p film in 29.970 Hz (4 new of 5) (was none)"),
            (60, fstat(1439, 41.70, 42.00)),
            (120, fstat(1439, 41.70, 42.00)),
            (130, "Pulldown: lost (was 23.976p film in 29.970 Hz (4 new of 5))"),
            (180, fstat(1798, 33.37, 34.00)),
        ]), [])
        leg_stall = self._feed_lines(leg_obs, [(240, fstat(899, 66.73, 70.00))])
        self.assertEqual(len(leg_stall), 1)
        self.assertEqual(leg_stall[0]["subreason"], "severe_p99")

        # Non-vacuous CLI --frame-p99-max-ms override at 60 fps (period=16.667 ms, period*1.1=18.333 ms):
        # p99_ms=18.000 ms triggers 0 incidents WITHOUT --frame-p99-max-ms (and 0 with --frame-p99-max-ms 18.2),
        # while --frame-p99-max-ms 17.5 on the EXACT SAME log triggers sustained_p99!
        p99_log = os.path.join(self.logs_dir, "vp.log")
        with open(p99_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=1000.000 kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1000 transfer=bt709"
                % _wall_str(self.start_local, 1),
                "%s | VPEV1 t=60000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.667 p99_ms=18.000 max_ms=19.000"
                % _wall_str(self.start_local, 60),
                "%s | VPEV1 t=120000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.667 p99_ms=18.000 max_ms=19.000"
                % _wall_str(self.start_local, 120),
            ]) + "\n")

        out_no_flag = os.path.join(self.tmp, "out_p99_no_flag")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_no_flag,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--once",
        ]), 0)
        self.assertEqual(
            [e for e in _read_jsonl_file(os.path.join(out_no_flag, "shadow-events.jsonl")) if e["type"] == "incident"],
            [],
            "p99=18.0 ms at 60 fps (<= 18.333 ms) must trigger 0 incidents without --frame-p99-max-ms",
        )

        out_override_ok = os.path.join(self.tmp, "out_p99_override_ok")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_override_ok,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--frame-p99-max-ms", "18.2",
            "--once",
        ]), 0)
        self.assertEqual(
            [e for e in _read_jsonl_file(os.path.join(out_override_ok, "shadow-events.jsonl")) if e["type"] == "incident"],
            [],
        )

        out_override_hit = os.path.join(self.tmp, "out_p99_override_hit")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_override_hit,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--frame-p99-max-ms", "17.5",
            "--once",
        ]), 0)
        hit_evs = [e for e in _read_jsonl_file(os.path.join(out_override_hit, "shadow-events.jsonl"))
                   if e["type"] == "incident"]
        self.assertEqual(len(hit_evs), 1)
        self.assertEqual(hit_evs[0]["reason"], "frame_time_spike")
        self.assertEqual(hit_evs[0]["subreason"], "sustained_p99")
        self.assertIn("explicit limit 17.500 ms", hit_evs[0]["detail"])

    def test_gpu_throughput_drop_60_to_30_and_60_to_48_never_masked_by_frame_count(self):
        src_60 = "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=60000 rate_den=1000 transfer=pq"
        src_48 = "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=48000 rate_den=1000 transfer=pq"

        def fstat(n_frames, p50, p99):
            return "VPEV1 t={T} kind=frame_stats window_s=60.000 n=%d p50_ms=%.3f p99_ms=%.3f max_ms=%.3f" % (
                n_frames, p50, p99, p99 + 1.0
            )

        # 1. 60 fps source_change stalling to 30 fps (n=1800, p50_ms=33.33, p99_ms=34.00) ->
        # IMMEDIATELY triggers severe_p99 on a single window (both cold-start and after warm 60 fps baseline)!
        for tag, warm_60 in (("cold_30", False), ("warm_30", True)):
            obs_30 = _make_observer(
                os.path.join(self.tmp, "out_stall_" + tag),
                capture_signal_transitions=False,
                cooldown_s=0.0,
            )
            seq = [(0, src_60)]
            if warm_60:
                seq.extend([
                    (60, fstat(3600, 16.67, 17.20)),
                    (120, fstat(3600, 16.67, 17.20)),
                    (180, fstat(3600, 16.67, 17.20)),
                ])
            self.assertEqual(self._feed_lines(obs_30, seq), [], tag)
            stall_30 = self._feed_lines(obs_30, [(240, fstat(1800, 33.33, 34.00))])
            self.assertEqual(len(stall_30), 1, tag)
            self.assertEqual(stall_30[0]["reason"], "frame_time_spike", tag)
            self.assertEqual(stall_30[0]["subreason"], "severe_p99", tag)

        # 2. 60 fps source_change stalling to 48 fps (n=2880, p50_ms=20.83, p99_ms=21.50 x 2 windows) ->
        # triggers sustained_p99 (both cold-start without baseline pollution and after warm 60 fps baseline)!
        for tag, warm_60 in (("cold_48", False), ("warm_48", True)):
            obs_48 = _make_observer(
                os.path.join(self.tmp, "out_stall_" + tag),
                capture_signal_transitions=False,
                cooldown_s=0.0,
            )
            seq = [(0, src_60)]
            if warm_60:
                seq.extend([
                    (60, fstat(3600, 16.67, 17.20)),
                    (120, fstat(3600, 16.67, 17.20)),
                    (180, fstat(3600, 16.67, 17.20)),
                ])
            self.assertEqual(self._feed_lines(obs_48, seq), [], tag)
            # First stalled 48 fps window: streak=1 -> 0 incidents.
            self.assertEqual(self._feed_lines(obs_48, [(240, fstat(2880, 20.83, 21.50))]), [], tag)
            # Second consecutive stalled 48 fps window: streak=2 -> sustained_p99!
            stall_48 = self._feed_lines(obs_48, [(300, fstat(2880, 20.83, 21.50))])
            self.assertEqual(len(stall_48), 1, tag)
            self.assertEqual(stall_48[0]["reason"], "frame_time_spike", tag)
            self.assertEqual(stall_48[0]["subreason"], "sustained_p99", tag)
            if not warm_60:
                self.assertIsNone(obs_48._p99_baseline, "stalled 48 fps windows must never seed 60 fps _p99_baseline")

        # Negative control: genuine 48 fps source_change with the exact same n=2880, p99=21.50 windows -> 0 incidents!
        true_48_obs = _make_observer(
            os.path.join(self.tmp, "out_true_48_neg"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        self.assertEqual(self._feed_lines(true_48_obs, [
            (0, src_48),
            (60, fstat(2880, 20.83, 21.50)),
            (120, fstat(2880, 20.83, 21.50)),
            (180, fstat(2880, 20.83, 21.50)),
        ]), [])

    def test_signal_transition_sdr_hdr10_dv_and_disable_flag(self):
        seq_lines = [
            (10, "VPEV1 t={T} kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1001 transfer=bt709 dv=off"),
            (120, "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=off"),
            (240, "VPEV1 t={T} kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=tunnel"),
            (360, "Dolby Vision: handed off to HDR10 path"),
        ]
        obs_on = _make_observer(os.path.join(self.tmp, "out_sig_on"), capture_signal_transitions=True, cooldown_s=0.0)
        incs_on = self._feed_lines(obs_on, seq_lines)
        self.assertEqual(len(incs_on), 4)
        self.assertTrue(all(i["reason"] == "signal_transition" and i["severity"] == "info" for i in incs_on))
        self.assertEqual(
            [i["signal_state"]["dynamic_range"] for i in incs_on],
            ["SDR (bt709)", "HDR10", "DV (tunnel)", "handed off to HDR10 path"],
        )

        # Negative control: --no-signal-transitions (capture_signal_transitions=False) disables bundle creation.
        obs_off = _make_observer(os.path.join(self.tmp, "out_sig_off"), capture_signal_transitions=False, cooldown_s=0.0)
        incs_off = self._feed_lines(obs_off, seq_lines)
        self.assertEqual(incs_off, [])
        self.assertEqual(obs_off.signal_state["w"], 3840)

    def test_no_signal_transitions_on_legacy_dv_updates_state_and_excludes_drops(self):
        drop_a = "VPEV1 t={T} kind=resync level=minor cause=missed_frames seq=1 mode=on"
        drop_b = "VPEV1 t={T} kind=repeat cause=late count=1"
        tick_ok = "VPEV1 t={T} kind=frame_stats window_s=60.000 n=1440 p50_ms=41.667 p99_ms=42.000 max_ms=43.000"

        # With --no-signal-transitions (capture_signal_transitions=False), legacy Dolby Vision line MUST:
        #   (1) emit 0 signal_transition bundles,
        #   (2) update signal_state["dynamic_range"], AND
        #   (3) exclude steady-state drops within +/-10 s (both pre-DV -8s/-5s and post-DV +4s/+9s)!
        obs_guarded = _make_observer(
            os.path.join(self.tmp, "out_leg_dv_guard"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_guard = self._feed_lines(obs_guarded, [
            (92.0, drop_a),
            (95.0, drop_b),
            (100.0, "Dolby Vision: tunnel locked (RPU v4.0)"),
            (104.0, drop_a),
            (109.0, drop_b),
            (125.0, tick_ok),
        ])
        incs_guard.extend(obs_guarded.flush())
        self.assertEqual(incs_guard, [])
        self.assertEqual(obs_guarded.total_incidents, 0)
        self.assertEqual(obs_guarded.signal_state.get("dv"), "tunnel locked (RPU v4.0)")
        self.assertEqual(obs_guarded.signal_state.get("dynamic_range"), "DV (tunnel locked (RPU v4.0))")

        # Also verify via CLI --no-signal-transitions --once!
        cli_log = os.path.join(self.logs_dir, "vp.log")
        with open(cli_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=92000.000 kind=resync level=minor cause=missed_frames seq=1 mode=on"
                % _wall_str(self.start_local, 92),
                "%s | VPEV1 t=95000.000 kind=repeat cause=late count=1" % _wall_str(self.start_local, 95),
                "%s | Dolby Vision: tunnel locked (RPU v4.0)" % _wall_str(self.start_local, 100),
                "%s | VPEV1 t=104000.000 kind=resync level=minor cause=missed_frames seq=2 mode=on"
                % _wall_str(self.start_local, 104),
                "%s | VPEV1 t=109000.000 kind=repeat cause=late count=1" % _wall_str(self.start_local, 109),
            ]) + "\n")
        cli_out = os.path.join(self.tmp, "out_leg_dv_cli")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", cli_out,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--once",
        ]), 0)
        cli_evs = _read_jsonl_file(os.path.join(cli_out, "shadow-events.jsonl"))
        self.assertEqual([e for e in cli_evs if e["type"] == "incident"], [])
        health_ev = [e for e in cli_evs if e["type"] == "health"][-1]
        self.assertEqual(health_ev["signal_state"]["dynamic_range"], "DV (tunnel locked (RPU v4.0))")

        # Mandatory negative control: exact same drop timestamps WITHOUT the legacy DV line -> fires burst!
        obs_unguarded = _make_observer(
            os.path.join(self.tmp, "out_leg_dv_unguard"),
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        incs_unguard = self._feed_lines(obs_unguarded, [
            (92.0, drop_a),
            (95.0, drop_b),
            (104.0, drop_a),
            (109.0, drop_b),
            (125.0, tick_ok),
        ])
        incs_unguard.extend(obs_unguarded.flush())
        self.assertGreaterEqual(len(incs_unguard), 1)
        self.assertEqual(incs_unguard[0]["reason"], "drops_repeats_burst")

    def test_periodic_heartbeat_writes_info_bundle(self):
        # Negative control: heartbeat_minutes=0.0 writes ZERO incident bundles even over a full hour,
        # while health_interval_s=60.0 emits periodic health records in shadow-events.jsonl!
        obs_off = _make_observer(
            os.path.join(self.tmp, "out_hb_off"),
            working_dir=self.work_dir,
            heartbeat_minutes=0.0,
            health_interval_s=60.0,
            cooldown_s=0.0,
        )
        for el in (30.0, 60.0, 90.0, 120.0, 600.0, 3600.0):
            self.assertEqual(obs_off.maybe_tick(elapsed_s=el), [])
        self.assertEqual(obs_off.total_incidents, 0)
        self.assertEqual(os.listdir(obs_off.incidents_dir), [])
        health_evs = [e for e in _read_jsonl_file(obs_off.events_path) if e["type"] == "health"]
        self.assertEqual([e["elapsed_s"] for e in health_evs], [60.0, 120.0, 600.0, 3600.0])

        # Positive control: heartbeat_minutes=5.0 writes real on-disk bundle directories (bypassing 600s cooldown).
        obs = _make_observer(
            os.path.join(self.tmp, "out_hb"),
            working_dir=self.work_dir,
            heartbeat_minutes=5.0,
            health_interval_s=60.0,
            cooldown_s=600.0,
        )
        self.assertEqual(obs.maybe_tick(elapsed_s=299.9), [])
        hb1 = obs.maybe_tick(elapsed_s=300.0)
        self.assertEqual(len(hb1), 1)
        self.assertEqual(hb1[0]["reason"], "periodic_heartbeat")
        self.assertEqual(hb1[0]["severity"], "info")
        self.assertEqual(obs.maybe_tick(elapsed_s=599.0), [])
        hb2 = obs.maybe_tick(elapsed_s=600.0)
        self.assertEqual(len(hb2), 1)
        self.assertEqual(hb2[0]["seq"], 2)

        hb_dirs = sorted(os.listdir(obs.incidents_dir))
        self.assertEqual(len(hb_dirs), 2)
        for dname in hb_dirs:
            bpath = os.path.join(obs.incidents_dir, dname)
            self.assertTrue(os.path.isfile(os.path.join(bpath, "incident.json")))
            self.assertTrue(os.path.isfile(os.path.join(bpath, "log_context.txt")))
            self.assertTrue(os.path.isfile(os.path.join(bpath, "vpv_cfg_snapshot.cfg")))


# ----------------------------------------------------------------------------------------------
# 3. Cooldown & rate-limiting + 4. Disk-cap & incident-count enforcement

class CooldownAndCapEnforcementTests(_TempWorkspaceCase):
    def test_cooldown_suppresses_duplicates_allows_distinct_keys_and_reports_counts(self):
        obs = _make_observer(self.out_dir, cooldown_s=30.0)
        obs.emit_session_start()

        # First GPU error fires at t=10.
        i1 = obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:1", detail="first", event_ts=10.0,
            cooldown_key=("gpu_error", "d3d11", "1"),
        )
        self.assertIsNotNone(i1)
        self.assertEqual(i1["suppressed_since_last"], 0)

        # Two duplicates of the same key within 30 s are suppressed.
        self.assertIsNone(obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:1", detail="dup1", event_ts=15.0,
            cooldown_key=("gpu_error", "d3d11", "1"),
        ))
        self.assertIsNone(obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:1", detail="dup2", event_ts=39.9,
            cooldown_key=("gpu_error", "d3d11", "1"),
        ))
        self.assertEqual(obs.suppressed_total, 2)

        # Distinct key at t=20 (inside key 1's cooldown) MUST fire immediately!
        i_other = obs.trigger_incident(
            reason="fallback_engaged", subreason="gpu_unpack", detail="distinct", event_ts=20.0,
            cooldown_key=("fallback_engaged", "gpu_unpack"),
        )
        self.assertIsNotNone(i_other)
        self.assertEqual(i_other["suppressed_since_last"], 0)

        # At t=40.0 (elapsed 30.0 s >= cooldown_s), key 1 fires again and reports suppressed_since_last=2!
        i2 = obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:1", detail="after_cooldown", event_ts=40.0,
            cooldown_key=("gpu_error", "d3d11", "1"),
        )
        self.assertIsNotNone(i2)
        self.assertEqual(i2["suppressed_since_last"], 2)

        # Subsequent firing after another cooldown with 0 intervening duplicates resets suppressed_since_last to 0.
        i3 = obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:1", detail="clean_repeat", event_ts=75.0,
            cooldown_key=("gpu_error", "d3d11", "1"),
        )
        self.assertIsNotNone(i3)
        self.assertEqual(i3["suppressed_since_last"], 0)
        self.assertEqual(obs.suppressed_total, 2)

        obs.emit_health(elapsed_s=80.0)
        obs.emit_session_end(elapsed_s=85.0)
        events = _read_jsonl_file(obs.events_path)
        inc_evs = [e for e in events if e["type"] == "incident" and e["reason"] == "gpu_error"]
        self.assertEqual([e["suppressed_since_last"] for e in inc_evs], [0, 2, 0])
        health_ev = [e for e in events if e["type"] == "health"][0]
        end_ev = [e for e in events if e["type"] == "session_end"][0]
        self.assertEqual(health_ev["suppressed_total"], 2)
        self.assertEqual(end_ev["suppressed_total"], 2)

    def test_detector_cooldown_coalesces_varying_settle_ms_and_legacy_dv_lines(self):
        # 1. Slow resync_settle through process_log_line() with varying float settle_ms (5100.1..5100.5 ms) over 5 s:
        slow_lines = [
            (10 + k, "VPEV1 t=%d.000 kind=resync_settle seq=%d settle_ms=%.1f settle_frames=300 drops=0 repeats=0 "
                     "relock=yes relock_frames=4 vectors=valid cause=live_queue_reset"
                     % ((10 + k) * 1000, k + 1, 5100.1 + 0.1 * k))
            for k in range(5)
        ]

        # Negative control: cooldown_s=0.0 emits all 5 slow resync_settle incidents.
        obs_unthrottled = _make_observer(os.path.join(self.tmp, "cd_settle_unthr"), cooldown_s=0.0)
        unthr_created = []
        for idx, (el_s, body) in enumerate(slow_lines, start=1):
            unthr_created.extend(obs_unthrottled.process_log_line(idx, "%s | %s" % (_wall_str(self.start_local, el_s), body)))
        self.assertEqual(len(unthr_created), 5)

        # Positive proof: cooldown_s=30.0 coalesces all 5 varying floats into 1 bounded categorical key!
        obs = _make_observer(os.path.join(self.tmp, "cd_settle_thr"), cooldown_s=30.0)
        created = []
        for idx, (el_s, body) in enumerate(slow_lines, start=1):
            created.extend(obs.process_log_line(idx, "%s | %s" % (_wall_str(self.start_local, el_s), body)))
        self.assertEqual(len(created), 1)
        self.assertEqual(len(obs._cooldowns), 1)
        self.assertEqual(obs.suppressed_total, 4)

        # After 30 s cooldown expires (t=41s >= 10s + 30s), next slow settle fires with suppressed_since_last=4!
        after_cd = obs.process_log_line(
            6,
            "%s | VPEV1 t=41000.000 kind=resync_settle seq=6 settle_ms=5100.9 settle_frames=300 drops=0 repeats=0 "
            "relock=yes relock_frames=4 vectors=valid cause=live_queue_reset" % _wall_str(self.start_local, 41),
        )
        self.assertEqual(len(after_cd), 1)
        self.assertEqual(after_cd[0]["suppressed_since_last"], 4)

        # Distinct categorical tag (relock=no -> relock_fail) inside slow_settle's cooldown MUST fire immediately!
        relock_inc = obs.process_log_line(
            7,
            "%s | VPEV1 t=42000.000 kind=resync_settle seq=7 settle_ms=120.0 settle_frames=8 drops=0 repeats=0 "
            "relock=no relock_frames=0 vectors=valid cause=live_queue_reset" % _wall_str(self.start_local, 42),
        )
        self.assertEqual(len(relock_inc), 1)
        self.assertEqual(relock_inc[0]["subreason"], "relock=no")

        # 2. Legacy DV "tunnel locked (...)" lines with varying parenthetical metadata over 4 s:
        dv_lines = [
            (20, "Dolby Vision: tunnel locked (RPU v2.9, L1 min=0.005 max=1000)"),
            (21, "Dolby Vision: tunnel locked (RPU v2.9, L1 min=0.010 max=800)"),
            (22, "Dolby Vision: tunnel locked (RPU v4.0, scene=142)"),
            (23, "Dolby Vision: tunnel locked (frame=9912, crc=0xdead)"),
        ]
        obs_dv_unthr = _make_observer(os.path.join(self.tmp, "cd_dv_unthr"), cooldown_s=0.0)
        dv_unthr = []
        for idx, (el_s, body) in enumerate(dv_lines, start=1):
            dv_unthr.extend(obs_dv_unthr.process_log_line(idx, "%s | %s" % (_wall_str(self.start_local, el_s), body)))
        self.assertEqual(len(dv_unthr), 4)

        obs_dv = _make_observer(os.path.join(self.tmp, "cd_dv_thr"), cooldown_s=30.0)
        dv_created = []
        for idx, (el_s, body) in enumerate(dv_lines, start=1):
            dv_created.extend(obs_dv.process_log_line(idx, "%s | %s" % (_wall_str(self.start_local, el_s), body)))
        self.assertEqual(len(dv_created), 1)
        self.assertEqual(len(obs_dv._cooldowns), 1)
        self.assertEqual(obs_dv.suppressed_total, 3)

        # Distinct DV category (hdr10_handoff) fires immediately inside tunnel_locked cooldown!
        handoff = obs_dv.process_log_line(
            5, "%s | Dolby Vision: handed off to HDR10 path" % _wall_str(self.start_local, 24)
        )
        self.assertEqual(len(handoff), 1)
        self.assertEqual(len(obs_dv._cooldowns), 2)

    def test_max_cooldown_keys_strictly_bounded_at_1024(self):
        obs = _make_observer(
            os.path.join(self.tmp, "cd_bound"),
            max_incidents=4,
            cooldown_s=30.0,
        )
        flood_count = shadow_watch.MAX_COOLDOWN_KEYS + 200
        for idx in range(flood_count):
            el_s = 10.0 + idx * 0.002  # all within ~2.4 s (< 30 s cooldown)
            raw = "%s | VPEV1 t=%.3f kind=fallback state=engaged id=fb_dyn_%d reason=flood" % (
                _wall_str(self.start_local, int(el_s)), el_s * 1000.0, idx
            )
            obs.process_log_line(idx + 1, raw)
            self.assertLessEqual(len(obs._cooldowns), shadow_watch.MAX_COOLDOWN_KEYS)

        self.assertEqual(len(obs._cooldowns), shadow_watch.MAX_COOLDOWN_KEYS)
        # Most recent key remains active in _cooldowns (suppressed on immediate repeat), oldest was evicted.
        newest_key = ("fallback_engaged", "fb_dyn_%d" % (flood_count - 1))
        oldest_key = ("fallback_engaged", "fb_dyn_0")
        self.assertIn(newest_key, obs._cooldowns)
        self.assertNotIn(oldest_key, obs._cooldowns)
        prev_suppressed = obs.suppressed_total
        dup = obs.process_log_line(
            flood_count + 1,
            "%s | VPEV1 t=15000.000 kind=fallback state=engaged id=fb_dyn_%d reason=dup"
            % (_wall_str(self.start_local, 15), flood_count - 1),
        )
        self.assertEqual(dup, [])
        self.assertEqual(obs.suppressed_total, prev_suppressed + 1)

        # Advancing past cooldown_s (+40 s) purges all expired entries before inserting the new key.
        obs.process_log_line(
            flood_count + 2,
            "%s | VPEV1 t=60000.000 kind=fallback state=engaged id=fb_after_expiry reason=fresh"
            % _wall_str(self.start_local, 60),
        )
        self.assertEqual(len(obs._cooldowns), 1)

    def test_max_incidents_prunes_oldest_info_before_critical_error_then_fifo(self):
        obs = _make_observer(self.out_dir, max_incidents=3, max_bundle_mb=50.0, cooldown_s=0.0)
        # Seed 3 bundles: #1 critical, #2 info, #3 info.
        obs.trigger_incident(reason="gpu_error", subreason="c1", event_ts=1.0)
        obs.trigger_incident(reason="signal_transition", subreason="i2", event_ts=2.0)
        obs.trigger_incident(reason="periodic_heartbeat", subreason="i3", event_ts=3.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 2, 3])

        # #4 error arrives -> must prune #2 (oldest info), preserving #1 (critical)!
        obs.trigger_incident(reason="resync_anomaly", subreason="e4", event_ts=4.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 3, 4])

        # #5 warning arrives -> must prune #3 (remaining info), preserving #1 and #4!
        obs.trigger_incident(reason="fallback_engaged", subreason="w5", event_ts=5.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 4, 5])

        # #6 critical arrives -> strict priority (info -> warning -> error -> critical) prunes #5 (warning)!
        obs.trigger_incident(reason="gpu_error", subreason="c6", event_ts=6.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 4, 6])

        # #7 critical arrives -> prunes #4 (error) before any critical!
        obs.trigger_incident(reason="gpu_error", subreason="c7", event_ts=7.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 6, 7])

        # #8 critical arrives -> all 3 retained bundles are critical, so FIFO prunes #1 (oldest critical)!
        obs.trigger_incident(reason="gpu_error", subreason="c8", event_ts=8.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [6, 7, 8])

        on_disk = sorted(os.listdir(obs.incidents_dir))
        self.assertEqual(len(on_disk), 3)
        self.assertFalse(any(n.startswith(".tmp_") for n in on_disk))
        seqs_on_disk = sorted(int(n.split("_", 1)[0]) for n in on_disk)
        self.assertEqual(seqs_on_disk, [6, 7, 8])

        prunes = [e for e in _read_jsonl_file(obs.events_path) if e["type"] == "cap_prune"]
        self.assertEqual(len(prunes), 5)
        self.assertEqual([p["pruned_severity"] for p in prunes], ["info", "info", "warning", "error", "critical"])
        self.assertTrue(all(p["reason"] == "max_incidents" for p in prunes))

    def test_warning_flood_never_evicts_critical_and_rmtree_oserror_keeps_bundles(self):
        # 1. max_incidents=2 with seq #1 critical + seq #2..#4 warning preserves seq #1 critical!
        obs_wf = _make_observer(os.path.join(self.tmp, "wf_keep_crit"), max_incidents=2, cooldown_s=0.0)
        obs_wf.trigger_incident(reason="gpu_error", subreason="c1", event_ts=1.0)
        obs_wf.trigger_incident(reason="fallback_engaged", subreason="w2", event_ts=2.0)
        obs_wf.trigger_incident(reason="fallback_engaged", subreason="w3", event_ts=3.0)
        obs_wf.trigger_incident(reason="vram_or_ram_climb", subreason="w4", event_ts=4.0)
        self.assertEqual([b["seq"] for b in obs_wf._bundles], [1, 4])
        wf_disk_seqs = sorted(int(n.split("_", 1)[0]) for n in os.listdir(obs_wf.incidents_dir))
        self.assertEqual(wf_disk_seqs, [1, 4])

        # 2. 2 criticals + incoming warning (and error) preserves BOTH criticals and emits cap_notice!
        obs_two_crit = _make_observer(os.path.join(self.tmp, "wf_two_crit"), max_incidents=2, cooldown_s=0.0)
        obs_two_crit.trigger_incident(reason="gpu_error", subreason="c1", event_ts=1.0)
        obs_two_crit.trigger_incident(reason="gpu_error", subreason="c2", event_ts=2.0)
        self.assertIsNone(obs_two_crit.trigger_incident(reason="fallback_engaged", subreason="w3", event_ts=3.0))
        self.assertIsNone(obs_two_crit.trigger_incident(reason="resync_anomaly", subreason="e4", event_ts=4.0))
        self.assertEqual([b["seq"] for b in obs_two_crit._bundles], [1, 2])
        tc_disk = sorted(os.listdir(obs_two_crit.incidents_dir))
        self.assertEqual([int(n.split("_", 1)[0]) for n in tc_disk], [1, 2])
        self.assertFalse(any(n.startswith(".tmp_") for n in tc_disk))
        tc_notices = [e for e in _read_jsonl_file(obs_two_crit.events_path) if e["type"] == "cap_notice"]
        self.assertEqual(len(tc_notices), 2)
        self.assertEqual([n["skipped_severity"] for n in tc_notices], ["warning", "error"])
        self.assertTrue(all("preserved higher-severity" in n["detail"] for n in tc_notices))

        # 3. shutil.rmtree OSError during victim pruning emits cap_notice WITHOUT popping _bundles!
        obs_rmerr = _make_observer(os.path.join(self.tmp, "wf_rmtree_err"), max_incidents=1, cooldown_s=0.0)
        obs_rmerr.trigger_incident(reason="fallback_engaged", subreason="w1", event_ts=1.0)
        victim_path = obs_rmerr._bundles[0]["path"]
        real_rmtree = shutil.rmtree

        def fail_on_victim(path, *args, **kwargs):
            if os.path.abspath(path) == os.path.abspath(victim_path):
                raise PermissionError("victim_bundle_locked")
            return real_rmtree(path, *args, **kwargs)

        with mock.patch("shadow_watch.shutil.rmtree", side_effect=fail_on_victim):
            res = obs_rmerr.trigger_incident(reason="gpu_error", subreason="c2", event_ts=2.0)
        self.assertIsNone(res)
        self.assertEqual(len(obs_rmerr._bundles), 1, "failed rmtree must not pop victim from _bundles")
        self.assertEqual(obs_rmerr._bundles[0]["seq"], 1)
        self.assertTrue(os.path.isdir(victim_path))
        rm_disk = os.listdir(obs_rmerr.incidents_dir)
        self.assertEqual(len(rm_disk), 1)
        self.assertFalse(any(n.startswith(".tmp_") for n in rm_disk))
        rm_notices = [e for e in _read_jsonl_file(obs_rmerr.events_path) if e["type"] == "cap_notice"]
        self.assertEqual(len(rm_notices), 1)
        self.assertEqual(rm_notices[0]["skipped_reason"], "gpu_error")
        self.assertEqual(rm_notices[0]["skipped_severity"], "critical")
        self.assertIn("victim_bundle_locked", rm_notices[0]["detail"])

    def test_max_bundle_mb_enforces_byte_ceiling_and_prunes_info_first(self):
        # High-entropy SHA-256 stream so PNG is genuinely ~12 KB after zlib compression.
        w, h = 64, 64
        need = w * h * 3
        blocks = [hashlib.sha256(struct.pack(">I", blk)).digest() for blk in range((need // 32) + 1)]
        rgb = b"".join(blocks)[:need]

        def cap_ok(_pid, out_path):
            shadow_watch.write_png_rgb(out_path, w, h, rgb)
            return "ok", "printwindow_full"

        # Probe single bundle size first, then set cap to fit 2 bundles but NOT 3.
        probe_dir = os.path.join(self.tmp, "probe")
        probe_obs = _make_observer(probe_dir, screenshots_enabled=True, capture_fn=cap_ok, cooldown_s=0.0)
        probe_obs.trigger_incident(reason="gpu_error", subreason="probe", event_ts=1.0)
        one_bundle_bytes = probe_obs._total_bundle_bytes
        self.assertGreater(one_bundle_bytes, 8000)

        cap_mb = (one_bundle_bytes * 2.4) / float(MB)
        obs = _make_observer(
            self.out_dir,
            max_incidents=100,
            max_bundle_mb=cap_mb,
            screenshots_enabled=True,
            capture_fn=cap_ok,
            cooldown_s=0.0,
        )
        obs.trigger_incident(reason="gpu_error", subreason="crit1", event_ts=1.0)          # seq 1 (critical)
        obs.trigger_incident(reason="signal_transition", subreason="info2", event_ts=2.0)  # seq 2 (info)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 2])

        # Adding seq 3 (error) exceeds max_bundle_bytes -> seq 2 (info) pruned, seq 1 (critical) preserved!
        obs.trigger_incident(reason="resync_anomaly", subreason="err3", event_ts=3.0)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 3])

        actual_disk_bytes = shadow_watch.ShadowObserver._dir_size(obs.incidents_dir)
        self.assertLessEqual(actual_disk_bytes, obs.max_bundle_bytes)
        prunes = [e for e in _read_jsonl_file(obs.events_path) if e["type"] == "cap_prune"]
        self.assertEqual(len(prunes), 1)
        self.assertEqual(prunes[0]["reason"], "max_bundle_mb")
        self.assertEqual(prunes[0]["pruned_severity"], "info")

    def test_single_bundle_exceeding_tiny_max_bundle_mb_emits_cap_notice_and_leaves_no_tmp(self):
        # 0.0001 MiB (~104 bytes) is smaller than even incident.json alone.
        obs = _make_observer(self.out_dir, max_incidents=50, max_bundle_mb=0.0001, cooldown_s=0.0)
        res = obs.trigger_incident(reason="gpu_error", subreason="tiny_cap", detail="cannot fit", event_ts=1.0)
        self.assertIsNone(res)
        self.assertEqual(obs.total_incidents, 0)
        self.assertEqual(os.listdir(obs.incidents_dir), [], "must leave zero bundles and zero .tmp_* dirs")
        self.assertLessEqual(shadow_watch.ShadowObserver._dir_size(obs.incidents_dir), obs.max_bundle_bytes)

        events = _read_jsonl_file(obs.events_path)
        notices = [e for e in events if e["type"] == "cap_notice"]
        self.assertEqual(len(notices), 1)
        self.assertEqual(notices[0]["skipped_reason"], "gpu_error")

    def test_resume_scans_existing_bundles_and_preserves_seq_and_severity_priority(self):
        obs1 = _make_observer(self.out_dir, max_incidents=2, cooldown_s=0.0)
        obs1.trigger_incident(reason="gpu_error", subreason="crit1", event_ts=1.0)
        obs1.trigger_incident(reason="signal_transition", subreason="info2", event_ts=2.0)

        # Restart observer on existing out_dir: must resume at seq=3 and prune seq=2 (info) before seq=1 (critical).
        obs2 = _make_observer(self.out_dir, max_incidents=2, cooldown_s=0.0)
        m3 = obs2.trigger_incident(reason="resync_anomaly", subreason="err3", event_ts=3.0)
        self.assertEqual(m3["seq"], 3)
        self.assertEqual([b["seq"] for b in obs2._bundles], [1, 3])
        disk_seqs = sorted(int(n.split("_", 1)[0]) for n in os.listdir(obs2.incidents_dir))
        self.assertEqual(disk_seqs, [1, 3])

        # 5-digit seq boundary (#9999 vs #10000): lexicographically "10000_..." < "9999_...",
        # so resume scan and digest MUST sort numerically by seq (evicting oldest #9999, NOT #10000!).
        high_dir = os.path.join(self.tmp, "resume_5digit")
        obs_hi1 = _make_observer(high_dir, max_incidents=2, cooldown_s=0.0)
        obs_hi1._next_seq = 9999
        obs_hi1.trigger_incident(reason="signal_transition", subreason="s9999", event_ts=10.0)
        obs_hi1.trigger_incident(reason="periodic_heartbeat", subreason="s10000", event_ts=20.0)
        raw_names = sorted(os.listdir(obs_hi1.incidents_dir))
        # Confirm lexicographical order puts 10000 BEFORE 9999 (proving the hazard is real!).
        self.assertTrue(raw_names[0].startswith("10000_"))
        self.assertTrue(raw_names[1].startswith("9999_"))

        # Check shadow_digest numeric ordering across the 9999 -> 10000 boundary.
        dj_hi = shadow_digest.generate_digest(high_dir)
        self.assertEqual([inc["seq"] for inc in dj_hi["incidents"]], [9999, 10000])

        # Resume observer on high_dir and trigger #10001 (info): must prune oldest #9999, keeping [10000, 10001]!
        obs_hi2 = _make_observer(high_dir, max_incidents=2, cooldown_s=0.0)
        self.assertEqual([b["seq"] for b in obs_hi2._bundles], [9999, 10000])
        self.assertEqual(obs_hi2._next_seq, 10001)
        m_10001 = obs_hi2.trigger_incident(reason="signal_transition", subreason="s10001", event_ts=30.0)
        self.assertEqual(m_10001["seq"], 10001)
        self.assertEqual([b["seq"] for b in obs_hi2._bundles], [10000, 10001])
        hi_disk_seqs = sorted(int(n.split("_", 1)[0]) for n in os.listdir(obs_hi2.incidents_dir))
        self.assertEqual(hi_disk_seqs, [10000, 10001])

    def test_max_bundle_mb_non_destructive_precheck_preserves_info_bundles_when_warning_cannot_fit_with_critical(self):
        # High-entropy 64x64 PNG (~12 KB) for screenshot-bearing bundles vs ~1.2 KB screenshot-less info bundles.
        w, h = 64, 64
        need = w * h * 3
        blocks = [hashlib.sha256(struct.pack(">I", blk)).digest() for blk in range((need // 32) + 1)]
        rgb = b"".join(blocks)[:need]
        want_shot = [True]

        def toggle_shot(_pid, out_path):
            if want_shot[0]:
                shadow_watch.write_png_rgb(out_path, w, h, rgb)
                return "ok", "printwindow_full"
            return "unavailable:no_window", "none"

        # Probe exact on-disk sizes of a screenshot bundle vs a screenshot-less info bundle.
        probe_dir = os.path.join(self.tmp, "probe_nondestructive")
        probe_obs = _make_observer(probe_dir, screenshots_enabled=True, capture_fn=toggle_shot, cooldown_s=0.0)
        probe_obs.trigger_incident(reason="gpu_error", subreason="p_crit", event_ts=1.0)
        crit_bytes = probe_obs._bundles[-1]["bytes"]
        want_shot[0] = False
        probe_obs.trigger_incident(reason="signal_transition", subreason="p_info", event_ts=2.0)
        info_bytes = probe_obs._bundles[-1]["bytes"]
        self.assertGreater(crit_bytes, info_bytes * 4)

        # Set max_bundle_mb so:
        #   - [#1 critical (PNG), #2 info, #3 info] fit comfortably,
        #   - incoming #4 warning WITH PNG fits < max_bundle_bytes on its own,
        #   - BUT (#1 critical + #4 warning WITH PNG) > max_bundle_bytes!
        cap_bytes = crit_bytes + 2 * info_bytes + 512
        self.assertGreater(cap_bytes, crit_bytes + info_bytes)
        self.assertLess(cap_bytes, 2 * crit_bytes)

        obs = _make_observer(
            os.path.join(self.tmp, "out_nondestructive_cap"),
            max_incidents=100,
            max_bundle_mb=cap_bytes / float(MB),
            screenshots_enabled=True,
            capture_fn=toggle_shot,
            cooldown_s=0.0,
        )
        want_shot[0] = True
        self.assertIsNotNone(obs.trigger_incident(reason="gpu_error", subreason="crit1", event_ts=1.0))
        want_shot[0] = False
        self.assertIsNotNone(obs.trigger_incident(reason="signal_transition", subreason="info2", event_ts=2.0))
        self.assertIsNotNone(obs.trigger_incident(reason="periodic_heartbeat", subreason="info3", event_ts=3.0))
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 2, 3])
        info2_path = obs._bundles[1]["path"]
        info3_path = obs._bundles[2]["path"]

        # Incoming #4 warning WITH PNG fits alone (< max_bundle_bytes), yet critical + warning > max_bundle_bytes:
        # MUST emit cap_notice, emit 0 cap_prune, and leave BOTH #2 and #3 completely intact on disk!
        want_shot[0] = True
        rejected = obs.trigger_incident(reason="fallback_engaged", subreason="warn4_big", event_ts=4.0)
        self.assertIsNone(rejected)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 2, 3])
        self.assertTrue(os.path.isdir(info2_path), "bundle #2 (info) was destructively deleted on rejected warning")
        self.assertTrue(os.path.isdir(info3_path), "bundle #3 (info) was destructively deleted on rejected warning")
        self.assertTrue(os.path.isfile(os.path.join(info2_path, "incident.json")))
        self.assertTrue(os.path.isfile(os.path.join(info3_path, "incident.json")))
        self.assertFalse(any(n.startswith(".tmp_") for n in os.listdir(obs.incidents_dir)))

        evs_after_reject = _read_jsonl_file(obs.events_path)
        self.assertEqual([e for e in evs_after_reject if e["type"] == "cap_prune"], [])
        notices = [e for e in evs_after_reject if e["type"] == "cap_notice"]
        self.assertEqual(len(notices), 1)
        self.assertEqual(notices[0]["skipped_reason"], "fallback_engaged")
        self.assertEqual(notices[0]["skipped_severity"], "warning")

        # Same-observer positive control: a compact #4 warning (no PNG) where critical + warning <= max_bundle_bytes
        # cleanly prunes ONLY #2 (oldest info) and commits #4!
        want_shot[0] = False
        accepted = obs.trigger_incident(reason="fallback_engaged", subreason="warn4_small", event_ts=5.0)
        self.assertIsNotNone(accepted)
        self.assertEqual([b["seq"] for b in obs._bundles], [1, 3, 4])
        self.assertFalse(os.path.exists(info2_path))
        self.assertTrue(os.path.isdir(info3_path))

    def test_cooldown_committed_only_after_atomic_replace_preserves_retry_and_suppressed_count(self):
        obs = _make_observer(os.path.join(self.tmp, "out_cd_atomic"), max_bundle_mb=50.0, cooldown_s=30.0)

        # Seed initial firing at t=10.0, then suppress 2 duplicates at t=15.0 and t=20.0.
        m1 = obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=10.0)
        self.assertIsNotNone(m1)
        self.assertEqual(m1["suppressed_since_last"], 0)
        self.assertIsNone(obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=15.0))
        self.assertIsNone(obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=20.0))
        self.assertEqual(obs.suppressed_total, 2)

        # (a) At t=45.0 (past 30s cooldown), force cap rejection: must NOT commit cooldown or wipe suppressed=2!
        saved_cap = obs.max_bundle_bytes
        obs.max_bundle_bytes = 64
        try:
            self.assertIsNone(obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=45.0))
        finally:
            obs.max_bundle_bytes = saved_cap

        # Retry exact same (reason, subreason) at t+1s (t=46.0): MUST succeed and preserve suppressed_since_last=2!
        m2 = obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=46.0)
        self.assertIsNotNone(m2, "cap-rejected incident must not start cooldown window")
        self.assertEqual(m2["suppressed_since_last"], 2)

        # Suppress 3 duplicates inside [46.0, 76.0) cooldown window.
        for dup_t in (50.0, 55.0, 60.0):
            self.assertIsNone(obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=dup_t))
        self.assertEqual(obs.suppressed_total, 5)

        # (b) At t=80.0 (past cooldown), force exception on os.replace: must NOT commit cooldown or wipe suppressed=3!
        with mock.patch("shadow_watch.os.replace", side_effect=OSError("simulated_atomic_replace_failure")):
            with self.assertRaises(OSError):
                obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=80.0)
        self.assertFalse(any(n.startswith(".tmp_") for n in os.listdir(obs.incidents_dir)))

        # Retry exact same (reason, subreason) at t+1s (t=81.0): MUST succeed and preserve suppressed_since_last=3!
        m3 = obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=81.0)
        self.assertIsNotNone(m3, "exception-aborted incident must not start cooldown window")
        self.assertEqual(m3["suppressed_since_last"], 3)

        # Mandatory negative control: once t=81.0 genuinely committed, t+1s (t=82.0) IS suppressed!
        self.assertIsNone(obs.trigger_incident(reason="fallback_engaged", subreason="gpu_unpack", event_ts=82.0))
        self.assertEqual(obs.suppressed_total, 6)

        # Also check brand-new key (never previously committed): cap-reject at t=100s + exception at t=101s -> fires at t=102s!
        obs.max_bundle_bytes = 64
        try:
            self.assertIsNone(obs.trigger_incident(reason="gpu_error", subreason="d3d11:fresh", event_ts=100.0))
        finally:
            obs.max_bundle_bytes = saved_cap
        with mock.patch("shadow_watch.os.replace", side_effect=OSError("fresh_key_replace_fail")):
            with self.assertRaises(OSError):
                obs.trigger_incident(reason="gpu_error", subreason="d3d11:fresh", event_ts=101.0)
        m_fresh = obs.trigger_incident(reason="gpu_error", subreason="d3d11:fresh", event_ts=102.0)
        self.assertIsNotNone(m_fresh)
        self.assertEqual(m_fresh["suppressed_since_last"], 0)

    def test_resume_unreadable_and_utf8_bom_incident_json_preserves_critical_severity_and_scan_errors(self):
        res_dir = os.path.join(self.tmp, "resume_corrupt_and_bom")
        seed = _make_observer(res_dir, max_incidents=5, cooldown_s=0.0)
        seed.trigger_incident(reason="signal_transition", subreason="will_corrupt", event_ts=1.0)
        seed.trigger_incident(reason="signal_transition", subreason="will_delete_json", event_ts=2.0)
        seed.trigger_incident(reason="fallback_engaged", subreason="utf8_bom_warn", event_ts=3.0)

        b1_path = seed._bundles[0]["path"]
        b2_path = seed._bundles[1]["path"]
        b3_path = seed._bundles[2]["path"]

        # Corrupt bundle 1's incident.json, delete bundle 2's incident.json, rewrite bundle 3 with UTF-8 BOM.
        with open(os.path.join(b1_path, "incident.json"), "w", encoding="utf-8") as fh:
            fh.write("{corrupt_unreadable_json")
        os.remove(os.path.join(b2_path, "incident.json"))
        with open(os.path.join(b3_path, "incident.json"), "r", encoding="utf-8") as fh:
            b3_meta = json.load(fh)
        with open(os.path.join(b3_path, "incident.json"), "w", encoding="utf-8-sig") as fh:
            json.dump(b3_meta, fh)

        resumed = _make_observer(res_dir, max_incidents=3, cooldown_s=0.0)
        self.assertEqual(len(resumed.scan_errors), 2)
        self.assertTrue(any("unreadable" in e for e in resumed.scan_errors))
        self.assertTrue(any("missing" in e for e in resumed.scan_errors))
        by_path = {b["path"]: b for b in resumed._bundles}
        self.assertEqual(by_path[b1_path]["severity"], "critical")
        self.assertEqual(by_path[b2_path]["severity"], "critical")
        self.assertEqual(by_path[b3_path]["severity"], "warning")
        self.assertEqual(resumed._next_seq, 4)

        resumed.emit_session_start()
        start_ev = [e for e in _read_jsonl_file(resumed.events_path) if e["type"] == "session_start"][-1]
        self.assertEqual(len(start_ev.get("scan_errors", [])), 2)

        # Incoming error (#4) must evict #3 (warning) and preserve BOTH unreadable/missing bundles as critical!
        m4 = resumed.trigger_incident(reason="resync_anomaly", subreason="err4", event_ts=4.0)
        self.assertIsNotNone(m4)
        self.assertFalse(os.path.exists(b3_path))
        self.assertTrue(os.path.isdir(b1_path))
        self.assertTrue(os.path.isdir(b2_path))

        # Tightening cap to 2 (holding only the 2 preserved critical bundles) rejects incoming error (#5) via cap_notice!
        b4_path = [b["path"] for b in resumed._bundles if b["seq"] == 4][0]
        shutil.rmtree(b4_path)
        resumed_crit_only = _make_observer(res_dir, max_incidents=2, cooldown_s=0.0)
        self.assertEqual([b["severity"] for b in resumed_crit_only._bundles], ["critical", "critical"])
        self.assertIsNone(
            resumed_crit_only.trigger_incident(reason="resync_anomaly", subreason="err_blocked", event_ts=5.0)
        )
        self.assertTrue(os.path.isdir(b1_path))
        self.assertTrue(os.path.isdir(b2_path))


# ----------------------------------------------------------------------------------------------
# 5. Stdlib PNG writer round-trip + 6. Visible screenshot-failure reporting (Rule 4)

class PngEncoderAndScreenshotTests(_TempWorkspaceCase):
    def test_png_rgb_round_trip_chunks_crc_and_pixels(self):
        for w, h in ((1, 1), (7, 5), (19, 13)):
            expected_rgb = bytes(((x * 37 + y * 91 + c * 53) & 0xFF)
                                 for y in range(h) for x in range(w) for c in range(3))
            png_path = os.path.join(self.tmp, "rt_%dx%d.png" % (w, h))
            written_len = shadow_watch.write_png_rgb(png_path, w, h, expected_rgb)
            with open(png_path, "rb") as fh:
                disk_bytes = fh.read()
            self.assertEqual(len(disk_bytes), written_len)
            self.assertEqual(disk_bytes, shadow_watch.encode_png_rgb(w, h, expected_rgb))

            dec_w, dec_h, dec_rgb, chunk_types = _decode_png_independently(disk_bytes)
            self.assertEqual((dec_w, dec_h), (w, h))
            self.assertEqual(chunk_types[0], b"IHDR")
            self.assertIn(b"IDAT", chunk_types)
            self.assertEqual(chunk_types[-1], b"IEND")
            self.assertEqual(dec_rgb, expected_rgb)

        # Negative control on independent CRC verifier: corrupt 1 byte inside IDAT -> raises ValueError.
        valid_png = bytearray(shadow_watch.encode_png_rgb(4, 3, bytes(range(36))))
        valid_png[35] ^= 0x01
        with self.assertRaises(ValueError):
            _decode_png_independently(bytes(valid_png))

        # Invalid dimensions and mismatched buffer lengths must raise ValueError.
        for bad_args in ((0, 4, b""), (4, 0, b""), (-2, 3, b"123"), (2, 2, b"\x00" * 11), (2, 2, b"\x00" * 13)):
            with self.assertRaises(ValueError):
                shadow_watch.encode_png_rgb(*bad_args)

    def test_bgra_to_rgb_top_down_bottom_up_and_validation(self):
        w, h = 4, 3
        bgra = bytearray()
        expected_top_down = bytearray()
        rows_rgb = []
        for y in range(h):
            row_rgb = bytearray()
            for x in range(w):
                r = 10 + y * 40 + x * 3
                g = 20 + y * 40 + x * 5
                b = 30 + y * 40 + x * 7
                a = 200 + x + y
                bgra.extend((b, g, r, a))
                row_rgb.extend((r, g, b))
            rows_rgb.append(bytes(row_rgb))
            expected_top_down.extend(row_rgb)

        self.assertEqual(shadow_watch.bgra_to_rgb(bytes(bgra), w, h, top_down=True), bytes(expected_top_down))
        expected_bottom_up = b"".join(reversed(rows_rgb))
        self.assertEqual(shadow_watch.bgra_to_rgb(bytes(bgra), w, h, top_down=False), expected_bottom_up)
        self.assertNotEqual(bytes(expected_top_down), expected_bottom_up)

        for bad in ((b"", 0, 2), (b"", 2, -1), (b"\x00" * 15, 2, 2), (b"\x00" * 17, 2, 2)):
            with self.assertRaises(ValueError):
                shadow_watch.bgra_to_rgb(*bad)

    def test_screenshot_failure_modes_are_explicit_and_never_silent(self):
        # 1. --no-screenshots -> unavailable:disabled_by_flag, capture_fn not invoked, no frame.png.
        called = [0]

        def should_not_call(_pid, _path):
            called[0] += 1
            return "ok", "bitblt"

        obs_disabled = _make_observer(
            os.path.join(self.tmp, "shot_disabled"),
            pid=12345,
            screenshots_enabled=False,
            capture_fn=should_not_call,
            cooldown_s=0.0,
        )
        m_dis = obs_disabled.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(called[0], 0)
        self.assertEqual(m_dis["screenshot_status"], "unavailable:disabled_by_flag")
        self.assertIsNone(m_dis["screenshot_file"])
        self.assertFalse(os.path.exists(os.path.join(obs_disabled._bundles[0]["path"], "frame.png")))

        # 2. pid=None and pid=0 -> unavailable:no_pid.
        for pid_val, sub in ((None, "none"), (0, "zero")):
            obs_nopid = _make_observer(
                os.path.join(self.tmp, "shot_nopid_" + sub),
                pid=pid_val,
                screenshots_enabled=True,
                cooldown_s=0.0,
            )
            m_np = obs_nopid.trigger_incident(reason="gpu_error", event_ts=1.0)
            self.assertEqual(m_np["screenshot_status"], "unavailable:no_pid")
            self.assertIsNone(m_np["screenshot_file"])
            self.assertFalse(os.path.exists(os.path.join(obs_nopid._bundles[0]["path"], "frame.png")))

        # 3. Dead / exited process PID -> unavailable:process_not_running.
        exited = subprocess.Popen([sys.executable, "-I", "-B", "-c", "pass"])
        exited.wait(timeout=10)
        dead_pid = exited.pid
        obs_dead = _make_observer(
            os.path.join(self.tmp, "shot_dead"),
            pid=dead_pid,
            screenshots_enabled=True,
            cooldown_s=0.0,
        )
        m_dead = obs_dead.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(m_dead["screenshot_status"], "unavailable:process_not_running")
        self.assertIsNone(m_dead["screenshot_file"])
        self.assertFalse(os.path.exists(os.path.join(obs_dead._bundles[0]["path"], "frame.png")))

        # 4. Raising capture_fn -> unavailable:exception_...
        def raising_cap(_pid, _path):
            raise RuntimeError("win32 gdi boom")

        obs_exc = _make_observer(
            os.path.join(self.tmp, "shot_exc"),
            pid=999,
            screenshots_enabled=True,
            capture_fn=raising_cap,
            cooldown_s=0.0,
        )
        m_exc = obs_exc.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertTrue(m_exc["screenshot_status"].startswith("unavailable:exception_"), m_exc["screenshot_status"])
        self.assertIn("win32_gdi_boom", m_exc["screenshot_status"])
        self.assertIsNone(m_exc["screenshot_file"])
        self.assertFalse(os.path.exists(os.path.join(obs_exc._bundles[0]["path"], "frame.png")))

        # 5. 0-byte empty PNG returned -> unavailable:empty_png AND 0-byte file removed from bundle!
        def empty_png_cap(_pid, out_path):
            with open(out_path, "wb"):
                pass
            return "ok", "bitblt"

        obs_empty = _make_observer(
            os.path.join(self.tmp, "shot_empty"),
            pid=999,
            screenshots_enabled=True,
            capture_fn=empty_png_cap,
            cooldown_s=0.0,
        )
        m_emp = obs_empty.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(m_emp["screenshot_status"], "unavailable:empty_png")
        self.assertIsNone(m_emp["screenshot_file"])
        self.assertFalse(
            os.path.exists(os.path.join(obs_empty._bundles[0]["path"], "frame.png")),
            "0-byte frame.png must be deleted so broken PNGs never pollute bundles",
        )

        # 6. Injectable capture_fn writing a real PNG -> screenshot_status="ok", screenshot_file="frame.png".
        sample_rgb = bytes([255, 0, 128, 0, 255, 64] * 3)  # 2x3 RGB

        def good_cap(_pid, out_path):
            shadow_watch.write_png_rgb(out_path, 2, 3, sample_rgb)
            return "ok", "printwindow_full"

        obs_ok = _make_observer(
            os.path.join(self.tmp, "shot_ok"),
            pid=999,
            screenshots_enabled=True,
            capture_fn=good_cap,
            cooldown_s=0.0,
        )
        m_ok = obs_ok.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(m_ok["screenshot_status"], "ok")
        self.assertEqual(m_ok["screenshot_method"], "printwindow_full")
        self.assertEqual(m_ok["screenshot_file"], "frame.png")
        saved_png = os.path.join(obs_ok._bundles[0]["path"], "frame.png")
        self.assertTrue(os.path.isfile(saved_png))
        with open(saved_png, "rb") as fh:
            w, h, rgb_rt, _ = _decode_png_independently(fh.read())
        self.assertEqual((w, h, rgb_rt), (2, 3, sample_rgb))

    def test_win32_capture_hwnd_to_png_deselects_bitmap_before_getdibits_and_cleans_up(self):
        # Verify _get_win32_gdi() caches and returns the identical binding dictionary.
        gdi_cache_1 = shadow_watch._get_win32_gdi()
        gdi_cache_2 = shadow_watch._get_win32_gdi()
        self.assertIs(gdi_cache_1, gdi_cache_2)

        w, h = 3, 2
        expected_bgra = bytes([
            10, 20, 30, 255,   40, 50, 60, 255,   70, 80, 90, 255,
            15, 25, 35, 255,   45, 55, 65, 255,   75, 85, 95, 255,
        ])
        expected_rgb = bytes([
            30, 20, 10,   60, 50, 40,   90, 80, 70,
            35, 25, 15,   65, 55, 45,   95, 85, 75,
        ])

        def make_recording_win32(
            pw_full_ok=True,
            pw_basic_ok=False,
            bitblt_ok=False,
            dibits_lines=h,
            compat_dc=202,
            compat_bmp=303,
            select_ret=404,
        ):
            state = {
                "calls": [],
                "selected_obj": None,
                "hbmp_selected_during_getdibits": None,
            }

            class FakeUser32:
                def GetWindowDC(self, hwnd):
                    state["calls"].append(("GetWindowDC", hwnd))
                    return 101

                def PrintWindow(self, hwnd, hdc, flags):
                    state["calls"].append(("PrintWindow", hwnd, hdc, flags))
                    if flags == 0x00000002:
                        return 1 if pw_full_ok else 0
                    return 1 if pw_basic_ok else 0

                def ReleaseDC(self, hwnd, hdc):
                    state["calls"].append(("ReleaseDC", hwnd, hdc))
                    return 1

            class FakeGdi32:
                def CreateCompatibleDC(self, hdc):
                    state["calls"].append(("CreateCompatibleDC", hdc))
                    return compat_dc

                def CreateCompatibleBitmap(self, hdc, width, height):
                    state["calls"].append(("CreateCompatibleBitmap", hdc, width, height))
                    return compat_bmp

                def SelectObject(self, hdc, obj):
                    state["calls"].append(("SelectObject", hdc, obj))
                    if not select_ret:
                        return 0
                    prev = state["selected_obj"]
                    state["selected_obj"] = obj
                    return select_ret if prev is None else prev

                def BitBlt(self, dst_dc, x, y, width, height, src_dc, sx, sy, rop):
                    state["calls"].append(("BitBlt", dst_dc, src_dc, width, height, rop))
                    return 1 if bitblt_ok else 0

                def GetDIBits(self, hdc, hbmp, start, c_lines, buf, _bmi_ptr, _usage):
                    state["hbmp_selected_during_getdibits"] = (state["selected_obj"] == hbmp)
                    state["calls"].append(("GetDIBits", hdc, hbmp, c_lines))
                    if dibits_lines == h:
                        for i, b_val in enumerate(expected_bgra):
                            buf[i] = b_val
                    return dibits_lines

                def DeleteObject(self, obj):
                    state["calls"].append(("DeleteObject", obj))
                    return 1

                def DeleteDC(self, hdc):
                    state["calls"].append(("DeleteDC", hdc))
                    return 1

            w32 = {
                "user32": FakeUser32(),
                "gdi32": FakeGdi32(),
                "BITMAPINFOHEADER": gdi_cache_1["BITMAPINFOHEADER"],
                "BITMAPINFO": gdi_cache_1["BITMAPINFO"],
            }
            return w32, state

        # 1. Success path (PrintWindow PW_RENDERFULLCONTENT): SelectObject(mem_dc, old_obj) MUST precede GetDIBits!
        out_ok = os.path.join(self.tmp, "win32_ok.png")
        w32_ok, st_ok = make_recording_win32(pw_full_ok=True)
        status, method = shadow_watch._capture_hwnd_to_png(0xBEEF, w, h, out_ok, win32=w32_ok)
        self.assertEqual((status, method), ("ok", "printwindow_full"))
        self.assertIs(st_ok["hbmp_selected_during_getdibits"], False,
                      "Win32 GDI contract violated: hbmp was still selected in mem_dc during GetDIBits")
        calls_ok = st_ok["calls"]
        idx_select_bmp = calls_ok.index(("SelectObject", 202, 303))
        idx_deselect_bmp = calls_ok.index(("SelectObject", 202, 404))
        idx_getdibits = calls_ok.index(("GetDIBits", 202, 303, h))
        idx_del_obj = calls_ok.index(("DeleteObject", 303))
        idx_del_dc = calls_ok.index(("DeleteDC", 202))
        idx_rel_dc = calls_ok.index(("ReleaseDC", 0xBEEF, 101))
        self.assertLess(idx_select_bmp, idx_deselect_bmp)
        self.assertLess(idx_deselect_bmp, idx_getdibits)
        self.assertLess(idx_getdibits, idx_del_obj)
        self.assertLess(idx_del_obj, idx_del_dc)
        self.assertLess(idx_del_dc, idx_rel_dc)
        # Exactly one deselection (finally must not re-select old_obj after pre-GetDIBits deselection).
        self.assertEqual(calls_ok.count(("SelectObject", 202, 404)), 1)
        with open(out_ok, "rb") as fh:
            dec_w, dec_h, dec_rgb, _ = _decode_png_independently(fh.read())
        self.assertEqual((dec_w, dec_h, dec_rgb), (w, h, expected_rgb))

        # 2. Fallback BitBlt path when both PrintWindow flags return 0.
        out_blt = os.path.join(self.tmp, "win32_blt.png")
        w32_blt, st_blt = make_recording_win32(pw_full_ok=False, pw_basic_ok=False, bitblt_ok=True)
        self.assertEqual(shadow_watch._capture_hwnd_to_png(0xBEEF, w, h, out_blt, win32=w32_blt), ("ok", "bitblt"))
        self.assertIs(st_blt["hbmp_selected_during_getdibits"], False)
        self.assertIn(("DeleteObject", 303), st_blt["calls"])
        self.assertIn(("DeleteDC", 202), st_blt["calls"])
        self.assertIn(("ReleaseDC", 0xBEEF, 101), st_blt["calls"])

        # 3. Capture failure (PrintWindow x2 and BitBlt all fail): finally MUST deselect old_obj & free all GDI handles!
        out_cap_fail = os.path.join(self.tmp, "win32_cap_fail.png")
        w32_cf, st_cf = make_recording_win32(pw_full_ok=False, pw_basic_ok=False, bitblt_ok=False)
        st_code, m_code = shadow_watch._capture_hwnd_to_png(0xBEEF, w, h, out_cap_fail, win32=w32_cf)
        self.assertTrue(st_code.startswith("unavailable:win32_capture_failed_"))
        self.assertEqual(m_code, "none")
        self.assertFalse(os.path.exists(out_cap_fail))
        cf_calls = st_cf["calls"]
        self.assertLess(cf_calls.index(("SelectObject", 202, 404)), cf_calls.index(("DeleteObject", 303)))
        self.assertLess(cf_calls.index(("DeleteObject", 303)), cf_calls.index(("DeleteDC", 202)))
        self.assertLess(cf_calls.index(("DeleteDC", 202)), cf_calls.index(("ReleaseDC", 0xBEEF, 101)))

        # 4. GetDIBits failure (returns 0 != height): no PNG written, all GDI handles still cleaned up!
        out_dib_fail = os.path.join(self.tmp, "win32_dib_fail.png")
        w32_df, st_df = make_recording_win32(pw_full_ok=True, dibits_lines=0)
        st_dib, m_dib = shadow_watch._capture_hwnd_to_png(0xBEEF, w, h, out_dib_fail, win32=w32_df)
        self.assertTrue(st_dib.startswith("unavailable:win32_getdibits_failed_"))
        self.assertEqual(m_dib, "none")
        self.assertFalse(os.path.exists(out_dib_fail))
        self.assertIn(("DeleteObject", 303), st_df["calls"])
        self.assertIn(("DeleteDC", 202), st_df["calls"])
        self.assertIn(("ReleaseDC", 0xBEEF, 101), st_df["calls"])

        # 5. Partial GDI creation failure (CreateCompatibleBitmap returns 0): cleans mem_dc + wnd_dc without DeleteObject(0).
        out_bmp_fail = os.path.join(self.tmp, "win32_bmp_fail.png")
        w32_bf, st_bf = make_recording_win32(compat_bmp=0)
        st_b, _ = shadow_watch._capture_hwnd_to_png(0xBEEF, w, h, out_bmp_fail, win32=w32_bf)
        self.assertTrue(st_b.startswith("unavailable:win32_createcompatiblebitmap_failed_"))
        self.assertFalse(any(c[0] == "DeleteObject" for c in st_bf["calls"]))
        self.assertIn(("DeleteDC", 202), st_bf["calls"])
        self.assertIn(("ReleaseDC", 0xBEEF, 101), st_bf["calls"])

    def test_capture_pid_window_png_pid_scoping_and_window_state_branches(self):
        real_w32 = shadow_watch._get_win32_gdi()
        target_bgra_3x2 = bytes([
            12, 34, 56, 255,   22, 44, 66, 255,   32, 54, 76, 255,
            42, 64, 86, 255,   52, 74, 96, 255,   62, 84, 106, 255,
        ])
        expected_target_rgb_3x2 = bytes([
            56, 34, 12,   66, 44, 22,   76, 54, 32,
            86, 64, 42,   96, 74, 52,   106, 84, 62,
        ])
        other_bgra_4x3 = bytes([5, 15, 25, 255] * (4 * 3))
        expected_other_rgb_4x3 = bytes([25, 15, 5] * (4 * 3))

        def _deref(ptr):
            return ptr._obj if hasattr(ptr, "_obj") else ptr.contents

        def make_fake_pid_win32(windows, open_handle=0x777, exit_code=259):
            state = {"closed_handles": [], "captured_hwnd": None, "selected_obj": None}
            by_hwnd = {w_item["hwnd"]: w_item for w_item in windows}

            class FakeKernel32:
                def OpenProcess(self, _access, _inherit, _pid):
                    return open_handle

                def GetExitCodeProcess(self, _hproc, code_ref):
                    _deref(code_ref).value = exit_code
                    return 1

                def CloseHandle(self, hproc):
                    state["closed_handles"].append(hproc)
                    return 1

            class FakeUser32:
                def EnumWindows(self, cb, lparam):
                    for w_item in windows:
                        if not cb(w_item["hwnd"], lparam):
                            break
                    return 1

                def GetWindowThreadProcessId(self, hwnd, pid_ref):
                    _deref(pid_ref).value = by_hwnd[hwnd]["pid"]
                    return 1

                def IsWindowVisible(self, hwnd):
                    return 1 if by_hwnd[hwnd].get("visible", True) else 0

                def IsIconic(self, hwnd):
                    return 1 if by_hwnd[hwnd].get("iconic", False) else 0

                def GetWindowRect(self, hwnd, rect_ref):
                    rc = _deref(rect_ref)
                    rc.left, rc.top, rc.right, rc.bottom = by_hwnd[hwnd]["rect"]
                    return 1

                def GetWindowDC(self, hwnd):
                    state["captured_hwnd"] = hwnd
                    return 501

                def PrintWindow(self, _hwnd, _hdc, flags):
                    return 1 if flags == 0x00000002 else 0

                def ReleaseDC(self, _hwnd, _hdc):
                    return 1

            class FakeGdi32:
                def CreateCompatibleDC(self, _hdc):
                    return 601

                def CreateCompatibleBitmap(self, _hdc, _w, _h):
                    return 701

                def SelectObject(self, _hdc, obj):
                    prev = state["selected_obj"]
                    state["selected_obj"] = obj
                    return 801 if prev is None else prev

                def BitBlt(self, *_args):
                    return 0

                def GetDIBits(self, _hdc, _hbmp, _start, c_lines, buf, _bmi_ptr, _usage):
                    src = other_bgra_4x3 if state["captured_hwnd"] == 0x1001 else target_bgra_3x2
                    for idx, b_val in enumerate(src):
                        buf[idx] = b_val
                    return c_lines

                def DeleteObject(self, _obj):
                    return 1

                def DeleteDC(self, _hdc):
                    return 1

            fake_w32 = {
                "wintypes": real_w32["wintypes"],
                "RECT": real_w32["RECT"],
                "BITMAPINFOHEADER": real_w32["BITMAPINFOHEADER"],
                "BITMAPINFO": real_w32["BITMAPINFO"],
                "WNDENUMPROC": lambda fn: fn,
                "kernel32": FakeKernel32(),
                "user32": FakeUser32(),
                "gdi32": FakeGdi32(),
            }
            return fake_w32, state

        # (a) EnumWindows ignores a larger visible window of another PID (0x1001, 4x3=12) + target PID's
        # hidden/minimized/smaller windows, selecting target PID's largest visible non-minimized HWND (0x2004, 3x2=6)!
        mixed_windows = [
            {"hwnd": 0x1001, "pid": 9999, "visible": True, "iconic": False, "rect": (0, 0, 4, 3)},     # other PID (area 12)
            {"hwnd": 0x2001, "pid": 4242, "visible": False, "iconic": False, "rect": (0, 0, 10, 10)},  # target hidden
            {"hwnd": 0x2002, "pid": 4242, "visible": True, "iconic": True, "rect": (0, 0, 10, 10)},    # target minimized
            {"hwnd": 0x2003, "pid": 4242, "visible": True, "iconic": False, "rect": (0, 0, 2, 1)},     # target smaller (area 2)
            {"hwnd": 0x2004, "pid": 4242, "visible": True, "iconic": False, "rect": (10, 20, 13, 22)}, # target largest (3x2=6)
        ]
        out_target = os.path.join(self.tmp, "pid_scoped_target.png")
        fake_mix, st_mix = make_fake_pid_win32(mixed_windows)
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_mix):
            status_t, method_t = shadow_watch.capture_pid_window_png(4242, out_target)
        self.assertEqual((status_t, method_t), ("ok", "printwindow_full"))
        self.assertEqual(st_mix["captured_hwnd"], 0x2004)
        self.assertEqual(st_mix["closed_handles"], [0x777])
        with open(out_target, "rb") as fh:
            dw, dh, drgb, _ = _decode_png_independently(fh.read())
        self.assertEqual((dw, dh, drgb), (3, 2, expected_target_rgb_3x2))

        # Mandatory negative control: querying PID 9999 on the EXACT SAME window list captures 0x1001 (4x3)!
        out_other = os.path.join(self.tmp, "pid_scoped_other_neg.png")
        fake_neg, st_neg = make_fake_pid_win32(mixed_windows)
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_neg):
            status_o, method_o = shadow_watch.capture_pid_window_png(9999, out_other)
        self.assertEqual((status_o, method_o), ("ok", "printwindow_full"))
        self.assertEqual(st_neg["captured_hwnd"], 0x1001)
        with open(out_other, "rb") as fh:
            ow, oh, orgb, _ = _decode_png_independently(fh.read())
        self.assertEqual((ow, oh, orgb), (4, 3, expected_other_rgb_4x3))

        # (b1) OpenProcess NULL with ERROR_ACCESS_DENIED (5) -> unavailable:process_access_denied.
        out_denied = os.path.join(self.tmp, "pid_denied.png")
        fake_den, st_den = make_fake_pid_win32(mixed_windows, open_handle=0)
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_den), \
                mock.patch("shadow_watch.ctypes.get_last_error", return_value=5):
            self.assertEqual(
                shadow_watch.capture_pid_window_png(4242, out_denied),
                ("unavailable:process_access_denied", "none"),
            )
        self.assertFalse(os.path.exists(out_denied))
        self.assertEqual(st_den["closed_handles"], [])

        # (b2) Target PID has only minimized/hidden windows -> unavailable:window_minimized (and handle closed).
        out_min = os.path.join(self.tmp, "pid_minimized.png")
        fake_min, st_min = make_fake_pid_win32([
            {"hwnd": 0x1001, "pid": 9999, "visible": True, "iconic": False, "rect": (0, 0, 4, 3)},
            {"hwnd": 0x2001, "pid": 4242, "visible": False, "iconic": False, "rect": (0, 0, 8, 8)},
            {"hwnd": 0x2002, "pid": 4242, "visible": True, "iconic": True, "rect": (0, 0, 8, 8)},
        ])
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_min):
            self.assertEqual(
                shadow_watch.capture_pid_window_png(4242, out_min),
                ("unavailable:window_minimized", "none"),
            )
        self.assertEqual(st_min["closed_handles"], [0x777])
        self.assertFalse(os.path.exists(out_min))

        # (b3) Target PID has only hidden windows (visible=False, iconic=False) -> unavailable:no_visible_window.
        out_novis = os.path.join(self.tmp, "pid_novisible.png")
        fake_novis, st_novis = make_fake_pid_win32([
            {"hwnd": 0x1001, "pid": 9999, "visible": True, "iconic": False, "rect": (0, 0, 4, 3)},
            {"hwnd": 0x2001, "pid": 4242, "visible": False, "iconic": False, "rect": (0, 0, 8, 8)},
        ])
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_novis):
            self.assertEqual(
                shadow_watch.capture_pid_window_png(4242, out_novis),
                ("unavailable:no_visible_window", "none"),
            )
        self.assertEqual(st_novis["closed_handles"], [0x777])
        self.assertFalse(os.path.exists(out_novis))

        # (b4) Target PID has zero windows (even while other PIDs have visible windows) -> unavailable:no_window.
        out_nowin = os.path.join(self.tmp, "pid_nowindow.png")
        fake_nowin, st_nowin = make_fake_pid_win32([
            {"hwnd": 0x1001, "pid": 9999, "visible": True, "iconic": False, "rect": (0, 0, 4, 3)},
        ])
        with mock.patch("shadow_watch._get_win32_gdi", return_value=fake_nowin):
            self.assertEqual(
                shadow_watch.capture_pid_window_png(4242, out_nowin),
                ("unavailable:no_window", "none"),
            )
        self.assertEqual(st_nowin["closed_handles"], [0x777])
        self.assertFalse(os.path.exists(out_nowin))


# ----------------------------------------------------------------------------------------------
# 7. Atomic bundle layout, config snapshot, read-only WorkingDir, and CLI safety refusals

class AtomicBundleWorkingDirAndSafetyTests(_TempWorkspaceCase):
    def test_bundle_layout_context_marker_cfg_snapshot_and_readonly_working_dir(self):
        with open(os.path.join(self.work_dir, "vpv.cfg"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("deband = on\nresync_event = shadow\n")
        with open(os.path.join(self.work_dir, "VideoProcessor.cfg"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("output_mode = hdr10\n")
        with open(os.path.join(self.logs_dir, "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("%s | === VP LOG SESSION START ===\n" % _wall_str(self.start_local, 0))

        before_hash = _hash_tree(self.work_dir)

        obs = _make_observer(
            self.out_dir,
            working_dir=self.work_dir,
            context_lines=4,
            screenshots_enabled=True,
            capture_fn=lambda _p, path: (
                shadow_watch.write_png_rgb(path, 2, 2, b"\x10\x20\x30" * 4) and "ok",
                "bitblt",
            ),
            cooldown_s=0.0,
        )

        # Feed 10 pre-trigger lines so the ring buffer (maxlen=context_lines+1=5) bounds history.
        for i in range(1, 11):
            obs.process_log_line(i, "%s | benign line #%d" % (_wall_str(self.start_local, i), i))

        trig_raw = "%s | VPEV1 t=15000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=present" % _wall_str(
            self.start_local, 15
        )
        after = [(12 + k, "after line #%d" % k) for k in range(8)]
        created = obs.process_log_line(11, trig_raw, after_lines=after)
        self.assertEqual(len(created), 1)

        entries = os.listdir(obs.incidents_dir)
        self.assertEqual(len(entries), 1)
        self.assertFalse(any(e.startswith(".tmp_") for e in entries))
        bdir = os.path.join(obs.incidents_dir, entries[0])

        with open(os.path.join(bdir, "incident.json"), "r", encoding="utf-8") as fh:
            meta = json.load(fh)
        self.assertEqual(meta["schema"], shadow_watch.SCHEMA_INCIDENT)
        self.assertEqual(meta["cfg_snapshot_status"], "ok")
        self.assertEqual(meta["cfg_snapshot_files"], ["vpv.cfg", "VideoProcessor.cfg"])
        self.assertEqual(meta["screenshot_status"], "ok")
        self.assertEqual(meta["screenshot_file"], "frame.png")

        with open(os.path.join(bdir, "log_context.txt"), "r", encoding="utf-8") as fh:
            ctx_text = fh.read()
        ctx_lines = ctx_text.splitlines()
        # Ring holds 5 lines (lines 7..10 + trigger line 11) + 4 bounded after_lines = 9 lines total.
        self.assertEqual(len(ctx_lines), 9)
        marked = [ln for ln in ctx_lines if ln.startswith(">>> ")]
        self.assertEqual(len(marked), 1)
        self.assertIn("kind=gpu_error", marked[0])
        self.assertNotIn("benign line #6", ctx_text)
        self.assertIn("benign line #7", ctx_text)
        self.assertIn("after line #3", ctx_text)
        self.assertNotIn("after line #4", ctx_text)

        with open(os.path.join(bdir, "vpv_cfg_snapshot.cfg"), "r", encoding="utf-8") as fh:
            cfg_txt = fh.read()
        self.assertIn("# cfg_snapshot_status: ok", cfg_txt)
        self.assertIn("resync_event = shadow", cfg_txt)
        self.assertIn("output_mode = hdr10", cfg_txt)

        # Verify WorkingDir SHA-256 tree is 100% untouched!
        self.assertEqual(_hash_tree(self.work_dir), before_hash)

        # Also verify explicit unavailable:none_found when no config files exist in WorkingDir.
        empty_work = os.path.join(self.tmp, "empty_work")
        os.makedirs(empty_work, exist_ok=True)
        empty_before = _hash_tree(empty_work)
        obs_nocfg = _make_observer(os.path.join(self.tmp, "out_nocfg"), working_dir=empty_work, cooldown_s=0.0)
        m_nc = obs_nocfg.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(m_nc["cfg_snapshot_status"], "unavailable:none_found")
        self.assertEqual(m_nc["cfg_snapshot_files"], [])
        with open(os.path.join(obs_nocfg._bundles[0]["path"], "vpv_cfg_snapshot.cfg"), "r", encoding="utf-8") as fh:
            self.assertIn("# cfg_snapshot_status: unavailable:none_found", fh.read())
        self.assertEqual(_hash_tree(empty_work), empty_before)

    def test_cli_safety_refusals_exit_2_without_creating_out(self):
        before_hash = _hash_tree(self.work_dir)
        vp_protected_out = r"C:\Videoprocessor\shadow-redteam-must-not-exist-985"
        vp_existed = os.path.exists(vp_protected_out)

        cases = [
            # --out inside --working-dir and equal to --working-dir
            (["--working-dir", self.work_dir, "--out", os.path.join(self.work_dir, "nested_out")],
             os.path.join(self.work_dir, "nested_out")),
            (["--working-dir", self.work_dir, "--out", self.work_dir], None),
            # --out under C:\Videoprocessor
            (["--working-dir", self.work_dir, "--out", vp_protected_out],
             vp_protected_out if not vp_existed else None),
            # Invalid numeric arguments
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_mi"), "--max-incidents", "0"],
             os.path.join(self.tmp, "bad_mi")),
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_mb"), "--max-bundle-mb", "0"],
             os.path.join(self.tmp, "bad_mb")),
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_cd"), "--cooldown-s", "-1"],
             os.path.join(self.tmp, "bad_cd")),
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_hb"), "--heartbeat-minutes", "-2"],
             os.path.join(self.tmp, "bad_hb")),
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_pi"), "--poll-interval-s", "0"],
             os.path.join(self.tmp, "bad_pi")),
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_cl"), "--context-lines", "-1"],
             os.path.join(self.tmp, "bad_cl")),
            # Missing both --working-dir and --log, or non-existent --working-dir
            (["--out", os.path.join(self.tmp, "bad_nowork")], os.path.join(self.tmp, "bad_nowork")),
            (["--working-dir", os.path.join(self.tmp, "no_such_dir"), "--out", os.path.join(self.tmp, "bad_missingw")],
             os.path.join(self.tmp, "bad_missingw")),
            # Invalid --launch-utc
            (["--working-dir", self.work_dir, "--out", os.path.join(self.tmp, "bad_utc"), "--launch-utc", "not-iso"],
             os.path.join(self.tmp, "bad_utc")),
        ]

        for argv, must_not_exist in cases:
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = shadow_watch.main(argv)
            self.assertEqual(rc, 2, "expected exit 2 for %r, got %d" % (argv, rc))
            self.assertIn("REFUSED", err_buf.getvalue())
            if must_not_exist is not None:
                self.assertFalse(os.path.exists(must_not_exist), "must not create %s on refusal" % must_not_exist)

        # Non-finite float (nan / inf / -inf) refusals across ALL float CLI flags in shadow_watch & shadow_digest.
        float_flags = (
            "--max-bundle-mb",
            "--cooldown-s",
            "--heartbeat-minutes",
            "--health-interval-s",
            "--poll-interval-s",
            "--warmup-min",
            "--frame-p99-max-ms",
            "--ram-jump-mb",
            "--vram-jump-mb",
        )
        for f_idx, flag in enumerate(float_flags):
            for v_idx, bad_val in enumerate(("nan", "inf", "-inf")):
                nf_out = os.path.join(self.tmp, "bad_nf_%d_%d" % (f_idx, v_idx))
                err_nf = io.StringIO()
                with redirect_stderr(err_nf):
                    rc_nf = shadow_watch.main([
                        "--working-dir", self.work_dir,
                        "--out", nf_out,
                        "%s=%s" % (flag, bad_val),
                    ])
                self.assertEqual(rc_nf, 2, "%s=%s" % (flag, bad_val))
                self.assertIn("REFUSED", err_nf.getvalue(), "%s=%s" % (flag, bad_val))
                self.assertFalse(os.path.exists(nf_out), "%s=%s created --out" % (flag, bad_val))

        valid_digest_dir = os.path.join(self.tmp, "digest_nf_target")
        os.makedirs(valid_digest_dir, exist_ok=True)
        for bad_wm in ("nan", "inf", "-inf", "-1"):
            err_dwm = io.StringIO()
            with redirect_stderr(err_dwm):
                rc_dwm = shadow_digest.main(["--out", valid_digest_dir, "--warmup-min=%s" % bad_wm])
            self.assertEqual(rc_dwm, 2, bad_wm)
            self.assertIn("REFUSED", err_dwm.getvalue(), bad_wm)

        self.assertEqual(_hash_tree(self.work_dir), before_hash)

        # Verify threshold_notes propagation in session_start (and omission on clean thresholds).
        log_path = os.path.join(self.logs_dir, "vp.log")
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("%s | === VP LOG SESSION START ===\n" % _wall_str(self.start_local, 0))

        noisy_th_path = os.path.join(self.tmp, "thresholds_with_notes.json")
        with open(noisy_th_path, "w", encoding="utf-8") as fh:
            json.dump({"drops_per_h": 3, "unknown_custom_key": 99, "bad_bool_flag": True}, fh)
        out_th_notes = os.path.join(self.tmp, "out_th_notes")
        err_th = io.StringIO()
        with redirect_stderr(err_th):
            rc_th = shadow_watch.main([
                "--working-dir", self.work_dir,
                "--out", out_th_notes,
                "--thresholds", noisy_th_path,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ])
        self.assertEqual(rc_th, 0)
        self.assertIn("ignored key", err_th.getvalue())
        start_with_notes = _read_jsonl_file(os.path.join(out_th_notes, "shadow-events.jsonl"))[0]
        self.assertEqual(start_with_notes["thresholds"]["drops_per_h"], 3)
        self.assertEqual(len(start_with_notes.get("threshold_notes", [])), 2)
        self.assertTrue(any("unknown_custom_key" in n for n in start_with_notes["threshold_notes"]))
        self.assertTrue(any("bad_bool_flag" in n for n in start_with_notes["threshold_notes"]))

        clean_th_path = os.path.join(self.tmp, "thresholds_clean.json")
        with open(clean_th_path, "w", encoding="utf-8") as fh:
            json.dump({"drops_per_h": 4}, fh)
        out_th_clean = os.path.join(self.tmp, "out_th_clean")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_th_clean,
            "--thresholds", clean_th_path,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--once",
        ]), 0)
        start_clean_th = _read_jsonl_file(os.path.join(out_th_clean, "shadow-events.jsonl"))[0]
        self.assertEqual(start_clean_th["thresholds"]["drops_per_h"], 4)
        self.assertNotIn("threshold_notes", start_clean_th)

    def test_trigger_incident_exception_rollback_leaves_zero_tmp_dirs(self):
        obs = _make_observer(self.out_dir, working_dir=self.work_dir, cooldown_s=0.0)
        with mock.patch.object(obs, "_snapshot_configs", side_effect=RuntimeError("simulated_mid_bundle_fault")):
            with self.assertRaises(RuntimeError):
                obs.trigger_incident(reason="gpu_error", subreason="boom", event_ts=1.0)

        self.assertEqual(os.listdir(obs.incidents_dir), [], "failed trigger_incident must roll back .tmp_* dir")
        self.assertEqual(obs.total_incidents, 0)
        self.assertEqual(obs._next_seq, 1)

        # Subsequent normal incident succeeds cleanly starting at seq=1.
        ok_meta = obs.trigger_incident(reason="gpu_error", subreason="recovered", event_ts=2.0)
        self.assertEqual(ok_meta["seq"], 1)
        disk_items = os.listdir(obs.incidents_dir)
        self.assertEqual(len(disk_items), 1)
        self.assertFalse(any(n.startswith(".tmp_") for n in disk_items))

    def test_delayed_drops_repeats_burst_preserves_chronological_trigger_context(self):
        obs = _make_observer(
            os.path.join(self.tmp, "out_delayed_ctx"),
            working_dir=self.work_dir,
            context_lines=4,
            capture_signal_transitions=False,
            cooldown_s=0.0,
        )
        # Lines 1..3: pre-drop context lines.
        for lno in (1, 2, 3):
            obs.process_log_line(lno, "%s | pre-drop context #%d" % (_wall_str(self.start_local, 95 + lno), lno))
        # Line 4 (t=100s) and Line 5 (t=101s): steady-state drop burst (buffered awaiting +10 s window).
        obs.process_log_line(
            4,
            "%s | VPEV1 t=100000.000 kind=resync level=minor cause=missed_frames seq=1 mode=on"
            % _wall_str(self.start_local, 100),
        )
        trig_line = (
            "%s | VPEV1 t=101000.000 kind=repeat cause=late count=1" % _wall_str(self.start_local, 101)
        )
        self.assertEqual(obs.process_log_line(5, trig_line), [])

        # Flood 20 intervening log lines (lines 6..25 at t=102..110s) BEFORE +10 s confirmation!
        # This completely evicts lines 1..5 from the live self._ring (maxlen=5).
        for k in range(20):
            lno = 6 + k
            el_s = 102 + (k * 8) // 20
            self.assertEqual(
                obs.process_log_line(lno, "%s | post-drop chatter #%d" % (_wall_str(self.start_local, el_s), lno)),
                [],
            )
        self.assertFalse(any(rl <= 5 for rl, _ in obs._ring))

        # Line 26 at t=112s (> 101 + 10s) confirms the burst.
        created = obs.process_log_line(
            26,
            "%s | VPEV1 t=112000.000 kind=frame_stats window_s=60.000 n=1440 p50_ms=41.7 p99_ms=42.0 max_ms=43.0"
            % _wall_str(self.start_local, 112),
        )
        self.assertEqual(len(created), 1)
        self.assertEqual(created[0]["reason"], "drops_repeats_burst")
        self.assertEqual(created[0]["trigger_line_no"], 5)

        ctx_path = os.path.join(obs._bundles[0]["path"], "log_context.txt")
        with open(ctx_path, "r", encoding="utf-8") as fh:
            ctx_lines = fh.read().splitlines()

        # Verify exact trigger-time pre-context (lines 1..4) + marked trigger line 5 + strictly chronological order!
        parsed_lnos = [int(ln[4:].split("|", 1)[0].strip()) for ln in ctx_lines]
        self.assertEqual(parsed_lnos[:5], [1, 2, 3, 4, 5])
        self.assertEqual(parsed_lnos, sorted(parsed_lnos), "log_context.txt line numbers must be chronological")
        self.assertEqual(len(set(parsed_lnos)), len(parsed_lnos))
        marked = [ln for ln in ctx_lines if ln.startswith(">>> ")]
        self.assertEqual(len(marked), 1)
        self.assertEqual(ctx_lines[4], marked[0])
        self.assertIn("kind=repeat cause=late", marked[0])


# ----------------------------------------------------------------------------------------------
# 8. shadow_digest.py verification

class ShadowDigestTests(_TempWorkspaceCase):
    def _write_csv(self, out_dir, count=8, interval_s=300, ram_climb_mb=0.0):
        os.makedirs(out_dir, exist_ok=True)
        with open(os.path.join(out_dir, "soak.csv"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(CSV_HEADER + "\n")
            for i in range(count):
                el = i * interval_s
                utc = _utc_str(self.launch_utc, el)
                ram_b = int((500.0 + ram_climb_mb * (el / 3600.0)) * MB)
                vram_b = int(900.0 * MB)
                fh.write("%s,%d,%d,%d,1500,36,12,6,%d,1048576,40,55,1800,7000,1024\n" % (
                    utc, el, ram_b, ram_b // 2, vram_b
                ))

    def _run_digest_cli(self, out_dir):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        with redirect_stdout(out_buf), redirect_stderr(err_buf):
            rc = shadow_digest.main(["--out", out_dir])
        return rc

    def test_digest_verdicts_and_exit_codes(self):
        # Usage error (exit 2) when --out is missing.
        self.assertEqual(self._run_digest_cli(os.path.join(self.tmp, "missing_out")), 2)

        # CLEAN (exit 0) even with signal_transition + periodic_heartbeat info bundles!
        clean_dir = os.path.join(self.tmp, "d_clean")
        self._write_csv(clean_dir)
        obs_c = _make_observer(clean_dir, working_dir=self.work_dir, heartbeat_minutes=5.0, cooldown_s=0.0)
        obs_c.emit_session_start()
        obs_c.process_log_line(
            1,
            "%s | VPEV1 t=1000.000 kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1001 transfer=bt709"
            % _wall_str(self.start_local, 1),
        )
        obs_c.maybe_tick(elapsed_s=300.0)
        obs_c.emit_session_end(elapsed_s=2100.0)
        with open(os.path.join(clean_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
            json.dump({"pid": 10, "exit_code": 0, "crash": False, "reason": "hours_elapsed"}, fh)
        with open(os.path.join(clean_dir, "report.json"), "w", encoding="utf-8") as fh:
            json.dump({"overall": "PASS", "build_id": "BLD_OK"}, fh)

        self.assertEqual(self._run_digest_cli(clean_dir), 0)
        with open(os.path.join(clean_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_clean = json.load(fh)
        self.assertEqual(dj_clean["verdict"], "CLEAN")
        self.assertEqual(dj_clean["incident_counts"]["info"], 2)

        def _append_corrupt_jsonl(obs_inst):
            with open(obs_inst.events_path, "a", encoding="utf-8") as bad_fh:
                bad_fh.write("{corrupt_json\n")

        # WARNINGS (exit 3): (a) fallback_engaged, (b) vram_or_ram_climb, (c) cap_prune, (d) malformed JSONL line!
        for name, setup_fn in (
            ("w_fb", lambda o: o.trigger_incident(reason="fallback_engaged", subreason="deband", event_ts=10.0)),
            ("w_climb", lambda o: o.trigger_incident(reason="vram_or_ram_climb", subreason="ram_slope", event_ts=20.0)),
            ("w_prune", lambda o: [
                o.trigger_incident(reason="periodic_heartbeat", event_ts=float(k)) for k in range(1, 5)
            ]),
            ("w_malformed", _append_corrupt_jsonl),
        ):
            w_dir = os.path.join(self.tmp, name)
            obs_w = _make_observer(w_dir, max_incidents=2 if name == "w_prune" else 50, cooldown_s=0.0)
            obs_w.emit_session_start()
            setup_fn(obs_w)
            obs_w.emit_session_end(elapsed_s=60.0)
            self.assertEqual(self._run_digest_cli(w_dir), 3, name)
            with open(os.path.join(w_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                self.assertEqual(json.load(fh)["verdict"], "WARNINGS", name)

        # INCIDENTS_FOUND (exit 1): gpu_error, resync_anomaly, soak-exit crash=true, and report.json FAIL.
        for name, mode in (("i_gpu", "gpu"), ("i_resync", "resync"), ("i_crash", "crash"), ("i_repfail", "repfail")):
            i_dir = os.path.join(self.tmp, name)
            obs_i = _make_observer(i_dir, cooldown_s=0.0)
            obs_i.emit_session_start()
            if mode == "gpu":
                obs_i.trigger_incident(reason="gpu_error", subreason="d3d11:1", event_ts=5.0)
            elif mode == "resync":
                obs_i.trigger_incident(reason="resync_anomaly", subreason="relock=no", event_ts=5.0)
            elif mode == "crash":
                with open(os.path.join(i_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
                    json.dump({"pid": 99, "exit_code": -1, "crash": True, "reason": "process_exited"}, fh)
            elif mode == "repfail":
                with open(os.path.join(i_dir, "report.json"), "w", encoding="utf-8") as fh:
                    json.dump({"overall": "FAIL", "build_id": "BLD_FAIL"}, fh)
            obs_i.emit_session_end(elapsed_s=30.0)
            self.assertEqual(self._run_digest_cli(i_dir), 1, name)
            with open(os.path.join(i_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                self.assertEqual(json.load(fh)["verdict"], "INCIDENTS_FOUND", name)

    def test_digest_signal_timeline_modules_telemetry_and_incident_index(self):
        out_dir = os.path.join(self.tmp, "d_rich")
        col_dir = os.path.join(out_dir, "collected")
        os.makedirs(col_dir, exist_ok=True)
        self._write_csv(out_dir, count=9, interval_s=300, ram_climb_mb=0.0)

        log_lines = [
            "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
            "%s | VPEV1 t=1000.000 kind=session build_id=BLD_RICH commit=999" % _wall_str(self.start_local, 1),
            "%s | VPEV1 t=10000.000 kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1001 transfer=bt709 dv=off"
            % _wall_str(self.start_local, 10),
            "%s | VP deband active on luma/chroma" % _wall_str(self.start_local, 20),
            "%s | VPEV1 t=60000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.650 p99_ms=17.200 max_ms=19.500"
            % _wall_str(self.start_local, 60),
            "%s | VPEV1 t=300000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=off"
            % _wall_str(self.start_local, 300),
            "%s | VPEV1 t=600000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=tunnel"
            % _wall_str(self.start_local, 600),
            "%s | VPEV1 t=900000.000 kind=fallback state=engaged id=gpu_unpack reason=test_fb"
            % _wall_str(self.start_local, 900),
            "%s | VPEV1 t=1200000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=present_fail"
            % _wall_str(self.start_local, 1200),
        ]
        with open(os.path.join(col_dir, "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(log_lines) + "\n")

        # Incident 1..3 without screenshot, Incident 4 (fallback) and 5 (gpu_error): give gpu_error a real PNG!
        shot_rgb = b"\x80\x40\x20" * 4

        def selective_cap(pid, out_path):
            if pid == 777:
                shadow_watch.write_png_rgb(out_path, 2, 2, shot_rgb)
                return "ok", "printwindow_full"
            return "unavailable:no_window", "none"

        obs = _make_observer(
            out_dir,
            working_dir=self.work_dir,
            pid=0,
            screenshots_enabled=True,
            capture_fn=selective_cap,
            cooldown_s=0.0,
        )
        obs.emit_session_start()
        for lno, ln in enumerate(log_lines, start=1):
            if "kind=gpu_error" in ln:
                obs.pid = 777
            obs.process_log_line(lno, ln)
        obs.emit_session_end(elapsed_s=2400.0)

        rc = self._run_digest_cli(out_dir)
        self.assertEqual(rc, 1)

        with open(os.path.join(out_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj = json.load(fh)
        with open(os.path.join(out_dir, "shadow-digest.md"), "r", encoding="utf-8") as fh:
            md = fh.read()

        self.assertEqual(dj["verdict"], "INCIDENTS_FOUND")
        self.assertEqual(dj["build_id"], "BLD_RICH")

        # Chronological signal timeline: SDR -> HDR10 -> DV.
        drs = [t["dynamic_range"] for t in dj["signal_timeline"]]
        self.assertEqual(drs, ["SDR (bt709)", "HDR10", "DV (tunnel)"])

        # Module engagement: active vs fallback vs dormant.
        mod_by_name = {m["module"]: m for m in dj["module_engagement"]}
        self.assertEqual(mod_by_name["input.signal"]["state"], "active")
        self.assertEqual(mod_by_name["colour.dm"]["state"], "active")
        self.assertEqual(mod_by_name["repair.deband"]["state"], "active")
        self.assertEqual(mod_by_name["output.presentation"]["state"], "active")
        self.assertEqual(mod_by_name["input.capture"]["state"], "fallback")
        self.assertIn("gpu_unpack", mod_by_name["input.capture"]["engaged_fallback_ids"])
        self.assertEqual(mod_by_name["drive.led"]["state"], "dormant")

        # Telemetry summary populated for RAM, VRAM, handles, threads, and frame_stats.
        tel = dj["telemetry"]
        self.assertAlmostEqual(tel["ram_mb"]["slope_per_h"], 0.0, places=3)
        self.assertAlmostEqual(tel["vram_mb"]["last"], 900.0, places=2)
        self.assertEqual(tel["threads"]["post_warmup_range"], 0.0)
        self.assertEqual(tel["frame_stats"]["windows"], 1)
        self.assertAlmostEqual(tel["frame_stats"]["p99_median_ms"], 17.2, places=3)

        # Ordered Incident Index with forward-slash relative paths & explicit unavailable status when no PNG.
        seqs = [inc["seq"] for inc in dj["incidents"]]
        self.assertEqual(seqs, sorted(seqs))
        fb_inc = [inc for inc in dj["incidents"] if inc["reason"] == "fallback_engaged"][0]
        gpu_inc = [inc for inc in dj["incidents"] if inc["reason"] == "gpu_error"][0]

        self.assertIsNone(fb_inc["screenshot_rel_path"])
        self.assertEqual(fb_inc["screenshot_status"], "unavailable:no_window")
        self.assertIn("unavailable:no_window", md)

        b_rel = gpu_inc["bundle_rel_path"]
        self.assertNotIn("\\", b_rel)
        self.assertTrue(b_rel.startswith("incidents/"))
        self.assertTrue(os.path.isdir(os.path.join(out_dir, *b_rel.split("/"))))
        for key in ("incident_json_rel_path", "log_context_rel_path", "screenshot_rel_path"):
            val = gpu_inc[key]
            self.assertIsNotNone(val, key)
            self.assertNotIn("\\", val)
            self.assertTrue(val.startswith("incidents/"))
            self.assertTrue(os.path.isfile(os.path.join(out_dir, *val.split("/"))))
        self.assertTrue(gpu_inc["screenshot_rel_path"].endswith("/frame.png"))
        self.assertIn("`" + gpu_inc["screenshot_rel_path"] + "`", md)

    def test_digest_graceful_degradation_when_optional_inputs_absent(self):
        # Out dir with ONLY shadow-events.jsonl and 1 signal_transition incident (no soak.csv, report.json, vp.log).
        out_dir = os.path.join(self.tmp, "d_sparse")
        obs = _make_observer(out_dir, cooldown_s=0.0)
        obs.emit_session_start()
        obs.process_log_line(
            1,
            "%s | VPEV1 t=2000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=lldv"
            % _wall_str(self.start_local, 2),
        )
        obs.emit_session_end(elapsed_s=15.0)

        rc = self._run_digest_cli(out_dir)
        self.assertEqual(rc, 0)
        with open(os.path.join(out_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj = json.load(fh)
        with open(os.path.join(out_dir, "shadow-digest.md"), "r", encoding="utf-8") as fh:
            md = fh.read()

        notes_joined = " | ".join(dj["notes"])
        self.assertIn("soak.csv missing", notes_joined)
        self.assertIn("report.json absent", notes_joined)
        self.assertIn("collected vp.log absent", notes_joined)
        self.assertIn("## Data Sources & Notes", md)
        self.assertEqual(dj["report_overall"], "not_run")
        # Fallback signal timeline reconstructed from incident metadata!
        self.assertEqual(len(dj["signal_timeline"]), 1)
        self.assertEqual(dj["signal_timeline"][0]["dynamic_range"], "DV (lldv)")

    def test_digest_preserves_incidents_found_when_severe_pruned_or_capped(self):
        # 1. Critical gpu_error pruned by newer criticals under max_incidents=1 -> pruned_or_capped_severe == 1, exit 1.
        pruned_dir = os.path.join(self.tmp, "d_pruned_severe")
        obs_p = _make_observer(pruned_dir, max_incidents=1, cooldown_s=0.0)
        obs_p.emit_session_start()
        obs_p.trigger_incident(reason="gpu_error", subreason="c1", event_ts=1.0)
        obs_p.trigger_incident(reason="gpu_error", subreason="c2", event_ts=2.0)
        obs_p.emit_session_end(elapsed_s=10.0)
        self.assertEqual(self._run_digest_cli(pruned_dir), 1)
        with open(os.path.join(pruned_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_p = json.load(fh)
        self.assertEqual(dj_p["verdict"], "INCIDENTS_FOUND")
        self.assertEqual(dj_p["pruned_or_capped_severe"], 1)

        # 2. Critical gpu_error skipped via cap_notice (tiny max_bundle_mb -> 0 bundles on disk!) -> MUST exit 1!
        tiny_dir = os.path.join(self.tmp, "d_tiny_cap_severe")
        obs_t = _make_observer(tiny_dir, max_bundle_mb=0.0001, cooldown_s=0.0)
        obs_t.emit_session_start()
        self.assertIsNone(obs_t.trigger_incident(reason="gpu_error", subreason="c_skip", event_ts=5.0))
        obs_t.emit_session_end(elapsed_s=10.0)
        self.assertEqual(os.listdir(obs_t.incidents_dir), [])
        self.assertEqual(self._run_digest_cli(tiny_dir), 1)
        with open(os.path.join(tiny_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_t = json.load(fh)
        self.assertEqual(dj_t["verdict"], "INCIDENTS_FOUND")
        self.assertEqual(dj_t["incident_counts"]["total"], 0)
        self.assertEqual(dj_t["pruned_or_capped_severe"], 1)

        # 3. Warning bundle on disk + screenshot-bearing critical gpu_error skipped via cap_notice -> exit 1!
        # Paired with same-cap negative control where an info heartbeat is skipped via cap_notice -> exit 3 (WARNINGS)!
        w_img, h_img = 64, 64
        need = w_img * h_img * 3
        blocks = [hashlib.sha256(struct.pack(">I", blk)).digest() for blk in range((need // 32) + 1)]
        big_rgb = b"".join(blocks)[:need]

        def big_shot(pid, out_path):
            if pid == 555:
                shadow_watch.write_png_rgb(out_path, w_img, h_img, big_rgb)
                return "ok", "printwindow_full"
            return "unavailable:no_window", "none"

        for tag, second_reason, want_rc, want_verdict, want_severe in (
            ("mixed_crit_skip", "gpu_error", 1, "INCIDENTS_FOUND", 1),
            ("mixed_info_skip", "periodic_heartbeat", 3, "WARNINGS", 0),
        ):
            m_dir = os.path.join(self.tmp, tag)
            # 0.005 MiB (~5.2 KB) fits a screenshot-less warning (~1.2 KB) while rejecting a ~13 KB PNG bundle!
            obs_m = _make_observer(
                m_dir, pid=0, max_bundle_mb=0.005, screenshots_enabled=True, capture_fn=big_shot, cooldown_s=0.0
            )
            obs_m.emit_session_start()
            self.assertIsNotNone(obs_m.trigger_incident(reason="fallback_engaged", subreason="w_fit", event_ts=1.0))
            obs_m.pid = 555
            self.assertIsNone(obs_m.trigger_incident(reason=second_reason, subreason="big_skip", event_ts=2.0))
            obs_m.emit_session_end(elapsed_s=10.0)
            self.assertEqual(self._run_digest_cli(m_dir), want_rc, tag)
            with open(os.path.join(m_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                dj_m = json.load(fh)
            self.assertEqual(dj_m["verdict"], want_verdict, tag)
            self.assertEqual(dj_m["pruned_or_capped_severe"], want_severe, tag)

    def test_digest_released_fallback_not_resurrected_with_negative_control(self):
        # Engage gpu_unpack at t=10s (creating an incident.json snapshot with engaged_fallbacks=[gpu_unpack]),
        # then release gpu_unpack at t=20s in collected/vp.log -> currently_in_fallback MUST be False!
        for tag, include_release, want_active_fb, want_ids in (
            ("fb_released", True, False, []),
            ("fb_still_engaged", False, True, ["gpu_unpack"]),
        ):
            out_dir = os.path.join(self.tmp, tag)
            col_dir = os.path.join(out_dir, "collected")
            os.makedirs(col_dir, exist_ok=True)
            lines = [
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=1000.000 kind=session build_id=BLD_FB_REL commit=1" % _wall_str(self.start_local, 1),
                "%s | VPEV1 t=10000.000 kind=fallback state=engaged id=gpu_unpack reason=temp_fmt"
                % _wall_str(self.start_local, 10),
            ]
            if include_release:
                lines.append(
                    "%s | VPEV1 t=20000.000 kind=fallback state=released id=gpu_unpack"
                    % _wall_str(self.start_local, 20)
                )
            with open(os.path.join(col_dir, "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
                fh.write("\n".join(lines) + "\n")

            obs = _make_observer(out_dir, working_dir=self.work_dir, cooldown_s=0.0)
            obs.emit_session_start()
            for lno, ln in enumerate(lines, start=1):
                obs.process_log_line(lno, ln)
            obs.emit_health(elapsed_s=25.0)
            obs.emit_session_end(elapsed_s=30.0)

            self.assertEqual(self._run_digest_cli(out_dir), 3, tag)
            with open(os.path.join(out_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                dj = json.load(fh)
            cap_row = [m for m in dj["module_engagement"] if m["module"] == "input.capture"][0]
            self.assertEqual(cap_row["state"], "fallback", tag)
            self.assertEqual(cap_row["fallback_count"], 1, tag)
            self.assertIs(cap_row["currently_in_fallback"], want_active_fb, tag)
            self.assertEqual(cap_row["engaged_fallback_ids"], want_ids, tag)

    def test_digest_videoprocessor_refusal_atomic_tmp_cleanup_vpev_dv_skip_and_raw_io_note(self):
        # 1. Refuses --out under C:\Videoprocessor with exit code 2 before touching disk.
        vp_out = r"C:\Videoprocessor\shadow-digest-redteam-must-not-exist-985"
        vp_existed = os.path.exists(vp_out)
        err_buf = io.StringIO()
        with redirect_stderr(err_buf):
            rc_vp = shadow_digest.main(["--out", vp_out])
        self.assertEqual(rc_vp, 2)
        self.assertIn("REFUSED", err_buf.getvalue())
        if not vp_existed:
            self.assertFalse(os.path.exists(vp_out))

        # 2. _atomic_write_text cleans up .tmp.<pid> on os.replace failure and shadow_digest.main exits 2.
        fail_dir = os.path.join(self.tmp, "d_write_fail")
        obs_f = _make_observer(fail_dir, cooldown_s=0.0)
        obs_f.emit_session_start()
        obs_f.emit_session_end(elapsed_s=5.0)
        with mock.patch("shadow_digest.os.replace", side_effect=OSError("simulated_replace_error")):
            err_w = io.StringIO()
            with redirect_stderr(err_w):
                rc_w = shadow_digest.main(["--out", fail_dir])
        self.assertEqual(rc_w, 2)
        leftover_tmps = [n for n in os.listdir(fail_dir) if ".tmp." in n]
        self.assertEqual(leftover_tmps, [], "atomic write failure must remove temporary .tmp.* file")

        # 3. VPEV1 lines mentioning "Dolby Vision: tunnel locked" inside quoted fields are skipped by raw DV scan,
        # and raw-scan OSError is surfaced in digest["notes"] (Rule 4).
        scan_dir = os.path.join(self.tmp, "d_raw_scan")
        col_dir = os.path.join(scan_dir, "collected")
        os.makedirs(col_dir, exist_ok=True)
        vp_log = os.path.join(col_dir, "vp.log")
        with open(vp_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(
                "%s | === VP LOG SESSION START ===\n"
                "%s | VPEV1 t=1000.000 kind=session build_id=BLD_RAW commit=1\n"
                '%s | VPEV1 t=2000.000 kind=fallback state=engaged id=deband reason="Dolby Vision: tunnel locked"\n'
                % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1), _wall_str(self.start_local, 2))
            )
        obs_s = _make_observer(scan_dir, cooldown_s=0.0)
        obs_s.emit_session_start()
        obs_s.emit_session_end(elapsed_s=10.0)
        dj_vpev = shadow_digest.generate_digest(scan_dir)
        self.assertEqual(dj_vpev["signal_timeline"], [], "VPEV1 line must not double-match legacy raw DV regex")

        # Simulate OSError strictly during _extract_timeline_and_modules raw scan (3rd open of vp.log:
        # 1st in parse.parse_file, 2nd in check_gpu not called here -> 2nd open is raw scan!).
        real_open = open
        vp_log_opens = [0]

        def fail_second_vp_open(path, *args, **kwargs):
            if os.path.abspath(path) == os.path.abspath(vp_log):
                vp_log_opens[0] += 1
                if vp_log_opens[0] >= 2:
                    raise OSError("raw_scan_read_denied")
            return real_open(path, *args, **kwargs)

        with mock.patch("builtins.open", side_effect=fail_second_vp_open):
            dj_io = shadow_digest.generate_digest(scan_dir)
        self.assertTrue(
            any("failed to read" in n and "raw_scan_read_denied" in n for n in dj_io["notes"]),
            dj_io["notes"],
        )
        self.assertEqual(dj_io["verdict"], "WARNINGS")

    def test_digest_corrupt_files_and_tail_io_errors_escalate_to_warnings_never_clean(self):
        def seed_clean_session(name):
            s_dir = os.path.join(self.tmp, name)
            col_dir = os.path.join(s_dir, "collected")
            os.makedirs(col_dir, exist_ok=True)
            self._write_csv(s_dir)
            with open(os.path.join(col_dir, "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
                fh.write(
                    "%s | === VP LOG SESSION START ===\n"
                    "%s | VPEV1 t=1000.000 kind=session build_id=BLD_ESC commit=1\n"
                    % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1))
                )
            with open(os.path.join(s_dir, "report.json"), "w", encoding="utf-8") as fh:
                json.dump({"overall": "PASS", "build_id": "BLD_ESC"}, fh)
            with open(os.path.join(s_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
                json.dump({"pid": 123, "exit_code": 0, "crash": False, "reason": "hours_elapsed"}, fh)
            obs = _make_observer(s_dir, working_dir=self.work_dir, cooldown_s=0.0)
            obs.emit_session_start()
            obs.trigger_incident(reason="signal_transition", subreason="SDR", event_ts=5.0)
            return s_dir, obs

        # Mandatory negative control: uncorrupted baseline returns CLEAN (exit 0) with tail_io_errors == 0.
        ctrl_dir, ctrl_obs = seed_clean_session("esc_ctrl_clean")
        ctrl_obs.emit_session_end(elapsed_s=2100.0)
        self.assertEqual(self._run_digest_cli(ctrl_dir), 0)
        with open(os.path.join(ctrl_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_ctrl = json.load(fh)
        self.assertEqual(dj_ctrl["verdict"], "CLEAN")
        self.assertEqual(dj_ctrl["tail_io_errors"], 0)
        self.assertEqual(dj_ctrl["last_tail_error"], "")

        # 1. tail_io_errors > 0 -> WARNINGS (exit 3), surfaced in both shadow-digest.json and shadow-digest.md!
        tio_dir, tio_obs = seed_clean_session("esc_tail_io")
        tio_obs.emit_health(
            elapsed_s=60.0,
            tail_io_errors=3,
            last_tail_error="read_chunk: PermissionError: vp_log_locked_by_antivirus",
        )
        tio_obs.emit_session_end(
            elapsed_s=2100.0,
            tail_io_errors=3,
            last_tail_error="read_chunk: PermissionError: vp_log_locked_by_antivirus",
        )
        self.assertEqual(self._run_digest_cli(tio_dir), 3)
        with open(os.path.join(tio_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_tio = json.load(fh)
        with open(os.path.join(tio_dir, "shadow-digest.md"), "r", encoding="utf-8") as fh:
            md_tio = fh.read()
        self.assertEqual(dj_tio["verdict"], "WARNINGS")
        self.assertEqual(dj_tio["tail_io_errors"], 3)
        self.assertEqual(dj_tio["last_tail_error"], "read_chunk: PermissionError: vp_log_locked_by_antivirus")
        self.assertIn("Tail I/O errors: `3`", md_tio)
        self.assertIn("vp_log_locked_by_antivirus", md_tio)

        # 2. Corrupt incident.json inside an incident directory -> WARNINGS (exit 3, NEVER CLEAN!).
        cinc_dir, cinc_obs = seed_clean_session("esc_corrupt_inc")
        cinc_obs.emit_session_end(elapsed_s=2100.0)
        with open(os.path.join(cinc_obs._bundles[0]["path"], "incident.json"), "w", encoding="utf-8") as fh:
            fh.write("{corrupt_incident_json")
        self.assertEqual(self._run_digest_cli(cinc_dir), 3)
        with open(os.path.join(cinc_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_cinc = json.load(fh)
        self.assertEqual(dj_cinc["verdict"], "WARNINGS")
        self.assertTrue(any("unreadable incident.json" in n for n in dj_cinc["notes"]))

        # 3. Missing incident.json inside an incident directory -> WARNINGS (exit 3).
        minc_dir, minc_obs = seed_clean_session("esc_missing_inc")
        minc_obs.emit_session_end(elapsed_s=2100.0)
        os.remove(os.path.join(minc_obs._bundles[0]["path"], "incident.json"))
        self.assertEqual(self._run_digest_cli(minc_dir), 3)
        with open(os.path.join(minc_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_minc = json.load(fh)
        self.assertEqual(dj_minc["verdict"], "WARNINGS")
        self.assertTrue(any("missing incident.json" in n for n in dj_minc["notes"]))

        # 4. Corrupt report.json -> WARNINGS (exit 3).
        crep_dir, crep_obs = seed_clean_session("esc_corrupt_report")
        crep_obs.emit_session_end(elapsed_s=2100.0)
        with open(os.path.join(crep_dir, "report.json"), "w", encoding="utf-8") as fh:
            fh.write("{corrupt_report_json")
        self.assertEqual(self._run_digest_cli(crep_dir), 3)
        with open(os.path.join(crep_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_crep = json.load(fh)
        self.assertEqual(dj_crep["verdict"], "WARNINGS")
        self.assertTrue(any("report.json unreadable" in n for n in dj_crep["notes"]))

        # 5. Corrupt soak-exit.json -> WARNINGS (exit 3).
        cexit_dir, cexit_obs = seed_clean_session("esc_corrupt_exit")
        cexit_obs.emit_session_end(elapsed_s=2100.0)
        with open(os.path.join(cexit_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
            fh.write("{corrupt_soak_exit_json")
        self.assertEqual(self._run_digest_cli(cexit_dir), 3)
        with open(os.path.join(cexit_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_cexit = json.load(fh)
        self.assertEqual(dj_cexit["verdict"], "WARNINGS")
        self.assertTrue(any("soak-exit.json unreadable" in n for n in dj_cexit["notes"]))

        # 6. scan_errors recorded in session_start -> WARNINGS (exit 3).
        scan_err_dir, scan_err_obs = seed_clean_session("esc_scan_errors")
        scan_err_obs.scan_errors = ["unreadable 0000_old/incident.json: bad json"]
        with open(scan_err_obs.events_path, "w", encoding="utf-8") as fh:
            fh.write("")
        scan_err_obs.emit_session_start()
        scan_err_obs.emit_session_end(elapsed_s=2100.0)
        self.assertEqual(self._run_digest_cli(scan_err_dir), 3)
        with open(os.path.join(scan_err_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["verdict"], "WARNINGS")


# ----------------------------------------------------------------------------------------------
# 9. End-to-end CLI flow (--once, live --stop-file subprocess, run_soak.ps1 -ShadowObserve validation)

class EndToEndCliTests(_TempWorkspaceCase):
    _cls_tmp = None
    _sleep_exe_template = None

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls._cls_tmp = tempfile.mkdtemp(prefix="vp-shadow-e2e-bin-")
        cs_path = os.path.join(cls._cls_tmp, "vp_sleep_dummy.cs")
        exe_path = os.path.join(cls._cls_tmp, "vp_sleep_dummy.exe")
        with open(cs_path, "w", encoding="utf-8") as fh:
            fh.write(
                "using System;\n"
                "using System.Threading;\n"
                "class VpSleepDummy {\n"
                "    static int Main(string[] args) {\n"
                "        int ms = (args.Length > 0) ? int.Parse(args[0]) : 5000;\n"
                "        Thread.Sleep(ms);\n"
                "        return 0;\n"
                "    }\n"
                "}\n"
            )
        sys_root = os.environ.get("SystemRoot", r"C:\Windows")
        csc = os.path.join(sys_root, "Microsoft.NET", "Framework64", "v4.0.30319", "csc.exe")
        res = subprocess.run([csc, "/nologo", "/target:winexe", "/out:" + exe_path, cs_path],
                             capture_output=True, text=True, timeout=30)
        if res.returncode != 0 or not os.path.isfile(exe_path):
            raise RuntimeError("failed to compile dummy sleep helper: %s %s" % (res.stdout, res.stderr))
        cls._sleep_exe_template = exe_path

    @classmethod
    def tearDownClass(cls):
        if cls._cls_tmp and os.path.isdir(cls._cls_tmp):
            shutil.rmtree(cls._cls_tmp, ignore_errors=True)
        super().tearDownClass()

    def setUp(self):
        super().setUp()
        self.watch_script = os.path.join(_HERE, "shadow_watch.py")
        self.digest_script = os.path.join(_HERE, "shadow_digest.py")
        self.runner_ps1 = os.path.join(_HERE, "run_soak.ps1")
        self.ext_cwd = os.path.join(self.tmp, "external_cwd")
        os.makedirs(self.ext_cwd, exist_ok=True)

    def test_shadow_watch_once_cli_from_any_cwd_and_digest(self):
        with open(os.path.join(self.work_dir, "vpv.cfg"), "w", encoding="utf-8") as fh:
            fh.write("deband = on\n")
        log_path = os.path.join(self.logs_dir, "vp.log")
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(
                "%s | === VP LOG SESSION START ===\n"
                "%s | VPEV1 t=1000.000 kind=session build_id=E2E_ONCE commit=abc\n"
                "%s | VPEV1 t=5000.000 kind=fallback state=engaged id=deband reason=e2e\n"
                % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1), _wall_str(self.start_local, 5))
            )
        before_hash = _hash_tree(self.work_dir)

        r_watch = subprocess.run(
            [
                sys.executable, "-I", "-B", self.watch_script,
                "--working-dir", self.work_dir,
                "--out", self.out_dir,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ],
            cwd=self.ext_cwd,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(r_watch.returncode, 0, r_watch.stderr)
        self.assertEqual(_hash_tree(self.work_dir), before_hash)

        evs = _read_jsonl_file(os.path.join(self.out_dir, "shadow-events.jsonl"))
        self.assertEqual(evs[0]["type"], "session_start")
        self.assertEqual(evs[-1]["type"], "session_end")
        self.assertEqual(evs[-1]["reason"], "once_complete")

        r_dig = subprocess.run(
            [sys.executable, "-I", "-B", self.digest_script, "--out", self.out_dir, "--log", log_path],
            cwd=self.ext_cwd,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(r_dig.returncode, 3, r_dig.stderr)  # fallback_engaged -> WARNINGS (exit 3)

    def test_shadow_watch_live_subprocess_stop_file_and_digest(self):
        log_path = os.path.join(self.logs_dir, "vp.log")
        now_utc = datetime.datetime.now(datetime.timezone.utc)
        now_local = now_utc.astimezone().replace(tzinfo=None)
        launch_iso = now_utc.strftime("%Y-%m-%dT%H:%M:%SZ")

        with open(os.path.join(self.work_dir, "vpv.cfg"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("resync_event = shadow\n")
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("%s | === VP LOG SESSION START ===\n" % _wall_str(now_local, 0))

        stop_file = os.path.join(self.tmp, ".shadow-stop")
        events_path = os.path.join(self.out_dir, "shadow-events.jsonl")

        proc = subprocess.Popen(
            [
                sys.executable, "-I", "-B", self.watch_script,
                "--working-dir", self.work_dir,
                "--out", self.out_dir,
                "--launch-utc", launch_iso,
                "--poll-interval-s", "0.05",
                "--no-screenshots",
                "--stop-file", stop_file,
            ],
            cwd=self.ext_cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        expected_work_hash = None
        try:
            # Wait for session_start to flush to shadow-events.jsonl.
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if os.path.isfile(events_path) and _read_jsonl_file(events_path):
                    break
                time.sleep(0.03)
            self.assertTrue(os.path.isfile(events_path), "shadow_watch did not write session_start")

            # Stream a partial write followed by completion + live soak.csv row.
            part_a = "%s | VPEV1 t=2000.000 kind=gpu_er" % _wall_str(now_local, 1)
            part_b = "ror api=d3d11 code=0x887a0005 what=live_stream\n"
            with open(log_path, "a", encoding="utf-8", newline="\n") as fh:
                fh.write(part_a)
                fh.flush()
            time.sleep(0.08)
            with open(os.path.join(self.out_dir, "soak.csv"), "w", encoding="utf-8", newline="\n") as cf:
                cf.write(CSV_HEADER + "\n")
                cf.write("%s,1.0,524288000,262144000,1000,28,8,4,943718400,0,,,,,64\n" % launch_iso)
            with open(log_path, "a", encoding="utf-8", newline="\n") as fh:
                fh.write(part_b)
                fh.flush()
            expected_work_hash = _hash_tree(self.work_dir)

            # Wait until the live gpu_error incident appears in shadow-events.jsonl.
            saw_inc = False
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                evs = _read_jsonl_file(events_path)
                if any(e.get("type") == "incident" and e.get("reason") == "gpu_error" for e in evs):
                    saw_inc = True
                    break
                time.sleep(0.04)
            self.assertTrue(saw_inc, "live gpu_error incident was not emitted before timeout")

            # Signal clean shutdown via --stop-file.
            with open(stop_file, "w", encoding="utf-8") as sf:
                sf.write("stop\n")
            _out, err = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 0, err)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()

        self.assertEqual(_hash_tree(self.work_dir), expected_work_hash)
        final_evs = _read_jsonl_file(events_path)
        self.assertEqual(final_evs[-1]["type"], "session_end")
        self.assertEqual(final_evs[-1]["reason"], "stop_file")

        r_dig = subprocess.run(
            [sys.executable, "-I", "-B", self.digest_script, "--out", self.out_dir, "--log", log_path],
            cwd=self.ext_cwd,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(r_dig.returncode, 1, r_dig.stderr)
        with open(os.path.join(self.out_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["verdict"], "INCIDENTS_FOUND")

    def test_standalone_live_cli_without_launch_utc_attaches_to_active_session(self):
        # Standalone CLI documented workflow (NO --launch-utc):
        #   - Yesterday's session + DEVICE_REMOVED before the active marker -> ignored (ignored_pre_session == 3).
        #   - Active session started 25 s ago (> 15 s before attach!) -> locks onto active session (in_session=True),
        #     warms signal_state from -22s source_change without firing stale pre-attach alerts (-18s fallback).
        #   - Live gpu_error appended at now + 1s -> immediately captured!
        log_path = os.path.join(self.logs_dir, "vp.log")
        now_utc = datetime.datetime.now(datetime.timezone.utc)
        now_local = now_utc.astimezone().replace(tzinfo=None)

        pre_existing_lines = [
            "%s | === VP LOG SESSION START ===" % _wall_str(now_local, -86400),
            "%s | VPEV1 t=100.000 kind=session build_id=YESTERDAY_BLD commit=000" % _wall_str(now_local, -86395),
            "%s | ERROR: DXGI_ERROR_DEVICE_REMOVED yesterday crash" % _wall_str(now_local, -86390),
            "%s | === VP LOG SESSION START ===" % _wall_str(now_local, -25),
            "%s | VPEV1 t=1000.000 kind=session build_id=LIVE_ATTACH_BLD commit=abc" % _wall_str(now_local, -24),
            "%s | VPEV1 t=3000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=tunnel"
            % _wall_str(now_local, -22),
            "%s | VPEV1 t=7000.000 kind=fallback state=engaged id=deband reason=pre_attach_warm"
            % _wall_str(now_local, -18),
        ]
        with open(log_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(pre_existing_lines) + "\n")

        stop_file = os.path.join(self.tmp, ".shadow-stop-attach")
        out_attach = os.path.join(self.tmp, "out_live_attach")
        events_path = os.path.join(out_attach, "shadow-events.jsonl")

        proc = subprocess.Popen(
            [
                sys.executable, "-I", "-B", self.watch_script,
                "--working-dir", self.work_dir,
                "--out", out_attach,
                "--poll-interval-s", "0.05",
                "--health-interval-s", "0.1",
                "--no-screenshots",
                "--stop-file", stop_file,
            ],
            cwd=self.ext_cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            # Wait for first health event to verify pre-attach state hydration and yesterday filtering.
            first_health = None
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if os.path.isfile(events_path):
                    evs = _read_jsonl_file(events_path)
                    healths = [e for e in evs if e.get("type") == "health"]
                    if healths:
                        first_health = healths[0]
                        break
                time.sleep(0.04)
            self.assertIsNotNone(first_health, "shadow_watch did not emit initial health record")
            self.assertIs(first_health["in_session"], True)
            self.assertEqual(first_health["ignored_pre_session"], 3)
            self.assertEqual(first_health["total_incidents"], 0,
                             "must ignore yesterday DEVICE_REMOVED and warm -18s pre-attach fallback without alerting")
            self.assertEqual(first_health["signal_state"].get("dynamic_range"), "DV (tunnel)")

            # Append a live gpu_error stamped now + 1s and verify immediate capture.
            live_ts = datetime.datetime.now(datetime.timezone.utc).astimezone().replace(tzinfo=None)
            with open(log_path, "a", encoding="utf-8", newline="\n") as fh:
                fh.write(
                    "%s | VPEV1 t=26000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=live_post_attach\n"
                    % _wall_str(live_ts, 1)
                )
                fh.flush()

            live_inc = None
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                evs = _read_jsonl_file(events_path)
                found = [e for e in evs if e.get("type") == "incident" and e.get("reason") == "gpu_error"]
                if found:
                    live_inc = found[0]
                    break
                time.sleep(0.04)
            self.assertIsNotNone(live_inc, "post-attach live gpu_error was not captured")
            self.assertEqual(live_inc["signal_state"].get("dynamic_range"), "DV (tunnel)")

            with open(stop_file, "w", encoding="utf-8") as sf:
                sf.write("stop\n")
            _out, err = proc.communicate(timeout=10)
            self.assertEqual(proc.returncode, 0, err)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()

        end_ev = [e for e in _read_jsonl_file(events_path) if e.get("type") == "session_end"][-1]
        self.assertIs(end_ev["in_session"], True)
        self.assertEqual(end_ev["ignored_pre_session"], 3)
        self.assertEqual(end_ev["total_incidents"], 1)

    def test_standalone_once_cli_without_launch_utc_syncs_historical_session_for_digest(self):
        # Historical sessions WITHOUT --launch-utc:
        #   (a) synced from soak.csv (2026-05-10T08:00:00Z),
        #   (b) synced from vp.log SESSION START in same DST season (2026-11-15T08:00:00Z), and
        #   (c) synced from vp.log SESSION START across DST season boundary (2026-05-10T08:00:00Z)!
        cases = (
            ("with_csv", "2026-05-10T08:00:00Z", True),
            ("log_only_same_dst", "2026-11-15T08:00:00Z", False),
            ("log_only_cross_dst", "2026-05-10T08:00:00Z", False),
        )
        for tag, hist_iso, write_csv in cases:
            hist_utc = datetime.datetime.fromisoformat(hist_iso.replace("Z", "+00:00"))
            hist_local = hist_utc.astimezone().replace(tzinfo=None)
            hist_log_lines = [
                "%s | === VP LOG SESSION START ===" % _wall_str(hist_local, 0),
                "%s | VPEV1 t=1000.000 kind=session build_id=HIST_BLD_42 commit=beef" % _wall_str(hist_local, 1),
                "%s | VPEV1 t=60000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.650 p99_ms=17.150 max_ms=18.900"
                % _wall_str(hist_local, 60),
                "%s | VPEV1 t=120000.000 kind=fallback state=engaged id=gpu_unpack reason=hist_once"
                % _wall_str(hist_local, 120),
            ]
            w_dir = os.path.join(self.tmp, "hist_work_" + tag)
            os.makedirs(os.path.join(w_dir, "logs"), exist_ok=True)
            o_dir = os.path.join(self.tmp, "hist_out_" + tag)
            os.makedirs(os.path.join(o_dir, "collected"), exist_ok=True)
            for dst in (os.path.join(w_dir, "logs", "vp.log"), os.path.join(o_dir, "collected", "vp.log")):
                with open(dst, "w", encoding="utf-8", newline="\n") as fh:
                    fh.write("\n".join(hist_log_lines) + "\n")
            if write_csv:
                with open(os.path.join(o_dir, "soak.csv"), "w", encoding="utf-8", newline="\n") as cf:
                    cf.write(CSV_HEADER + "\n")
                    cf.write("%s,0.0,524288000,262144000,1200,32,10,5,943718400,0,,,,,128\n" % hist_iso)
                    cf.write("%s,180.0,524288000,262144000,1200,32,10,5,943718400,0,,,,,512\n"
                             % _utc_str(hist_utc, 180))

            r_w = subprocess.run(
                [
                    sys.executable, "-I", "-B", self.watch_script,
                    "--working-dir", w_dir,
                    "--out", o_dir,
                    "--no-screenshots",
                    "--once",
                ],
                cwd=self.ext_cwd,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(r_w.returncode, 0, "%s: %s" % (tag, r_w.stderr))
            evs = _read_jsonl_file(os.path.join(o_dir, "shadow-events.jsonl"))
            self.assertEqual(evs[0]["type"], "session_start")
            self.assertEqual(len([e for e in evs if e["type"] == "incident"]), 1, tag)

            r_d = subprocess.run(
                [sys.executable, "-I", "-B", self.digest_script, "--out", o_dir],
                cwd=self.ext_cwd,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(r_d.returncode, 3, "%s: %s" % (tag, r_d.stderr))
            with open(os.path.join(o_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                dj = json.load(fh)
            # Check downstream consequence first: build_id & frame_stats MUST NOT be dropped as pre-session!
            self.assertEqual(dj["build_id"], "HIST_BLD_42",
                             "%s: shadow_digest lost build_id (launch_utc=%r vs expected %r)"
                             % (tag, dj["launch_utc"], hist_iso))
            self.assertIsNotNone(dj["telemetry"]["frame_stats"], tag)
            self.assertEqual(dj["telemetry"]["frame_stats"]["windows"], 1, tag)
            self.assertAlmostEqual(dj["telemetry"]["frame_stats"]["p99_median_ms"], 17.15, places=3)
            self.assertEqual(evs[0]["utc"], hist_iso, tag)
            self.assertEqual(dj["launch_utc"], hist_iso, tag)

    def test_run_soak_ps1_live_shadow_observe_with_spaces_and_plain_negative_control(self):
        # End-to-end live test of run_soak.ps1 -ShadowObserve with spaces in -Exe, -WorkingDir, and -Out,
        # paired with backwards-compatibility negative control (exact same run WITHOUT -ShadowObserve).
        bin_sp = os.path.join(self.tmp, "dummy bin spaces")
        os.makedirs(bin_sp, exist_ok=True)
        dummy_exe = os.path.join(bin_sp, "vp dummy sleep.exe")
        shutil.copyfile(self._sleep_exe_template, dummy_exe)

        work_sp = os.path.join(self.tmp, "vp work spaces")
        os.makedirs(os.path.join(work_sp, "logs"), exist_ok=True)
        with open(os.path.join(work_sp, "vpv.cfg"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("deband = on\nresync_event = shadow\n")
        with open(os.path.join(work_sp, "VideoProcessor.cfg"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("output_mode = hdr10\n")

        def _refresh_work_log():
            # Stamp in-session lines +30s ahead right before each run so PowerShell startup or
            # prior-run duration can never push them < -2.0s pre-session.
            now_local = datetime.datetime.now(datetime.timezone.utc).astimezone().replace(tzinfo=None)
            log_lines = [
                "%s | === VP LOG SESSION START ===" % _wall_str(now_local, 30),
                "%s | VPEV1 t=1000.000 kind=session build_id=BLD_SOAK_SPACES commit=777" % _wall_str(now_local, 30),
                "%s | VPEV1 t=2000.000 kind=source_change w=3840 h=2160 rate_num=24000 rate_den=1001 transfer=pq dv=tunnel"
                % _wall_str(now_local, 31),
                "%s | VPEV1 t=3000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=soak_live_spaces"
                % _wall_str(now_local, 31),
            ]
            with open(os.path.join(work_sp, "logs", "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
                fh.write("\n".join(log_lines) + "\n")
            return _hash_tree(work_sp)

        out_shadow = os.path.join(self.tmp, "soak out shadow")
        out_plain = os.path.join(self.tmp, "soak out plain")
        tracked_pids = []
        try:
            # 1. Positive run WITH -ShadowObserve and explicit non-default parameter forwarding
            before_hash_sh = _refresh_work_log()
            cmd_shadow = [
                "powershell.exe", "-NoProfile", "-ExecutionPolicy", "RemoteSigned",
                "-File", self.runner_ps1,
                "-Exe", dummy_exe,
                "-WorkingDir", work_sp,
                "-Arguments", "7500",
                "-Hours", "0.001",
                "-IntervalSeconds", "1",
                "-Out", out_shadow,
                "-ShadowObserve",
                "-HeartbeatMinutes", "0.05",
                "-MaxIncidents", "42",
                "-MaxBundleMb", "123",
                "-NoScreenshots",
            ]
            done_sh = subprocess.run(cmd_shadow, cwd=self.ext_cwd, capture_output=True, text=True, timeout=60)
            m_wpid = re.search(r"started shadow_watch PID (\d+)", done_sh.stdout)
            if m_wpid:
                tracked_pids.append(int(m_wpid.group(1)))
            exit_sh_path = os.path.join(out_shadow, "soak-exit.json")
            if os.path.isfile(exit_sh_path):
                with open(exit_sh_path, "r", encoding="utf-8-sig") as fh:
                    tracked_pids.append(int(json.load(fh)["pid"]))

            self.assertEqual(done_sh.returncode, 1,
                             "expected report FAIL exit 1 on gpu_error; stdout=%s stderr=%s"
                             % (done_sh.stdout, done_sh.stderr))
            self.assertIsNotNone(m_wpid, "run_soak.ps1 did not log shadow_watch PID: %s" % done_sh.stdout)
            watcher_pid = int(m_wpid.group(1))
            self.assertFalse(os.path.exists(os.path.join(out_shadow, ".shadow-stop")),
                             ".shadow-stop sentinel must be cleaned up")

            with open(exit_sh_path, "r", encoding="utf-8-sig") as fh:
                exit_sh = json.load(fh)
            self.assertIs(exit_sh["crash"], False)
            self.assertEqual(exit_sh["reason"], "hours_elapsed")
            vp_pid = int(exit_sh["pid"])

            # Verify zero orphan watcher PID and zero orphan launched child PID.
            self.assertFalse(_is_pid_running(watcher_pid), "orphan shadow_watch PID %d still running" % watcher_pid)
            self.assertFalse(_is_pid_running(vp_pid), "orphan child PID %d still running" % vp_pid)

            notes_path = os.path.join(out_shadow, "soak-notes.txt")
            if os.path.isfile(notes_path):
                with open(notes_path, "r", encoding="utf-8", errors="replace") as fh:
                    notes_txt = fh.read()
                self.assertNotIn("exited early", notes_txt)
                self.assertNotIn("did not exit", notes_txt)
                self.assertNotIn("shadow_digest.py failed", notes_txt)

            sh_events = _read_jsonl_file(os.path.join(out_shadow, "shadow-events.jsonl"))
            self.assertEqual(sh_events[0]["type"], "session_start")
            self.assertEqual(sh_events[0]["heartbeat_minutes"], 0.05)
            self.assertEqual(sh_events[0]["max_incidents"], 42)
            self.assertEqual(sh_events[0]["max_bundle_mb"], 123.0)
            self.assertIs(sh_events[0]["screenshots_enabled"], False)
            self.assertEqual(sh_events[-1]["type"], "session_end")
            self.assertEqual(sh_events[-1]["reason"], "stop_file")
            inc_events = [e for e in sh_events if e["type"] == "incident"]
            inc_reasons = {e["reason"] for e in inc_events}
            self.assertTrue({"signal_transition", "gpu_error"}.issubset(inc_reasons), inc_reasons)
            self.assertTrue(inc_reasons.issubset({"signal_transition", "gpu_error", "periodic_heartbeat"}), inc_reasons)

            inc_dirs = sorted(os.listdir(os.path.join(out_shadow, "incidents")))
            self.assertEqual(len(inc_dirs), len(inc_events))
            self.assertGreaterEqual(len(inc_dirs), 2)
            self.assertFalse(any(n.startswith(".tmp_") for n in inc_dirs))
            for dname in inc_dirs:
                with open(os.path.join(out_shadow, "incidents", dname, "incident.json"), "r", encoding="utf-8") as fh:
                    imeta = json.load(fh)
                self.assertEqual(imeta["cfg_snapshot_status"], "ok")

            self.assertTrue(os.path.isfile(os.path.join(out_shadow, "shadow-digest.md")))
            with open(os.path.join(out_shadow, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                dj = json.load(fh)
            self.assertEqual(dj["verdict"], "INCIDENTS_FOUND")
            self.assertEqual(dj["build_id"], "BLD_SOAK_SPACES")
            self.assertEqual(dj["incident_counts"]["critical"], 1)
            self.assertGreaterEqual(dj["telemetry"]["csv_samples"], 2)
            self.assertEqual(_hash_tree(work_sp), before_hash_sh)

            # 2. Backwards-compatibility negative control: refresh vp.log timestamps & hash right before plain run!
            before_hash_pl = _refresh_work_log()
            cmd_plain = [
                "powershell.exe", "-NoProfile", "-ExecutionPolicy", "RemoteSigned",
                "-File", self.runner_ps1,
                "-Exe", dummy_exe,
                "-WorkingDir", work_sp,
                "-Arguments", "7500",
                "-Hours", "0.001",
                "-IntervalSeconds", "1",
                "-Out", out_plain,
            ]
            done_pl = subprocess.run(cmd_plain, cwd=self.ext_cwd, capture_output=True, text=True, timeout=60)
            exit_pl_path = os.path.join(out_plain, "soak-exit.json")
            if os.path.isfile(exit_pl_path):
                with open(exit_pl_path, "r", encoding="utf-8-sig") as fh:
                    tracked_pids.append(int(json.load(fh)["pid"]))

            self.assertEqual(done_pl.returncode, 1,
                             "plain run rc=%d stdout=%s stderr=%s" % (done_pl.returncode, done_pl.stdout, done_pl.stderr))
            self.assertNotIn("shadow_watch", done_pl.stdout)
            self.assertTrue(os.path.isfile(os.path.join(out_plain, "soak.csv")))
            self.assertTrue(os.path.isfile(os.path.join(out_plain, "report.json")))
            self.assertTrue(os.path.isfile(os.path.join(out_plain, "collected", "vp.log")))
            plain_entries = os.listdir(out_plain)
            shadow_artifacts = [
                n for n in plain_entries
                if "shadow" in n.lower() or n == "incidents"
            ]
            self.assertEqual(shadow_artifacts, [],
                             "run_soak.ps1 without -ShadowObserve must create zero shadow/incidents files")
            with open(exit_pl_path, "r", encoding="utf-8-sig") as fh:
                plain_pid = int(json.load(fh)["pid"])
            self.assertFalse(_is_pid_running(plain_pid))
            self.assertEqual(_hash_tree(work_sp), before_hash_pl)
        finally:
            for pid in tracked_pids:
                if _is_pid_running(pid):
                    try:
                        os.kill(pid, 9)
                    except OSError:
                        pass

    def test_run_soak_ps1_shadow_observe_parameter_refusals(self):
        bin_dir = os.path.join(self.tmp, "dummy_bin")
        os.makedirs(bin_dir, exist_ok=True)
        dummy_exe = os.path.join(bin_dir, "vp_shadow_redteam_dummy.exe")
        shutil.copyfile(self._sleep_exe_template, dummy_exe)

        before_hash = _hash_tree(self.work_dir)
        invalid_cases = [
            ("hb_neg", ["-HeartbeatMinutes", "-1"]),
            ("mi_zero", ["-MaxIncidents", "0"]),
            ("mb_zero", ["-MaxBundleMb", "0"]),
        ]
        for tag, extra_args in invalid_cases:
            bad_out = os.path.join(self.tmp, "ps_refused_" + tag)
            cmd = [
                "powershell.exe", "-NoProfile", "-ExecutionPolicy", "RemoteSigned",
                "-File", self.runner_ps1,
                "-Exe", dummy_exe,
                "-WorkingDir", self.work_dir,
                "-Hours", "0.01",
                "-Out", bad_out,
                "-ShadowObserve",
            ] + extra_args
            done = subprocess.run(cmd, cwd=self.ext_cwd, capture_output=True, text=True, timeout=30)
            self.assertEqual(done.returncode, 2, "%s: rc=%d stderr=%s" % (tag, done.returncode, done.stderr))
            self.assertIn("REFUSED", done.stderr + done.stdout)
            self.assertFalse(os.path.exists(bad_out), "%s created -Out before validation passed" % tag)

        self.assertEqual(_hash_tree(self.work_dir), before_hash)


# ----------------------------------------------------------------------------------------------
# 10. Round 4 Adversarial Audit Regression & Hardening Tests

class Round4AdversarialAuditTests(_TempWorkspaceCase):
    def _run_digest_quiet(self, out_dir):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        with redirect_stdout(out_buf), redirect_stderr(err_buf):
            return shadow_digest.main(["--out", out_dir])

    def _seed_clean_digest_dir(self, sub_name):
        s_dir = os.path.join(self.tmp, sub_name)
        col_dir = os.path.join(s_dir, "collected")
        os.makedirs(col_dir, exist_ok=True)
        with open(os.path.join(s_dir, "soak.csv"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(CSV_HEADER + "\n")
            for idx in range(8):
                el = idx * 300
                utc = _utc_str(self.launch_utc, el)
                fh.write("%s,%d,%d,%d,1200,32,10,5,%d,1048576,30,50,1600,7000,512\n" % (
                    utc, el, 500 * MB, 250 * MB, 900 * MB
                ))
        with open(os.path.join(col_dir, "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(
                "%s | === VP LOG SESSION START ===\n"
                "%s | VPEV1 t=1000.000 kind=session build_id=BLD_R4 commit=1\n"
                % (_wall_str(self.start_local, 0), _wall_str(self.start_local, 1))
            )
        with open(os.path.join(s_dir, "report.json"), "w", encoding="utf-8") as fh:
            json.dump({"overall": "PASS", "build_id": "BLD_R4"}, fh)
        with open(os.path.join(s_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
            json.dump({"pid": 321, "exit_code": 0, "crash": False, "reason": "hours_elapsed"}, fh)
        return s_dir

    def test_r4_high1_permission_error_retry_live_survival_and_bundle_collision(self):
        # 1. Transient PermissionError on os.replace (fails twice, succeeds on 3rd attempt) -> 0 .tmp_* residue.
        obs_retry = _make_observer(os.path.join(self.tmp, "r4_perm_retry"), cooldown_s=30.0)
        real_replace = os.replace
        attempts = [0]
        slept = []

        def flaky_replace(src, dst):
            attempts[0] += 1
            if attempts[0] <= 2:
                raise PermissionError("transient_av_indexer_lock_%d" % attempts[0])
            return real_replace(src, dst)

        with mock.patch("shadow_watch.os.replace", side_effect=flaky_replace), \
                mock.patch("shadow_watch.time.sleep", side_effect=slept.append):
            meta = obs_retry.trigger_incident(
                reason="gpu_error", subreason="d3d11:transient_ok", detail="recovered on 3rd try", event_ts=10.0
            )
        self.assertIsNotNone(meta)
        self.assertEqual(meta["seq"], 1)
        self.assertEqual(attempts[0], 3)
        self.assertEqual(len(slept), 2)
        self.assertAlmostEqual(slept[0], 0.02, places=4)
        self.assertAlmostEqual(slept[1], 0.04, places=4)
        retry_entries = os.listdir(obs_retry.incidents_dir)
        self.assertEqual(len(retry_entries), 1)
        self.assertFalse(any(n.startswith(".tmp_") for n in retry_entries))
        self.assertTrue(os.path.isfile(os.path.join(obs_retry._bundles[0]["path"], "incident.json")))
        retry_evs = _read_jsonl_file(obs_retry.events_path)
        self.assertEqual([e["type"] for e in retry_evs], ["incident"])

        # Deterministic collision counter: pre-existing base and _1 directories advance cleanly to _2.
        compact_ts = shadow_watch._fmt_utc_compact(self.launch_utc)
        base_col = "0002_%s_gpu_error" % compact_ts
        for suffix in ("", "_1"):
            cdir = os.path.join(obs_retry.incidents_dir, base_col + suffix)
            os.makedirs(cdir, exist_ok=True)
            with open(os.path.join(cdir, "keep.txt"), "w", encoding="utf-8") as fh:
                fh.write("preserve" + suffix)
        meta_col = obs_retry.trigger_incident(
            reason="gpu_error", subreason="d3d11:collision_test", event_ts=50.0
        )
        self.assertIsNotNone(meta_col)
        self.assertEqual(obs_retry._bundles[-1]["name"], base_col + "_2")
        self.assertTrue(os.path.isfile(os.path.join(obs_retry.incidents_dir, base_col, "keep.txt")))
        self.assertTrue(os.path.isfile(os.path.join(obs_retry.incidents_dir, base_col + "_1", "keep.txt")))

        # 2. Persistent PermissionError during shadow_watch.main(["--once", ...]) on critical gpu_error +
        # subsequent warning line -> shadow_watch survives (rc == 0), emits bundle_error (severity="critical"),
        # commits the subsequent warning bundle, AND shadow_digest returns 1 (INCIDENTS_FOUND)!
        log_crit = os.path.join(self.logs_dir, "vp.log")
        with open(log_crit, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=1000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=persistent_crit_lock"
                % _wall_str(self.start_local, 1),
                "%s | VPEV1 t=2000.000 kind=fallback state=engaged id=deband reason=subsequent_warn_ok"
                % _wall_str(self.start_local, 2),
            ]) + "\n")

        def lock_only_gpu_error(src, dst):
            if str(dst).endswith("_gpu_error"):
                raise PermissionError("persistent_gpu_bundle_locked")
            return real_replace(src, dst)

        crit_out = os.path.join(self.tmp, "r4_persist_crit_out")
        err_watch = io.StringIO()
        with mock.patch("shadow_watch.os.replace", side_effect=lock_only_gpu_error), \
                mock.patch("shadow_watch.time.sleep", side_effect=lambda _s: None), \
                redirect_stderr(err_watch):
            rc_watch = shadow_watch.main([
                "--working-dir", self.work_dir,
                "--out", crit_out,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ])
        self.assertEqual(rc_watch, 0, err_watch.getvalue())
        self.assertIn("process_log_line", err_watch.getvalue())

        crit_inc_entries = os.listdir(os.path.join(crit_out, "incidents"))
        self.assertEqual(len(crit_inc_entries), 1, "subsequent warning bundle must still commit after gpu_error lock")
        self.assertFalse(any(n.startswith(".tmp_") for n in crit_inc_entries))
        self.assertTrue(crit_inc_entries[0].endswith("_fallback_engaged"))

        crit_evs = _read_jsonl_file(os.path.join(crit_out, "shadow-events.jsonl"))
        b_errs = [e for e in crit_evs if e.get("type") == "bundle_error"]
        self.assertEqual(len(b_errs), 1)
        self.assertEqual(b_errs[0]["reason"], "gpu_error")
        self.assertEqual(b_errs[0]["severity"], "critical")
        self.assertIn("PermissionError", b_errs[0]["detail"])
        self.assertEqual(crit_evs[-1]["type"], "session_end")
        self.assertEqual(crit_evs[-1]["reason"], "once_complete")

        self.assertEqual(self._run_digest_quiet(crit_out), 1)
        with open(os.path.join(crit_out, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_crit = json.load(fh)
        self.assertEqual(dj_crit["verdict"], "INCIDENTS_FOUND")
        self.assertGreaterEqual(dj_crit["bundle_errors"], 1)
        self.assertGreaterEqual(dj_crit["pruned_or_capped_severe"], 1)

        # Mandatory negative control: persistent PermissionError ONLY on a non-severe warning bundle ->
        # shadow_watch returns 0, shadow_digest returns 3 (WARNINGS, not 1 INCIDENTS_FOUND and not 0 CLEAN)!
        warn_work = os.path.join(self.tmp, "r4_warn_lock_work")
        os.makedirs(os.path.join(warn_work, "logs"), exist_ok=True)
        with open(os.path.join(warn_work, "logs", "vp.log"), "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=2000.000 kind=fallback state=engaged id=deband reason=persistent_warn_lock"
                % _wall_str(self.start_local, 2),
            ]) + "\n")
        warn_out = os.path.join(self.tmp, "r4_persist_warn_out")
        with mock.patch("shadow_watch.os.replace", side_effect=PermissionError("persistent_warn_locked")), \
                mock.patch("shadow_watch.time.sleep", side_effect=lambda _s: None), \
                redirect_stderr(io.StringIO()):
            rc_w = shadow_watch.main([
                "--working-dir", warn_work,
                "--out", warn_out,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ])
        self.assertEqual(rc_w, 0)
        self.assertEqual(self._run_digest_quiet(warn_out), 3)
        with open(os.path.join(warn_out, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_warn = json.load(fh)
        self.assertEqual(dj_warn["verdict"], "WARNINGS")
        self.assertEqual(dj_warn["bundle_errors"], 1)
        self.assertEqual(dj_warn["pruned_or_capped_severe"], 0)

    def test_r4_high1_fatal_exception_session_end_and_digest_completeness_gates(self):
        # 1. Unexpected fatal RuntimeError from LogTailer.poll -> rc == 1, session_end reason="error:RuntimeError",
        # and shadow_digest returns 3 (WARNINGS)!
        fatal_out = os.path.join(self.tmp, "r4_fatal_runtime")
        err_fatal = io.StringIO()
        with mock.patch.object(shadow_watch.LogTailer, "poll", side_effect=RuntimeError("unexpected_tailer_bug")), \
                redirect_stderr(err_fatal):
            rc_fatal = shadow_watch.main([
                "--working-dir", self.work_dir,
                "--out", fatal_out,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ])
        self.assertEqual(rc_fatal, 1)
        self.assertIn("RuntimeError", err_fatal.getvalue())
        fatal_evs = _read_jsonl_file(os.path.join(fatal_out, "shadow-events.jsonl"))
        self.assertEqual(fatal_evs[0]["type"], "session_start")
        self.assertEqual(fatal_evs[-1]["type"], "session_end")
        self.assertEqual(fatal_evs[-1]["reason"], "error:RuntimeError")

        self.assertEqual(self._run_digest_quiet(fatal_out), 3)
        with open(os.path.join(fatal_out, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_fatal = json.load(fh)
        self.assertEqual(dj_fatal["verdict"], "WARNINGS")
        self.assertTrue(any("error:RuntimeError" in n for n in dj_fatal["notes"]), dj_fatal["notes"])

        # Also verify _tail_diag combines BOTH log_tailer and csv_tailer I/O errors in main().
        both_io_out = os.path.join(self.tmp, "r4_both_tail_io")
        os.makedirs(both_io_out, exist_ok=True)
        log_p = os.path.join(self.logs_dir, "vp.log")
        csv_p = os.path.join(both_io_out, "soak.csv")
        with open(log_p, "w", encoding="utf-8") as fh:
            fh.write("%s | === VP LOG SESSION START ===\n" % _wall_str(self.start_local, 0))
        with open(csv_p, "w", encoding="utf-8") as fh:
            fh.write(CSV_HEADER + "\n")
        real_stat = os.stat

        def stat_fail_both(p, *args, **kwargs):
            ap = os.path.abspath(p)
            if ap == os.path.abspath(log_p):
                raise OSError("log_stat_io_err")
            if ap == os.path.abspath(csv_p):
                raise OSError("csv_stat_io_err")
            return real_stat(p, *args, **kwargs)

        with mock.patch("shadow_watch.os.stat", side_effect=stat_fail_both):
            self.assertEqual(shadow_watch.main([
                "--working-dir", self.work_dir,
                "--out", both_io_out,
                "--launch-utc", "2026-10-30T12:00:00Z",
                "--no-screenshots",
                "--once",
            ]), 0)
        both_end = _read_jsonl_file(os.path.join(both_io_out, "shadow-events.jsonl"))[-1]
        self.assertEqual(both_end["tail_io_errors"], 2)
        self.assertIn("log_stat_io_err", both_end["last_tail_error"])
        self.assertIn("csv_stat_io_err", both_end["last_tail_error"])
        self.assertEqual(self._run_digest_quiet(both_io_out), 3)

        # 2. Mandatory negative control: complete, healthy session with 0-byte stderr log returns 0 (CLEAN).
        clean_ctrl = self._seed_clean_digest_dir("r4_complete_clean_ctrl")
        obs_ctrl = _make_observer(clean_ctrl, working_dir=self.work_dir, cooldown_s=0.0)
        obs_ctrl.emit_session_start()
        obs_ctrl.emit_session_end(elapsed_s=2100.0, in_session=True, ignored_pre_session=2)
        with open(os.path.join(clean_ctrl, "shadow-watch-stderr.log"), "wb"):
            pass
        self.assertEqual(self._run_digest_quiet(clean_ctrl), 0)
        with open(os.path.join(clean_ctrl, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["verdict"], "CLEAN")

        # (a) session_start with missing session_end -> 3 (WARNINGS, NEVER CLEAN!).
        no_end_dir = self._seed_clean_digest_dir("r4_missing_session_end")
        obs_ne = _make_observer(no_end_dir, working_dir=self.work_dir, cooldown_s=0.0)
        obs_ne.emit_session_start()
        self.assertEqual(self._run_digest_quiet(no_end_dir), 3)
        with open(os.path.join(no_end_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_ne = json.load(fh)
        self.assertEqual(dj_ne["verdict"], "WARNINGS")
        self.assertTrue(any("no matching session_end" in n for n in dj_ne["notes"]), dj_ne["notes"])

        # (b) in_session=False with ignored_pre_session > 0 -> 3 (WARNINGS, NEVER CLEAN!).
        never_in_dir = self._seed_clean_digest_dir("r4_never_in_session")
        obs_ni = _make_observer(never_in_dir, working_dir=self.work_dir, cooldown_s=0.0)
        obs_ni.emit_session_start()
        obs_ni.emit_session_end(elapsed_s=2100.0, in_session=False, ignored_pre_session=5)
        self.assertEqual(self._run_digest_quiet(never_in_dir), 3)
        with open(os.path.join(never_in_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_ni = json.load(fh)
        self.assertEqual(dj_ni["verdict"], "WARNINGS")
        self.assertTrue(any("never entered session" in n for n in dj_ni["notes"]), dj_ni["notes"])

        # (c) non-empty shadow-watch-stderr.log -> 3 (WARNINGS, NEVER CLEAN!).
        stderr_dir = self._seed_clean_digest_dir("r4_nonempty_stderr")
        obs_se = _make_observer(stderr_dir, working_dir=self.work_dir, cooldown_s=0.0)
        obs_se.emit_session_start()
        obs_se.emit_session_end(elapsed_s=2100.0, in_session=True, ignored_pre_session=0)
        with open(os.path.join(stderr_dir, "shadow-watch-stderr.log"), "w", encoding="utf-8") as fh:
            fh.write("shadow_watch: warning: transient diagnostics on stderr\n")
        self.assertEqual(self._run_digest_quiet(stderr_dir), 3)
        with open(os.path.join(stderr_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_se = json.load(fh)
        self.assertEqual(dj_se["verdict"], "WARNINGS")
        self.assertTrue(any("shadow-watch-stderr.log is non-empty" in n for n in dj_se["notes"]), dj_se["notes"])

        # (d) completely empty --out directory (zero data sources) -> 3 (WARNINGS, NEVER CLEAN!).
        empty_out = os.path.join(self.tmp, "r4_completely_empty_out")
        os.makedirs(empty_out, exist_ok=True)
        self.assertEqual(self._run_digest_quiet(empty_out), 3)
        with open(os.path.join(empty_out, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj_emp = json.load(fh)
        self.assertEqual(dj_emp["verdict"], "WARNINGS")
        self.assertTrue(any("no soak or shadow data sources found" in n for n in dj_emp["notes"]), dj_emp["notes"])

    def test_r4_high2_dst_fallback_wall_clock_and_backward_cooldown(self):
        dst_launch_utc = datetime.datetime(2026, 11, 1, 5, 30, 0, tzinfo=datetime.timezone.utc)
        dst_start_local = datetime.datetime(2026, 11, 1, 1, 30, 0)

        # 1a. Mandatory pre-marker negative control: 01:05:00 lines BEFORE the 01:30:00 session marker are ignored!
        pre_neg_log = os.path.join(self.logs_dir, "vp_dst_pre_neg.log")
        with open(pre_neg_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "2026-11-01 01:05:00 | === VP LOG SESSION START ===",
                "2026-11-01 01:05:00 | VPEV1 t=100.000 kind=gpu_error api=d3d11 code=0x887a0005 what=stale_pre_marker",
            ]) + "\n")
        neg_tailer = shadow_watch.LogTailer(
            pre_neg_log, session_start_local=dst_start_local, require_session_marker=True
        )
        self.assertEqual(neg_tailer.poll(), [])
        self.assertIs(neg_tailer.in_session, False)
        self.assertEqual(neg_tailer.ignored_pre_session, 2)

        # 1b. Post-session DST fall-back / NTP step-back: 01:30:00 marker -> 01:55:00 benign -> 01:05:00 gpu_error
        # MUST keep in_session=True, ignored_pre_session=0, and emit the live gpu_error!
        dst_log = os.path.join(self.logs_dir, "vp_dst_live.log")
        with open(dst_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "2026-11-01 01:30:00 | === VP LOG SESSION START ===",
                "2026-11-01 01:55:00 | VPEV1 t=1500000.000 kind=session build_id=DST_LIVE commit=abc",
                "2026-11-01 01:05:00 | VPEV1 t=2100000.000 kind=gpu_error api=d3d11 code=0x887a0005 what=dst_fallback_hit",
            ]) + "\n")
        dst_tailer = shadow_watch.LogTailer(
            dst_log, session_start_local=dst_start_local, require_session_marker=True
        )
        polled = dst_tailer.poll()
        self.assertEqual(len(polled), 3)
        self.assertIs(dst_tailer.in_session, True)
        self.assertEqual(dst_tailer.ignored_pre_session, 0)

        dst_obs = _make_observer(os.path.join(self.tmp, "r4_dst_obs"), launch_utc=dst_launch_utc, cooldown_s=30.0)
        dst_obs.session_start_local = dst_start_local
        dst_created = []
        for _src, lno, txt in polled:
            dst_created.extend(dst_obs.process_log_line(lno, txt))
        self.assertEqual(len(dst_created), 1)
        self.assertEqual(dst_created[0]["reason"], "gpu_error")
        self.assertIn("dst_fallback_hit", dst_created[0]["detail"])

        # 2. Backward-clock cooldown: event_ts=1500.0 -> forward 1505.0 suppressed -> backward -1500.0 NOT suppressed!
        cd_obs = _make_observer(os.path.join(self.tmp, "r4_cd_backward"), launch_utc=dst_launch_utc, cooldown_s=30.0)
        ckey = ("gpu_error", "d3d11", "0x887a0005")
        first = cd_obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:0x887a0005", detail="at_01_55", event_ts=1500.0, cooldown_key=ckey
        )
        self.assertIsNotNone(first)
        self.assertEqual(first["suppressed_since_last"], 0)

        # Forward +5s (< 30s cooldown) negative control -> suppressed!
        self.assertIsNone(cd_obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:0x887a0005", detail="fwd_1505", event_ts=1505.0, cooldown_key=ckey
        ))
        self.assertEqual(cd_obs.suppressed_total, 1)

        # Backward clock step to -1500.0 (DST fall-back 01:05 vs 01:30 start) -> MUST NOT lock out alert!
        second = cd_obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:0x887a0005", detail="back_01_05", event_ts=-1500.0, cooldown_key=ckey
        )
        self.assertIsNotNone(second, "backward wall-clock step must never suppress incident under cooldown")
        self.assertEqual(second["seq"], 2)
        self.assertEqual(second["suppressed_since_last"], 1)

        # Forward +5s from new -1500.0 anchor (-1495.0) is throttled normally, and +35s (-1465.0) fires again.
        self.assertIsNone(cd_obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:0x887a0005", detail="dup_after_back", event_ts=-1495.0, cooldown_key=ckey
        ))
        third = cd_obs.trigger_incident(
            reason="gpu_error", subreason="d3d11:0x887a0005", detail="after_back_cd", event_ts=-1465.0, cooldown_key=ckey
        )
        self.assertIsNotNone(third)
        self.assertEqual(third["seq"], 3)
        self.assertEqual(third["suppressed_since_last"], 1)

    def test_r4_med3_pre_warmup_ram_vram_slope_negative_control(self):
        def mk_row(el_s, ram_mb, vram_mb):
            return {
                "utc": _utc_str(self.launch_utc, el_s),
                "elapsed_s": float(el_s),
                "private_bytes": float(ram_mb) * MB,
                "gpu_dedicated": float(vram_mb) * MB,
                "handles": 1200.0,
                "threads": 32.0,
            }

        # Pre-warmup negative control: steep +20 MB/h RAM & VRAM climb at el=0, 600, 1200 (< warmup_s=1800)
        # (+3.333 MB per 600s step, well below sudden-jump limits) MUST produce 0 slope incidents!
        pre_obs = _make_observer(os.path.join(self.tmp, "r4_slope_pre_warmup"), cooldown_s=0.0)
        self.assertEqual(pre_obs.warmup_s, 1800.0)
        pre_incs = []
        for step, el in enumerate((0, 600, 1200)):
            climb = 20.0 * (el / 3600.0)
            pre_incs.extend(pre_obs.process_csv_row(mk_row(el, 500.0 + climb, 900.0 + climb)))
        pre_incs.extend(pre_obs.flush())
        self.assertEqual(pre_incs, [], "steep RAM/VRAM slope before warmup_s=1800 must produce 0 incidents")
        self.assertEqual(pre_obs._ram_ols.n, 0)
        self.assertEqual(pre_obs._vram_ols.n, 0)

        # Verify pre-warmup climb did not pollute OLS state when post-warmup memory stabilizes flat.
        plateau = 20.0 * (1200.0 / 3600.0)
        for el in (1800, 2400, 3000):
            self.assertEqual(pre_obs.process_csv_row(mk_row(el, 500.0 + plateau, 900.0 + plateau)), [])

        # Paired positive control: identical +20 MB/h climb post-warmup (el=1800, 2400, 3000) triggers BOTH slopes!
        post_obs = _make_observer(os.path.join(self.tmp, "r4_slope_post_warmup"), cooldown_s=0.0)
        post_incs = []
        for step, el in enumerate((1800, 2400, 3000)):
            climb = 20.0 * ((el - 1800) / 3600.0)
            post_incs.extend(post_obs.process_csv_row(mk_row(el, 500.0 + climb, 900.0 + climb)))
        post_incs.extend(post_obs.flush())
        self.assertEqual(len(post_incs), 2)
        self.assertEqual({i["subreason"] for i in post_incs}, {"ram_slope", "vram_slope"})
        for inc in post_incs:
            self.assertEqual(inc["reason"], "vram_or_ram_climb")
            self.assertIn("20.00 MB/h", inc["detail"])

    def test_r4_med4_non_dict_json_invalid_seq_and_screenshot_traversal_hardening(self):
        # 1. incident.json containing [], {"seq": null}, {"seq": true}, and {"seq": 1, "screenshot_file": "../escape.png"}
        hard_dir = os.path.join(self.tmp, "r4_json_hardening")
        inc_root = os.path.join(hard_dir, "incidents")
        os.makedirs(inc_root, exist_ok=True)

        # Write a real PNG at incidents/escape.png so naive os.path.join(bdir, "../escape.png") WOULD exist on disk!
        shadow_watch.write_png_rgb(os.path.join(inc_root, "escape.png"), 2, 2, b"\x11\x22\x33" * 4)

        bundle_payloads = (
            ("0001_arr_json", "[]\n"),
            ("0002_null_seq", json.dumps({"seq": None, "severity": "info", "reason": "signal_transition"})),
            ("0003_bool_seq", json.dumps({"seq": True, "severity": "info", "reason": "signal_transition"})),
            ("0004_traversal_slash", json.dumps({
                "seq": 1,
                "severity": "info",
                "reason": "signal_transition",
                "screenshot_status": "ok",
                "screenshot_file": "../escape.png",
            })),
            ("0005_traversal_bslash", json.dumps({
                "seq": 2,
                "severity": "info",
                "reason": "signal_transition",
                "screenshot_status": "ok",
                "screenshot_file": "..\\escape.png",
            })),
        )
        for folder, raw_json in bundle_payloads:
            bpath = os.path.join(inc_root, folder)
            os.makedirs(bpath, exist_ok=True)
            with open(os.path.join(bpath, "incident.json"), "w", encoding="utf-8") as fh:
                fh.write(raw_json)

        # Also add a valid basename screenshot control bundle (seq=3) + bool suppressed_since_last (rejected by digest)
        # + unknown severity / non-container fields (normalized cleanly without crashing).
        valid_bdir = os.path.join(inc_root, "0006_valid_shot")
        os.makedirs(valid_bdir, exist_ok=True)
        shadow_watch.write_png_rgb(os.path.join(valid_bdir, "frame.png"), 2, 2, b"\x44\x55\x66" * 4)
        with open(os.path.join(valid_bdir, "incident.json"), "w", encoding="utf-8") as fh:
            json.dump({
                "seq": 3,
                "severity": "info",
                "reason": "signal_transition",
                "screenshot_status": "ok",
                "screenshot_file": "frame.png",
            }, fh)

        sup_bool_bdir = os.path.join(inc_root, "0007_bool_suppressed")
        os.makedirs(sup_bool_bdir, exist_ok=True)
        with open(os.path.join(sup_bool_bdir, "incident.json"), "w", encoding="utf-8") as fh:
            json.dump({"seq": 4, "severity": "info", "suppressed_since_last": True}, fh)

        noncontainer_bdir = os.path.join(inc_root, "0008_noncontainer_fields")
        os.makedirs(noncontainer_bdir, exist_ok=True)
        with open(os.path.join(noncontainer_bdir, "incident.json"), "w", encoding="utf-8") as fh:
            json.dump({
                "seq": 5,
                "severity": "bogus_unknown_severity",
                "reason": "signal_transition",
                "signal_state": [1, 2],
                "active_modules_seen": 99,
                "engaged_fallbacks": "not_a_list",
            }, fh)

        resumed = _make_observer(hard_dir, max_incidents=10, cooldown_s=0.0)
        self.assertEqual(len(resumed.scan_errors), 3, resumed.scan_errors)
        by_name = {b["name"]: b for b in resumed._bundles}
        for bad_name in ("0001_arr_json", "0002_null_seq", "0003_bool_seq"):
            self.assertEqual(by_name[bad_name]["severity"], "critical", bad_name)
            self.assertEqual(by_name[bad_name]["seq"], 0, bad_name)
        self.assertEqual(by_name["0008_noncontainer_fields"]["severity"], "critical")
        self.assertEqual(resumed._next_seq, 6)

        resumed.emit_session_start()
        resumed.emit_session_end(elapsed_s=30.0)
        self.assertEqual(self._run_digest_quiet(hard_dir), 3)
        with open(os.path.join(hard_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
            dj = json.load(fh)
        self.assertEqual(dj["verdict"], "WARNINGS")
        self.assertEqual([inc["seq"] for inc in dj["incidents"]], [1, 2, 3, 5])
        self.assertIsNone(dj["incidents"][0]["screenshot_rel_path"], "forward-slash traversal must yield None")
        self.assertIsNone(dj["incidents"][1]["screenshot_rel_path"], "backslash traversal must yield None")
        self.assertEqual(dj["incidents"][2]["screenshot_rel_path"], "incidents/0006_valid_shot/frame.png")
        self.assertEqual(dj["incidents"][3]["signal_state"], {})
        self.assertEqual(dj["incidents"][3]["active_modules_seen"], [])
        self.assertEqual(dj["incidents"][3]["engaged_fallbacks"], [])
        for bad_name in ("0001_arr_json", "0002_null_seq", "0003_bool_seq", "0007_bool_suppressed"):
            self.assertTrue(
                any(bad_name in n and "unreadable incident.json" in n for n in dj["notes"]),
                "%s missing from notes: %r" % (bad_name, dj["notes"]),
            )

        # 2. soak-exit.json = [1] and report.json = [] -> shadow_digest does not crash and returns WARNINGS (exit 3)!
        for tag, bad_exit, bad_rep in (
            ("r4_list_exit", "[1]\n", None),
            ("r4_list_report", None, "[]\n"),
            ("r4_list_both", "[1]\n", "[]\n"),
        ):
            nd_dir = self._seed_clean_digest_dir(tag)
            obs_nd = _make_observer(nd_dir, working_dir=self.work_dir, cooldown_s=0.0)
            obs_nd.emit_session_start()
            obs_nd.emit_session_end(elapsed_s=2100.0)
            if bad_exit is not None:
                with open(os.path.join(nd_dir, "soak-exit.json"), "w", encoding="utf-8") as fh:
                    fh.write(bad_exit)
            if bad_rep is not None:
                with open(os.path.join(nd_dir, "report.json"), "w", encoding="utf-8") as fh:
                    fh.write(bad_rep)
            self.assertEqual(self._run_digest_quiet(nd_dir), 3, tag)
            with open(os.path.join(nd_dir, "shadow-digest.json"), "r", encoding="utf-8") as fh:
                dj_nd = json.load(fh)
            self.assertEqual(dj_nd["verdict"], "WARNINGS", tag)
            if bad_exit is not None:
                self.assertTrue(any("soak-exit.json unreadable" in n for n in dj_nd["notes"]), dj_nd["notes"])
            if bad_rep is not None:
                self.assertTrue(any("report.json unreadable" in n for n in dj_nd["notes"]), dj_nd["notes"])

    def test_r4_low5_hlg_weighted_drops_relaxed_p99_selectobject_hgdi_fallback_map_and_live_pid(self):
        # 1. transfer=hlg -> dynamic_range == "HLG" (paired with HDR10 and DV precedence).
        self.assertEqual(shadow_watch.describe_dynamic_range("hlg", "off"), "HLG")
        self.assertEqual(shadow_watch.describe_dynamic_range("HLG", ""), "HLG")
        self.assertEqual(shadow_watch.describe_dynamic_range("hlg", "tunnel"), "DV (tunnel)")
        hlg_obs = _make_observer(os.path.join(self.tmp, "r4_hlg_obs"), cooldown_s=0.0)
        hlg_incs = hlg_obs.process_log_line(
            1,
            "%s | VPEV1 t=1000.000 kind=source_change w=3840 h=2160 rate_num=50000 rate_den=1000 transfer=hlg dv=off"
            % _wall_str(self.start_local, 1),
        )
        self.assertEqual(len(hlg_incs), 1)
        self.assertEqual(hlg_obs.signal_state["dynamic_range"], "HLG")
        self.assertEqual(hlg_incs[0]["subreason"], "HLG")

        # 2. Single-event weighted bursts (gap=2, count=2) + custom drops_per_h=3 threshold override.
        for sub_tag, line_1, line_2 in (
            (
                "gap",
                "VPEV1 t=100000.000 kind=resync level=minor cause=missed_frames gap=1 seq=1 mode=on",
                "VPEV1 t=100000.000 kind=resync level=minor cause=missed_frames gap=2 seq=1 mode=on",
            ),
            (
                "count",
                "VPEV1 t=100000.000 kind=repeat cause=late count=1",
                "VPEV1 t=100000.000 kind=repeat cause=late count=2",
            ),
        ):
            obs_w1 = _make_observer(os.path.join(self.tmp, "r4_w1_" + sub_tag), cooldown_s=0.0)
            obs_w1.process_log_line(1, "%s | %s" % (_wall_str(self.start_local, 100), line_1))
            self.assertEqual(obs_w1.flush(), [], "%s=1 must stay within default 1/h budget" % sub_tag)

            obs_w2 = _make_observer(os.path.join(self.tmp, "r4_w2_" + sub_tag), cooldown_s=0.0)
            obs_w2.process_log_line(1, "%s | %s" % (_wall_str(self.start_local, 100), line_2))
            w2_incs = obs_w2.flush()
            self.assertEqual(len(w2_incs), 1, "single event with %s=2 must trigger drops_repeats_burst" % sub_tag)
            self.assertEqual(w2_incs[0]["reason"], "drops_repeats_burst")

        th_d3 = dict(report.DEFAULTS)
        th_d3["drops_per_h"] = 3
        obs_d3_under = _make_observer(os.path.join(self.tmp, "r4_d3_under"), thresholds=th_d3, cooldown_s=0.0)
        obs_d3_under.process_log_line(
            1,
            "%s | VPEV1 t=100000.000 kind=resync level=minor cause=missed_frames gap=2 seq=1 mode=on"
            % _wall_str(self.start_local, 100),
        )
        self.assertEqual(obs_d3_under.flush(), [], "2 drops under drops_per_h=3 must trigger 0 incidents")

        obs_d3_over = _make_observer(os.path.join(self.tmp, "r4_d3_over"), thresholds=th_d3, cooldown_s=0.0)
        obs_d3_over.process_log_line(
            1,
            "%s | VPEV1 t=100000.000 kind=resync level=minor cause=missed_frames gap=2 seq=1 mode=on"
            % _wall_str(self.start_local, 100),
        )
        obs_d3_over.process_log_line(
            2,
            "%s | VPEV1 t=105000.000 kind=repeat cause=late count=2" % _wall_str(self.start_local, 105),
        )
        d3_incs = obs_d3_over.flush()
        self.assertEqual(len(d3_incs), 1, "4 drops under drops_per_h=3 must trigger drops_repeats_burst")
        self.assertEqual(d3_incs[0]["reason"], "drops_repeats_burst")

        # 3. Explicit --frame-p99-max-ms 25.0 relaxing 60 fps derived/baseline limits (p99=20.0 ms x 3 windows -> 0,
        # vs no override triggering sustained_p99!).
        p99_relax_log = os.path.join(self.logs_dir, "vp.log")
        with open(p99_relax_log, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join([
                "%s | === VP LOG SESSION START ===" % _wall_str(self.start_local, 0),
                "%s | VPEV1 t=1000.000 kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1000 transfer=bt709"
                % _wall_str(self.start_local, 1),
                "%s | VPEV1 t=60000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=16.900 max_ms=17.500"
                % _wall_str(self.start_local, 60),
                "%s | VPEV1 t=120000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=16.900 max_ms=17.500"
                % _wall_str(self.start_local, 120),
                "%s | VPEV1 t=180000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=16.900 max_ms=17.500"
                % _wall_str(self.start_local, 180),
                "%s | VPEV1 t=240000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=20.000 max_ms=21.000"
                % _wall_str(self.start_local, 240),
                "%s | VPEV1 t=300000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=20.000 max_ms=21.000"
                % _wall_str(self.start_local, 300),
                "%s | VPEV1 t=360000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=20.000 max_ms=21.000"
                % _wall_str(self.start_local, 360),
            ]) + "\n")

        out_p99_default = os.path.join(self.tmp, "r4_p99_default_neg")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_p99_default,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--once",
        ]), 0)
        def_p99_incs = [
            e for e in _read_jsonl_file(os.path.join(out_p99_default, "shadow-events.jsonl")) if e["type"] == "incident"
        ]
        self.assertGreaterEqual(len(def_p99_incs), 1)
        self.assertEqual(def_p99_incs[0]["reason"], "frame_time_spike")
        self.assertEqual(def_p99_incs[0]["subreason"], "sustained_p99")

        out_p99_relaxed = os.path.join(self.tmp, "r4_p99_relaxed_25")
        self.assertEqual(shadow_watch.main([
            "--working-dir", self.work_dir,
            "--out", out_p99_relaxed,
            "--launch-utc", "2026-10-30T12:00:00Z",
            "--no-screenshots",
            "--no-signal-transitions",
            "--frame-p99-max-ms", "25.0",
            "--once",
        ]), 0)
        rel_p99_incs = [
            e for e in _read_jsonl_file(os.path.join(out_p99_relaxed, "shadow-events.jsonl")) if e["type"] == "incident"
        ]
        self.assertEqual(rel_p99_incs, [], "explicit --frame-p99-max-ms 25.0 must relax 60 fps derived/baseline ceiling")

        # Also verify explicit frame_p99_max_ms=40.0 overrides 2x_period severe check (35.0 ms >= 33.333 ms -> 0,
        # while 81.0 ms >= 2 * 40.0 ms -> severe_p99).
        obs_p99_40 = _make_observer(
            os.path.join(self.tmp, "r4_p99_40"),
            capture_signal_transitions=False,
            frame_p99_max_ms=40.0,
            cooldown_s=0.0,
        )
        obs_p99_40.process_log_line(
            1,
            "%s | VPEV1 t=1000.000 kind=source_change w=1920 h=1080 rate_num=60000 rate_den=1000 transfer=bt709"
            % _wall_str(self.start_local, 1),
        )
        self.assertEqual(obs_p99_40.process_log_line(
            2,
            "%s | VPEV1 t=60000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=35.000 max_ms=36.000"
            % _wall_str(self.start_local, 60),
        ), [])
        sev_81 = obs_p99_40.process_log_line(
            3,
            "%s | VPEV1 t=120000.000 kind=frame_stats window_s=60.000 n=3600 p50_ms=16.670 p99_ms=81.000 max_ms=82.000"
            % _wall_str(self.start_local, 120),
        )
        self.assertEqual(len(sev_81), 1)
        self.assertEqual(sev_81[0]["subreason"], "severe_p99")

        # 4a. unavailable:empty_png resets screenshot_method == "none" (never retaining stale method name).
        def zero_byte_shot(_pid, out_path):
            with open(out_path, "wb"):
                pass
            return "ok", "printwindow_full"

        obs_emp_shot = _make_observer(
            os.path.join(self.tmp, "r4_empty_shot"),
            pid=777,
            screenshots_enabled=True,
            capture_fn=zero_byte_shot,
            cooldown_s=0.0,
        )
        m_emp_shot = obs_emp_shot.trigger_incident(reason="gpu_error", event_ts=1.0)
        self.assertEqual(m_emp_shot["screenshot_status"], "unavailable:empty_png")
        self.assertEqual(m_emp_shot["screenshot_method"], "none")
        self.assertIsNone(m_emp_shot["screenshot_file"])

        # 4b. HGDI_ERROR (-1 pointer) from SelectObject returns unavailable:win32_selectobject_failed_...
        real_gdi = shadow_watch._get_win32_gdi()
        hgdi_error_val = ctypes.c_void_p(-1).value
        sel_calls = []

        class HgdiErrUser32:
            def GetWindowDC(self, _hwnd):
                sel_calls.append("GetWindowDC")
                return 101

            def ReleaseDC(self, _hwnd, _hdc):
                sel_calls.append("ReleaseDC")
                return 1

        class HgdiErrGdi32:
            def CreateCompatibleDC(self, _hdc):
                sel_calls.append("CreateCompatibleDC")
                return 202

            def CreateCompatibleBitmap(self, _hdc, _w, _h):
                sel_calls.append("CreateCompatibleBitmap")
                return 303

            def SelectObject(self, _hdc, obj):
                sel_calls.append(("SelectObject", obj))
                return hgdi_error_val

            def DeleteObject(self, obj):
                sel_calls.append(("DeleteObject", obj))
                return 1

            def DeleteDC(self, hdc):
                sel_calls.append(("DeleteDC", hdc))
                return 1

        st_hgdi, m_hgdi = shadow_watch._capture_hwnd_to_png(
            0xBEEF,
            4,
            4,
            os.path.join(self.tmp, "hgdi_err.png"),
            win32={
                "user32": HgdiErrUser32(),
                "gdi32": HgdiErrGdi32(),
                "BITMAPINFOHEADER": real_gdi["BITMAPINFOHEADER"],
                "BITMAPINFO": real_gdi["BITMAPINFO"],
            },
        )
        self.assertTrue(st_hgdi.startswith("unavailable:win32_selectobject_failed_"), st_hgdi)
        self.assertEqual(m_hgdi, "none")
        self.assertEqual([c for c in sel_calls if isinstance(c, tuple) and c[0] == "SelectObject"], [("SelectObject", 303)])
        self.assertIn(("DeleteObject", 303), sel_calls)
        self.assertIn(("DeleteDC", 202), sel_calls)
        self.assertIn("ReleaseDC", sel_calls)

        # 4c. classify_fallback_module maps nvof, detail pulse, 4K route, output scaling, look-ahead, delay budget.
        expected_fb_map = (
            ("nvof sessions", "motion.estimation"),
            ("detail pulse", "motion.estimation"),
            ("4K route", "scaling.rebase"),
            ("output scaling", "scaling.rebase"),
            ("look-ahead", "input.queue_timing"),
            ("delay budget", "input.queue_timing"),
        )
        for fb_id, want_mod in expected_fb_map:
            self.assertEqual(shadow_watch.classify_fallback_module(fb_id), want_mod, fb_id)

        # 4d. Unmocked capture_pid_window_png(os.getpid(), ...) runs cleanly without crashing.
        live_self_png = os.path.join(self.tmp, "r4_live_self_pid.png")
        live_status, live_method = shadow_watch.capture_pid_window_png(os.getpid(), live_self_png)
        self.assertIsInstance(live_status, str)
        self.assertIsInstance(live_method, str)
        if live_status == "ok":
            self.assertIn(live_method, ("printwindow_full", "printwindow", "bitblt"))
            self.assertTrue(os.path.isfile(live_self_png))
            with open(live_self_png, "rb") as fh:
                _decode_png_independently(fh.read())
        else:
            self.assertTrue(live_status.startswith("unavailable:"), live_status)
            self.assertEqual(live_method, "none")
            self.assertFalse(os.path.exists(live_self_png))

        # 4e. run_soak.ps1 rejects NaN / Infinity float arguments with exit code 2 before creating -Out.
        stub_exe = os.path.join(self.tmp, "r4_stub_unlaunched.exe")
        with open(stub_exe, "wb") as fh:
            fh.write(b"MZ\x00\x00")
        runner_ps1 = os.path.join(_HERE, "run_soak.ps1")
        for tag, bad_args in (
            ("hours_nan", ["-Hours", "NaN"]),
            ("hb_inf", ["-Hours", "0.01", "-ShadowObserve", "-HeartbeatMinutes", "Infinity"]),
            ("mb_nan", ["-Hours", "0.01", "-ShadowObserve", "-MaxBundleMb", "NaN"]),
        ):
            bad_out = os.path.join(self.tmp, "r4_ps_nf_" + tag)
            done = subprocess.run(
                [
                    "powershell.exe", "-NoProfile", "-ExecutionPolicy", "RemoteSigned",
                    "-File", runner_ps1,
                    "-Exe", stub_exe,
                    "-WorkingDir", self.work_dir,
                    "-Out", bad_out,
                ] + bad_args,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(done.returncode, 2, "%s: rc=%d out=%s err=%s" % (tag, done.returncode, done.stdout, done.stderr))
            self.assertIn("REFUSED", done.stderr + done.stdout, tag)
            self.assertFalse(os.path.exists(bad_out), tag)

    def test_opus_seal_l1_hung_window_skips_sync_printwindow_and_l3_partial_rmtree_recalculates_bytes(self):
        # Opus L-1: when IsHungAppWindow(hwnd) is True and PW_RENDERFULLCONTENT fails,
        # _capture_hwnd_to_png MUST NOT invoke synchronous PrintWindow(hwnd, dc, 0) and must fall back to BitBlt.
        real_w32 = shadow_watch._get_win32_gdi()
        pw_flags_seen = []

        class HungUser32:
            def GetWindowDC(self, _hwnd):
                return 101

            def ReleaseDC(self, _hwnd, _hdc):
                return 1

            def IsHungAppWindow(self, _hwnd):
                return 1

            def PrintWindow(self, _hwnd, _hdc, flags):
                pw_flags_seen.append(flags)
                return 0

        class OkGdi32:
            def CreateCompatibleDC(self, _hdc):
                return 202

            def CreateCompatibleBitmap(self, _hdc, _w, _h):
                return 303

            def SelectObject(self, _hdc, obj):
                return 404 if obj == 303 else 303

            def BitBlt(self, *_args):
                return 1

            def GetDIBits(self, _hdc, _hbmp, _s, lines, buf, _bmi, _u):
                for idx in range(len(buf)):
                    buf[idx] = 0x40
                return lines

            def DeleteObject(self, _obj):
                return 1

            def DeleteDC(self, _hdc):
                return 1

        w32_hung = {
            "BITMAPINFOHEADER": real_w32["BITMAPINFOHEADER"],
            "BITMAPINFO": real_w32["BITMAPINFO"],
            "user32": HungUser32(),
            "gdi32": OkGdi32(),
        }
        out_hung = os.path.join(self.tmp, "opus_l1_hung.png")
        st_h, m_h = shadow_watch._capture_hwnd_to_png(0xFACE, 2, 2, out_hung, win32=w32_hung)
        self.assertEqual((st_h, m_h), ("ok", "bitblt"))
        self.assertEqual(pw_flags_seen, [0x00000002])  # flags=0 skipped because IsHungAppWindow=True

        # Negative control: responsive window (IsHungAppWindow=False) tries PrintWindow(flags=0).
        pw_flags_ok = []

        class ResponsiveUser32(HungUser32):
            def IsHungAppWindow(self, _hwnd):
                return 0

            def PrintWindow(self, _hwnd, _hdc, flags):
                pw_flags_ok.append(flags)
                return 1 if flags == 0 else 0

        w32_resp = dict(w32_hung, user32=ResponsiveUser32())
        out_resp = os.path.join(self.tmp, "opus_l1_resp.png")
        self.assertEqual(shadow_watch._capture_hwnd_to_png(0xFACE, 2, 2, out_resp, win32=w32_resp), ("ok", "printwindow"))
        self.assertEqual(pw_flags_ok, [0x00000002, 0])

        # Opus L-3: if shutil.rmtree fails midway after deleting part of a victim bundle,
        # _bundles and _total_bundle_bytes must reflect the remaining on-disk size rather than stale bytes.
        out_l3 = os.path.join(self.tmp, "opus_l3_partial_prune")
        os.makedirs(out_l3, exist_ok=True)
        obs = shadow_watch.ShadowObserver(
            working_dir=self.work_dir,
            out_dir=out_l3,
            max_incidents=1,
            max_bundle_mb=10.0,
            screenshots_enabled=False,
        )
        vdir = os.path.join(obs.incidents_dir, "0001_info_test")
        os.makedirs(vdir, exist_ok=True)
        f_del = os.path.join(vdir, "big.bin")
        f_keep = os.path.join(vdir, "keep.bin")
        with open(f_del, "wb") as fh:
            fh.write(b"A" * 4000)
        with open(f_keep, "wb") as fh:
            fh.write(b"B" * 250)
        obs._bundles = [{"name": "0001_info_test", "path": vdir, "severity": "info", "bytes": 4250, "seq": 1}]
        obs._total_bundle_bytes = 4250

        def partial_rmtree(path):
            os.remove(os.path.join(path, "big.bin"))
            raise PermissionError("locked keep.bin")

        with mock.patch("shadow_watch.shutil.rmtree", side_effect=partial_rmtree):
            ok = obs._enforce_caps_for_new_bundle(500, "gpu_error", "critical")
        self.assertFalse(ok)
        self.assertEqual(obs._bundles[0]["bytes"], 250)
        self.assertEqual(obs._total_bundle_bytes, 250)


if __name__ == "__main__":
    unittest.main(verbosity=1)
