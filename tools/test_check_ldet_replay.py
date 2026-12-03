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
        "expected": "U3,U6,U7,U10",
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
                "== compute-once [default-chain] AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 84 (private 0), expected units missing: none",
                "== compute-once real clip: presented yes, 18 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 112 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 112 gpu-private-rules-matched 0",
                "== compute-once AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 112 (private 0), expected units missing: none",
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

    def test_negative_control_partial_skip_fails_without_allow_skip(self):
        # H-01: 1 clean clip + 1 SKIP-NO-FOOTAGE MUST fail unless --allow-skip is explicitly passed.
        stdout = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                "SKIP-NO-FOOTAGE: LDETRealClipReplaySuite:tos_4k_24p_hdr10: clip missing",
            ]
        )
        trx = _make_trx("LDETRealClipReplaySuite", "Passed", stdout)
        rc_default, out_default = self._run_on_content(trx, suffix=".trx")
        self.assertEqual(rc_default, 1, "partial SKIP-NO-FOOTAGE MUST fail without --allow-skip")
        self.assertIn("SKIP-NO-FOOTAGE", out_default)

        rc_allowed, out_allowed = self._run_on_content(
            trx, suffix=".trx", extra_args=["--allow-skip"]
        )
        self.assertEqual(rc_allowed, 0, out_allowed)

    def test_negative_control_omitted_missing_field_and_log_missing_units_fail_rc1(self):
        # H-01: malformed == ldet-replay omitting `missing=` MUST fail closed.
        truncated = (
            "== ldet-replay clip=tos_24p_1080p_sdr source=tos_1920x800_24p dims=1920x1080 "
            "rate=24000/1001 hdr=sdr presented=yes duplicates=0 gpu-unattributed=0 "
            "gpu-passes=120 gaps=0 hidden-copies=0 gpu-hidden-copies=0 gpu-rules-matched=120"
        )
        rc_trunc, out_trunc = self._run_on_content(
            _make_trx("LDETRealClipReplaySuite", "Passed", truncated), suffix=".trx"
        )
        self.assertEqual(rc_trunc, 1, f"omitted missing= MUST fail closed:\n{out_trunc}")

        # H-01: ComputeOnceRealClipAcceptance .log with missing unit OR without expected-units-missing line MUST fail.
        log_missing = "\n".join(
            [
                "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 0",
                "== compute-once [default-chain] AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 84 (private 0), expected units missing: U6",
            ]
        )
        rc_log_missing, _ = self._run_on_content(log_missing, suffix=".log")
        self.assertEqual(rc_log_missing, 1, "compute-once log reporting missing U6 MUST fail")

        log_no_missing_line = (
            "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
            "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
            "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 0"
        )
        rc_log_trunc, _ = self._run_on_content(log_no_missing_line, suffix=".log")
        self.assertEqual(rc_log_trunc, 1, "compute-once log omitting expected-units-missing line MUST fail closed")

    def test_negative_control_trx_empty_outcome_and_zero_results_fail_rc1(self):
        trx_empty_outcome = _make_trx("LDETRealClipReplaySuite", "", _clean_row("tos_24p_1080p_sdr"))
        rc_empty_outcome, out_empty = self._run_on_content(trx_empty_outcome, suffix=".trx")
        self.assertEqual(rc_empty_outcome, 1, f"empty TRX outcome MUST fail closed:\n{out_empty}")

        trx_zero_results = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
            "  <Results/>\n"
            "</TestRun>\n"
        )
        rc_zero, out_zero = self._run_on_content(trx_zero_results, suffix=".trx")
        self.assertEqual(rc_zero, 1, f"TRX with 0 UnitTestResult MUST fail closed:\n{out_zero}")

    def test_skip_no_gpu_marker_requires_explicit_allow_skip(self):
        # TEST-H-04: SKIP-NO-GPU (emitted by RequireHardwareOrSkip) must be recognized identically to SKIP-NO-HARDWARE.
        trx_full_skip = _make_trx(
            "LDETRealClipReplaySuite",
            "Passed",
            "SKIP-NO-GPU: LDETRealClipReplaySuite: no hardware GPU adapter",
        )
        rc_default, out_default = self._run_on_content(trx_full_skip, suffix=".trx")
        self.assertEqual(rc_default, 1, "0-clip SKIP-NO-GPU MUST fail without --allow-skip")
        self.assertIn("SKIP-NO-GPU", out_default)

        rc_allowed, out_allowed = self._run_on_content(
            trx_full_skip, suffix=".trx", extra_args=["--allow-skip", "--expected-clips", "5"]
        )
        self.assertEqual(rc_allowed, 0, out_allowed)

        # Negative control: partial SKIP-NO-GPU alongside 1 clean clip MUST fail without --allow-skip.
        partial_stdout = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                "SKIP-NO-GPU: ComputeOnceRealClipAcceptance: adapter lost",
            ]
        )
        trx_partial = _make_trx("LDETRealClipReplaySuite", "Passed", partial_stdout)
        rc_partial, out_partial = self._run_on_content(trx_partial, suffix=".trx")
        self.assertEqual(rc_partial, 1, "partial SKIP-NO-GPU MUST fail without --allow-skip")
        self.assertIn("SKIP-NO-GPU", out_partial)

    def test_expected_clips_gate_and_empty_expected_units_negative_controls(self):
        # TEST-H-04: --expected-clips 5 fails when only 4 clips ran, passes when all 5 ran.
        four_clips = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                _clean_row("cosmos_24p_1080p_sdr"),
                _clean_row("meridian_60p_1080p_sdr", rate="60000/1001"),
                _clean_row("tos_32pulldown_5994p_sdr", rate="60000/1001"),
            ]
        )
        trx_four = _make_trx("LDETRealClipReplaySuite", "Passed", four_clips)
        rc_short, out_short = self._run_on_content(
            trx_four, suffix=".trx", extra_args=["--expected-clips", "5"]
        )
        self.assertEqual(rc_short, 1, "4 clips MUST fail --expected-clips 5")
        self.assertIn("expected at least 5", out_short)

        five_clips = four_clips + "\n" + _clean_row("tos_4k_24p_hdr10", dims="3840x2160", hdr="pq1000")
        trx_five = _make_trx("LDETRealClipReplaySuite", "Passed", five_clips)
        rc_full, out_full = self._run_on_content(
            trx_five, suffix=".trx", extra_args=["--expected-clips", "5"]
        )
        self.assertEqual(rc_full, 0, out_full)

        # Negative control: expected=none or omitted expected= MUST fail closed (blocks VP_COMPUTE_ONCE_EXPECT=",").
        trx_none_expected = _make_trx(
            "LDETRealClipReplaySuite", "Passed", _clean_row("clip_empty", expected="none")
        )
        rc_none, out_none = self._run_on_content(trx_none_expected, suffix=".trx")
        self.assertEqual(rc_none, 1, f"expected=none MUST fail closed:\n{out_none}")

        omitted_expected = (
            "== ldet-replay clip=tos_24p_1080p_sdr source=tos_1920x800_24p dims=1920x1080 "
            "rate=24000/1001 hdr=sdr presented=yes duplicates=0 gpu-unattributed=0 "
            "gpu-passes=120 gaps=0 hidden-copies=0 gpu-hidden-copies=0 gpu-rules-matched=120 missing=none"
        )
        rc_omit, out_omit = self._run_on_content(
            _make_trx("LDETRealClipReplaySuite", "Passed", omitted_expected), suffix=".trx"
        )
        self.assertEqual(rc_omit, 1, f"omitted expected= MUST fail closed:\n{out_omit}")

    def test_partial_vanish_under_allow_skip_fails_expected_clips(self):
        # SLICE7-M-02: under --allow-skip --expected-clips 5, 1 executed clip + 1 SKIP marker
        # leaves 3 clips unaccounted (accounted 2 < 5) and MUST fail instead of bypassing the gate.
        partial_vanish = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                "SKIP-NO-FOOTAGE: cosmos_24p_1080p_sdr: clip missing",
            ]
        )
        trx_vanish = _make_trx("LDETRealClipReplaySuite", "Passed", partial_vanish)
        rc_vanish, out_vanish = self._run_on_content(
            trx_vanish, suffix=".trx", extra_args=["--allow-skip", "--expected-clips", "5"]
        )
        self.assertEqual(rc_vanish, 1, f"1 clip + 1 skip MUST fail --expected-clips 5:\n{out_vanish}")
        self.assertIn("accounted 2", out_vanish)
        self.assertIn("expected at least 5", out_vanish)

        # Positive control: 4 executed clips + 1 SKIP marker = 5 accounted passes under --allow-skip.
        four_plus_skip = "\n".join(
            [
                _clean_row("tos_24p_1080p_sdr"),
                _clean_row("cosmos_24p_1080p_sdr"),
                _clean_row("meridian_60p_1080p_sdr", rate="60000/1001"),
                _clean_row("tos_32pulldown_5994p_sdr", rate="60000/1001"),
                "SKIP-NO-FOOTAGE: tos_4k_24p_hdr10: clip missing",
            ]
        )
        trx_ok = _make_trx("LDETRealClipReplaySuite", "Passed", four_plus_skip)
        rc_ok, out_ok = self._run_on_content(
            trx_ok, suffix=".trx", extra_args=["--allow-skip", "--expected-clips", "5"]
        )
        self.assertEqual(rc_ok, 0, f"4 clips + 1 skip MUST pass --allow-skip --expected-clips 5:\n{out_ok}")

    def test_negative_control_gpu_private_rules_matched_fails_rc1(self):
        # CC-15: gpu-private-rules-matched > 0 MUST fail closed even when gpu-hidden-copies == 0.
        log_priv = "\n".join(
            [
                "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 1 not-instrumented 1",
                "== compute-once [default-chain] AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 84 (private 1), expected units missing: none",
            ]
        )
        rc_log, out_log = self._run_on_content(log_priv, suffix=".log")
        self.assertEqual(rc_log, 1, f"gpu-private-rules-matched 1 MUST fail:\n{out_log}")
        self.assertIn("gpu-private-rules-matched=1", out_log)

        trx_priv = _make_trx(
            "LDETRealClipReplaySuite",
            "Passed",
            _clean_row("tos_24p_1080p_sdr", **{"gpu-private-rules-matched": 1}),
        )
        rc_row, out_row = self._run_on_content(trx_priv, suffix=".trx")
        self.assertEqual(rc_row, 1, f"ldet-replay gpu-private-rules-matched=1 MUST fail:\n{out_row}")
        self.assertIn("gpu-private-rules-matched=1", out_row)

    def test_negative_control_not_instrumented_above_one_fails_rc1(self):
        # CC-15: not-instrumented == 1 (U14) passes; not-instrumented > 1 MUST fail closed.
        log_ok = "\n".join(
            [
                "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 0 not-instrumented 1",
                "== compute-once [default-chain] AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 84 (private 0), expected units missing: none",
            ]
        )
        rc_ok, out_ok = self._run_on_content(log_ok, suffix=".log")
        self.assertEqual(rc_ok, 0, f"not-instrumented 1 (U14) MUST pass:\n{out_ok}")

        log_bad = "\n".join(
            [
                "== compute-once [default-chain] real clip: presented yes, 12 report rows; "
                "Compute-once summary duplicates 0 gpu-unattributed 0 gpu-passes 84 gaps 0 "
                "hidden-copies 0 gpu-hidden-copies 0 gpu-rules-matched 84 gpu-private-rules-matched 0 not-instrumented 2",
                "== compute-once [default-chain] AFTER: hidden-copies cpu 0 gpu 0, gaps 0, "
                "gpu rules matched 84 (private 0), expected units missing: none",
            ]
        )
        rc_bad, out_bad = self._run_on_content(log_bad, suffix=".log")
        self.assertEqual(rc_bad, 1, f"not-instrumented 2 MUST fail:\n{out_bad}")
        self.assertIn("not-instrumented=2", out_bad)

        trx_bad = _make_trx(
            "LDETRealClipReplaySuite",
            "Passed",
            _clean_row("tos_24p_1080p_sdr", **{"not-instrumented": 2}),
        )
        rc_row, out_row = self._run_on_content(trx_bad, suffix=".trx")
        self.assertEqual(rc_row, 1, f"ldet-replay not-instrumented=2 MUST fail:\n{out_row}")
        self.assertIn("not-instrumented=2", out_row)


if __name__ == "__main__":
    unittest.main(verbosity=2)
