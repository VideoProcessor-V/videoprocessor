#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests (including mandatory negative controls) for tools/check_ldet_replay.py."""

import io
import json
import os
import re
import shutil
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from xml.sax.saxutils import escape

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check_ldet_replay as checker  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPORT_H = os.path.join("src", "VP-V", "modules", "control", "diagnostics", "ComputeOnceReport.h")
# P-TOOLS Item 3: an excerpt cut verbatim from a REAL ComputeOnceRealClipAcceptance run (source TRX path and date in its
# header comment). Every not-instrumented value below is read from it, never typed here.
REAL_LOG = os.path.join(REPO, "src", "VP-V", "modules", "control", "diagnostics", "tests", "fixtures",
                        "compute_once_shipping_default_2026-11-29.txt")
NOT_INSTRUMENTED_LINE_RE = re.compile(r"Compute-once not-instrumented (U\d+) ([A-Za-z0-9_]+):")


def _real_log_lines():
    with open(REAL_LOG, encoding="utf-8") as fh:
        return fh.read().split("\n")


def _real_facts():
    """Values of the real excerpt: the logged not-instrumented units and the leg's summary fields."""
    lines = _real_log_lines()
    units = [m.group(1) for m in (NOT_INSTRUMENTED_LINE_RE.search(l) for l in lines) if m]
    leg = [l for l in lines if "== compute-once [shipping-default] real clip:" in l]
    if len(leg) != 1:
        raise AssertionError("real excerpt: want one [shipping-default] leg line, have %d" % len(leg))
    summary = dict((k, int(v)) for k, v in re.findall(r"\b([a-z][a-z0-9-]*) (-?\d+)\b", leg[0].split("Compute-once summary", 1)[1]))
    expected = [l for l in lines if "== compute-once [shipping-default] expected units:" in l][0]
    return {"units": units, "summary": summary, "expected": expected.split("expected units:", 1)[1].split()[0]}


REAL = _real_facts()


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
        # P-TOOLS Item 3: the fields the replay row carries since the fix, at the real run's values.
        "gpu-private-rules-matched": REAL["summary"]["gpu-private-rules-matched"],
        "not-instrumented": REAL["summary"]["not-instrumented"],
        "not-instrumented-units": ",".join(REAL["units"]),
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
                rc = checker.main([path, "--root", REPO] + extra_args)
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
        # P-TOOLS Item 3: the real [shipping-default] leg (7 logged not-instrumented units, summary 7) passes.
        rc, out = self._run_on_content("\n".join(_real_log_lines()), suffix=".log", extra_args=["--json"])
        self.assertEqual(rc, 0, out)
        data = json.loads(out)
        self.assertTrue(data["ok"])
        self.assertEqual([c["clip"] for c in data["clips"]], ["compute-once:shipping-default"])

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

    def test_count_bar_constant_is_gone(self):
        # The bar of 1 contradicted ComputeOnceReport::NotInstrumented() (7 units): the declared list replaces it.
        self.assertFalse(hasattr(checker, "MAX_ALLOWED_NOT_INSTRUMENTED"))


