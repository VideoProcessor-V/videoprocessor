#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests (including mandatory negative controls) for tools/check_ldet_replay.py."""

import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from xml.sax.saxutils import escape

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check_ldet_replay as checker  # noqa: E402


def _make_trx(test_name, outcome, stdout_text, error_msg=""):
    err_xml = (
        f"<ErrorInfo><Message>{escape(error_msg)}</Message></ErrorInfo>"
        if error_msg
        else ""
    )
    return (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
        "  <Results>\n"
        f'    <UnitTestResult testName="{escape(test_name)}" outcome="{escape(outcome)}">\n'
        "      <Output>\n"
        f"        <StdOut>{escape(stdout_text)}</StdOut>\n"
        f"        {err_xml}\n"
        "      </Output>\n"
        "    </UnitTestResult>\n"
        "  </Results>\n"
        "</TestRun>\n"
    )


def _clean_row(clip, dims="1920x1080", rate="24000/1001", hdr="sdr", **overrides):
    vals = {
        "clip": clip,
        "source": clip,
        "dims": dims,
        "rate": rate,
        "hdr": hdr,
        "presented": "yes",
        "duplicates": "0",
        "gpu-unattributed": "0",
        "gpu-passes": "120",
        "gaps": "0",
        "hidden-copies": "0",
        "gpu-hidden-copies": "0",
        "gpu-rules-matched": "120",
        "missing": "none",
    }
    vals.update({k: str(v) for k, v in overrides.items()})
    return "== ldet-replay " + " ".join(f"{k}={v}" for k, v in vals.items())


class CheckLdetReplayTests(unittest.TestCase):
    def _run_on_content(self, content, suffix=".trx", extra_args=None):
        extra_args = extra_args or []
        with tempfile.NamedTemporaryFile(
            mode="w", suffix=suffix, delete=False, encoding="utf-8"
        ) as f:
            f.write(content)
            path = f.name
        try:
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = checker.main([path] + extra_args)
            return rc, buf.getvalue()
        finally:
            os.remove(path)

    def test_clean_multiclip_trx_passes_and_emits_markdown_table(self):
        stdout = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                _clean_row("cosmos_24p_1080p_sdr"),
                _clean_row("meridian_60p_1080p_sdr", rate="60000/1001"),
                _clean_row("tos_32pulldown_5994p_sdr", rate="60000/1001"),
                _clean_row("tos_4k_24p_hdr10", dims="3840x2160", hdr="pq1000"),
            ]
        )
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc, out = self._run_on_content(trx, suffix=".trx", extra_args=["--markdown"])
        self.assertEqual(rc, 0, out)
        self.assertIn("| `tos_24p_1080p_sdr` |", out)
        self.assertIn("| `tos_4k_24p_hdr10` | 3840x2160 | 24000/1001 | pq1000 |", out)
        self.assertEqual(out.count("| PASS |"), 5)

    def test_clean_compute_once_acceptance_log_passes(self):
        log = "\n".join(
            [
                "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 0",
                "== compute-once real clip: presented yes, 18 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 112 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 112 gpu-private-rules-matched 0",
            ]
        )
        rc, out = self._run_on_content(log, suffix=".log", extra_args=["--json"])
        self.assertEqual(rc, 0, out)
        data = json.loads(out)
        self.assertTrue(data["ok"])
        self.assertEqual(len(data["clips"]), 2)

    def test_negative_control_duplicate_compute_fails_rc1(self):
        stdout = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                _clean_row("meridian_60p_1080p_sdr", **{"duplicates": 1}),
            ]
        )
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc, out = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc, 1, "duplicate compute MUST fail with rc 1")
        self.assertIn("meridian_60p_1080p_sdr", out)
        self.assertIn("duplicates=1", out)

    def test_negative_control_raw_duplicate_line_fails_even_if_summary_zero(self):
        stdout = "\n".join(
            [
                "   [tos_24p_1080p_sdr] Compute-once DUPLICATE unit U3 variant 1920x1080 seq 12 count 2",
                _clean_row("tos_24p_1080p_sdr"),
            ]
        )
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc, out = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc, 1, "raw DUPLICATE line MUST fail with rc 1")
        self.assertIn("raw duplicate violation", out)

    def test_negative_control_gpu_unattributed_fails_rc1(self):
        stdout = _clean_row("tos_4k_24p_hdr10", dims="3840x2160", hdr="pq1000", **{"gpu-unattributed": 1})
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc, out = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc, 1, "unattributed GPU pass MUST fail with rc 1")
        self.assertIn("gpu-unattributed=1", out)

    def test_negative_control_raw_gpu_unattributed_line_fails_even_if_summary_zero(self):
        stdout = "\n".join(
            [
                "   [tos_4k_24p_hdr10] Compute-once gpu UNATTRIBUTED step=rogue_pass time_ms=0.4",
                _clean_row("tos_4k_24p_hdr10", dims="3840x2160", hdr="pq1000"),
            ]
        )
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc, out = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc, 1, "raw gpu UNATTRIBUTED line MUST fail with rc 1")
        self.assertIn("raw gpu-unattributed violation", out)

    def test_negative_control_hidden_copies_gaps_missing_and_zero_passes_fail_rc1(self):
        bad_cases = [
            {"hidden-copies": 1},
            {"gpu-hidden-copies": 1},
            {"gaps": 1},
            {"gpu-passes": 0},
            {"gpu-rules-matched": 0},
            {"presented": "NO"},
            {"missing": "U6"},
        ]
        for bad in bad_cases:
            with self.subTest(bad=bad):
                trx = _make_trx("LDETRealClipReplaySuite", "Passed", _clean_row("clip_x", **bad))
                rc, out = self._run_on_content(trx, suffix=".trx")
                self.assertEqual(rc, 1, f"expected rc 1 for {bad}, got output:\n{out}")

    def test_negative_control_trx_failed_outcome_fails_rc1(self):
        trx = _make_trx(
            "LDETRealClipReplaySuite",
            "Failed",
            _clean_row("tos_24p_1080p_sdr"),
            error_msg="Assert failed: duplicates > 0",
        )
        rc, out = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc, 1, "Failed TRX outcome MUST fail with rc 1")
        self.assertIn("outcome=Failed", out)

    def test_named_skip_marker_requires_explicit_allow_skip(self):
        trx_skip = _make_trx(
            "LDETRealClipReplaySuite",
            "Passed",
            "SKIP-NO-FOOTAGE: LDETRealClipReplaySuite: no clip manifest",
        )
        rc_default, out_default = self._run_on_content(trx_skip, suffix=".trx")
        self.assertEqual(rc_default, 1, "0 executed clips MUST fail without --allow-skip")
        self.assertIn("SKIP-NO-FOOTAGE", out_default)

        rc_allowed, out_allowed = self._run_on_content(
            trx_skip, suffix=".trx", extra_args=["--allow-skip"]
        )
        self.assertEqual(rc_allowed, 0, out_allowed)

        # Even with --allow-skip, 0 clips AND 0 named skip markers MUST still fail (no silent pass!).
        trx_empty = _make_trx("LDETRealClipReplaySuite", "Passed", "nothing happened")
        rc_empty, _ = self._run_on_content(
            trx_empty, suffix=".trx", extra_args=["--allow-skip"]
        )
        self.assertEqual(rc_empty, 1, "0 clips with no named SKIP marker MUST fail even with --allow-skip")


if __name__ == "__main__":
    unittest.main(verbosity=2)