class NotInstrumentedContractTests(unittest.TestCase):
    """P-TOOLS Item 3 red contract, on the real excerpt (REAL_LOG) and replay rows built from its values.
    Mutation proof: at c9a7edae8 a missing gpu-private-rules-matched / not-instrumented field defaults to 0 (fail open),
    so the missing-field cases are rc 0 there and these tests fail; the 7-unit real log is rc 1 there (bar 1)."""

    def _run(self, text, suffix=".log", root=REPO, extra=()):
        work = tempfile.mkdtemp()
        try:
            path = os.path.join(work, "input" + suffix)
            with open(path, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = checker.main([path, "--root", root] + list(extra))
            return rc, buf.getvalue()
        finally:
            shutil.rmtree(work, ignore_errors=True)

    @staticmethod
    def _leg_index(lines):
        return [i for i, l in enumerate(lines) if "== compute-once [shipping-default] real clip:" in l][0]

    @staticmethod
    def _with_count(lines, count):
        out = list(lines)
        i = NotInstrumentedContractTests._leg_index(out)
        key = " not-instrumented %d" % REAL["summary"]["not-instrumented"]
        if out[i].count(key) != 1:
            raise AssertionError("real leg line lacks %r" % key)
        out[i] = out[i].replace(key, " not-instrumented %d" % count)
        return out

    def _replay(self, drop=(), **overrides):
        fields = {
            "clip": "tos_24p_1080p_sdr", "source": "tos_1920x800_24p", "dims": "1920x1080", "rate": "24000/1001",
            "hdr": "sdr", "presented": "yes",
        }
        for key in ("duplicates", "gpu-unattributed", "gpu-passes", "gaps", "hidden-copies", "gpu-hidden-copies",
                    "gpu-rules-matched", "gpu-private-rules-matched", "not-instrumented"):
            fields[key] = str(REAL["summary"][key])
        fields["not-instrumented-units"] = ",".join(REAL["units"])
        fields["expected"] = REAL["expected"]
        fields["missing"] = "none"
        fields.update({k: str(v) for k, v in overrides.items()})
        for key in drop:
            del fields[key]
        row = "== ldet-replay " + " ".join("%s=%s" % kv for kv in fields.items())
        return _make_trx("LDETRealClipReplaySuite", "Passed", row)

    def test_the_excerpt_is_the_real_seven_unit_leg(self):
        self.assertEqual(len(REAL["units"]), 7, REAL["units"])
        self.assertEqual(REAL["summary"]["not-instrumented"], len(REAL["units"]))
        self.assertEqual(REAL["summary"]["gpu-private-rules-matched"], 0)

    def test_real_seven_unit_log_passes(self):
        rc, out = self._run("\n".join(_real_log_lines()))
        self.assertEqual(rc, 0, out)

    def test_a_declared_unit_absent_from_the_log_fails(self):
        dropped = REAL["units"][len(REAL["units"]) // 2]
        lines = [l for l in _real_log_lines() if not re.search(r"Compute-once not-instrumented %s " % dropped, l)]
        lines = self._with_count(lines, len(REAL["units"]) - 1)
        rc, out = self._run("\n".join(lines))
        self.assertEqual(rc, 1, out)
        self.assertIn(dropped, out)

    def test_an_undeclared_logged_unit_fails(self):
        lines = _real_log_lines()
        i = self._leg_index(lines)
        bogus = "   Compute-once not-instrumented U99 red_fixture_unit: injected by the test (trigger: none)"
        lines = lines[:i] + [bogus, ""] + lines[i:]
        lines = self._with_count(lines, len(REAL["units"]) + 1)
        rc, out = self._run("\n".join(lines))
        self.assertEqual(rc, 1, out)
        self.assertIn("U99", out)

    def test_summary_count_that_differs_from_the_logged_lines_fails(self):
        lines = self._with_count(_real_log_lines(), len(REAL["units"]) - 1)
        rc, out = self._run("\n".join(lines))
        self.assertEqual(rc, 1, out)
        self.assertIn("not-instrumented", out)

    def test_missing_summary_fields_on_a_compute_once_leg_fail(self):
        for key in ("gpu-private-rules-matched", "not-instrumented"):
            with self.subTest(field=key):
                lines = _real_log_lines()
                i = self._leg_index(lines)
                token = " %s %d" % (key, REAL["summary"][key])
                self.assertEqual(lines[i].count(token), 1, token)
                lines[i] = lines[i].replace(token, "")
                rc, out = self._run("\n".join(lines))
                self.assertEqual(rc, 1, out)
                self.assertIn(key, out)

    def test_gpu_private_rules_matched_one_on_a_leg_fails(self):
        lines = _real_log_lines()
        i = self._leg_index(lines)
        lines[i] = lines[i].replace(" gpu-private-rules-matched 0", " gpu-private-rules-matched 1")
        rc, out = self._run("\n".join(lines))
        self.assertEqual(rc, 1, out)
        self.assertIn("gpu-private-rules-matched", out)

    def test_replay_row_with_the_real_values_passes(self):
        rc, out = self._run(self._replay(), suffix=".trx")
        self.assertEqual(rc, 0, out)

    def test_replay_row_missing_a_field_fails(self):
        for key in ("gpu-private-rules-matched", "not-instrumented", "not-instrumented-units"):
            with self.subTest(field=key):
                rc, out = self._run(self._replay(drop=(key,)), suffix=".trx")
                self.assertEqual(rc, 1, out)
                self.assertIn(key, out)

    def test_replay_row_gpu_private_rules_matched_one_fails(self):
        rc, out = self._run(self._replay(**{"gpu-private-rules-matched": 1}), suffix=".trx")
        self.assertEqual(rc, 1, out)
        self.assertIn("gpu-private-rules-matched", out)

    def test_replay_row_unit_names_are_compared_with_the_declared_list(self):
        dropped = REAL["units"][0]
        fewer = [u for u in REAL["units"] if u != dropped]
        rc, out = self._run(self._replay(**{"not-instrumented-units": ",".join(fewer), "not-instrumented": len(fewer)}),
                            suffix=".trx")
        self.assertEqual(rc, 1, out)
        self.assertIn(dropped, out)
        more = REAL["units"] + ["U99"]
        rc, out = self._run(self._replay(**{"not-instrumented-units": ",".join(more), "not-instrumented": len(more)}),
                            suffix=".trx")
        self.assertEqual(rc, 1, out)
        self.assertIn("U99", out)
        rc, out = self._run(self._replay(**{"not-instrumented": len(REAL["units"]) - 1}), suffix=".trx")
        self.assertEqual(rc, 1, out)

    def _root_with_report(self, text):
        root = tempfile.mkdtemp()
        if text is not None:
            path = os.path.join(root, REPORT_H)
            os.makedirs(os.path.dirname(path))
            with open(path, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)
        return root

    def test_the_declared_list_is_read_from_the_root(self):
        with open(os.path.join(REPO, REPORT_H), encoding="utf-8") as fh:
            header = fh.read()
        # Undeclare one logged unit whose { "Unn", "name", ... } row is a single line, in a copy of the real header.
        rows = {}
        for unit in REAL["units"]:
            rows[unit] = [l for l in header.split("\n") if re.match(r'\s*\{ "%s", "' % unit, l)]
            self.assertEqual(len(rows[unit]), 1, "the real header declares %s once" % unit)
        single = [u for u in REAL["units"] if rows[u][0].rstrip().endswith("},")]
        self.assertTrue(single, "no single-line NotInstrumented() row")
        gone = single[-1]
        root = self._root_with_report(header.replace(rows[gone][0] + "\n", ""))
        try:
            rc, out = self._run("\n".join(_real_log_lines()), root=root)
            self.assertEqual(rc, 1, out)
            self.assertIn(gone, out)
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_an_unparsable_or_missing_declared_list_is_rc2(self):
        for text in ("// ComputeOnceReport.h without a NotInstrumented() list\n", None):
            with self.subTest(header="garbage" if text else "missing"):
                root = self._root_with_report(text)
                try:
                    rc, out = self._run("\n".join(_real_log_lines()), root=root)
                    self.assertEqual(rc, 2, out)
                finally:
                    shutil.rmtree(root, ignore_errors=True)

if __name__ == "__main__":
    unittest.main(verbosity=2)
