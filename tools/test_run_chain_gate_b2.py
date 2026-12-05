# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""W6 fix B2: the chain gate can fail the HDR PQ leg and the real meter / projector tests, and says so.

S2 / tests-tools M4 (a3334e50d): CalibrationToneCurveReportedWithTheOutput_HdrLeg logged a bare SKIP-PQ-OUTPUT line and passed
in every environment. It now uses HardwarePrerequisites::Kind::PqOutput, armed by VP_TEST_REQUIRE_HARDWARE=1 (which the gate
sets), and the gate lists the failing leg as the known failure S5-HIGH-01 (printed every run, "now PASSES" once fixed).
waiver-full part 02 item 6 (36b519dcf): the meter / projector tests moved to Kind::Meter / Kind::Projector, whose REQUIRE
variables no job set. The gate's -Calibration switch selects them with VP_TEST_REQUIRE_METER=1 / VP_TEST_REQUIRE_PROJECTOR=1
and fails on their skip markers. Static checks (no vstest, no GPU), as test_run_chain_gate_markers.py.
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_run_chain_gate_markers import (
    GATE, HARNESS, PREREQ, ROOT, function_body, gate_classes, read, strip_comments, strip_comments_and_strings,
)

METER_TESTS = (
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationMeterTests.cpp"),
     "RealMeterReadsThroughSpotread", "Meter", "MeterHardware"),
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationPhase2Tests.cpp"),
     "ProjectorRestoreOnTheRealPort", "Projector", "ProjectorHardware"),
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationPhase2Tests.cpp"),
     "RecordRealSpotreadTranscript", "Meter", "MeterHardware"),
)
HDR_LEG = "CalibrationToneCurveReportedWithTheOutput_HdrLeg"


def run_gate_on_trx(trx_xml, *extra_args):
    """Run tools/run_chain_gate.ps1 -EvaluateTrx on a synthetic TRX XML string and return (returncode, stdout, stderr)."""
    with tempfile.NamedTemporaryFile("w", suffix=".trx", encoding="utf-8", delete=False) as tf:
        tf.write(trx_xml)
        trx_path = tf.name
    try:
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-EvaluateTrx", trx_path]
        cmd.extend(extra_args)
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        return p.returncode, p.stdout, p.stderr
    finally:
        try:
            os.remove(trx_path)
        except OSError:
            pass


def make_trx(results_xml):
    return (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
        '  <Results>\n' + results_xml + '\n  </Results>\n</TestRun>\n'
    )


# S07 P8: the HdrLeg pin must see the assertion as CODE. function_body() strips comments but keeps string literals, so the old
# substring pin was met by the text inside any string (or, before comment stripping, a comment). The token is matched on the
# body with comments and strings blanked: an operator expression `toneCurveCount >= 2`, not a word inside text.
TONE_CURVE_PIN = re.compile(r"\btoneCurveCount\s*>=\s*2\b")


def pins_code_token(source, signature, pattern):
    """True when `pattern` matches the code (comments and string literals blanked) of the body after `signature`."""
    return bool(pattern.search(strip_comments_and_strings(function_body(source, signature))))


def case_returns(cpp, function, kind):
    """The env name `function`'s switch returns for Kind::<kind> (fall-through case labels included)."""
    body = function_body(cpp, function)
    m = re.search(r"case\s+Kind::" + kind + r"\s*:(?:\s*case\s+Kind::\w+\s*:)*\s*return\s+(?:EnvIsOne\()?\"([^\"]+)\"", body)
    return m.group(1) if m else None


class HdrLegIsKnownRed(unittest.TestCase):
    def test_pq_output_kind_is_armed_by_the_hardware_gate(self):
        cpp = read(PREREQ)
        self.assertEqual(case_returns(cpp, "bool Required(Kind kind)", "PqOutput"), "VP_TEST_REQUIRE_HARDWARE")
        self.assertEqual(case_returns(cpp, "const char* KindEnvName(Kind kind)", "PqOutput"), "VP_TEST_REQUIRE_HARDWARE")
        self.assertEqual(case_returns(cpp, "const char* KindMarker(Kind kind)", "PqOutput"), "SKIP-NO-PQ-OUTPUT")

    def test_hdr_leg_uses_the_prerequisite_and_no_bare_skip(self):
        body = function_body(read(HARNESS), "TEST_METHOD(" + HDR_LEG + ")")
        self.assertTrue(body, "HdrLeg test not found")
        self.assertRegex(body, r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::PqOutput")
        self.assertNotIn("SKIP-PQ-OUTPUT", body, "a bare SKIP-PQ-OUTPUT log line passes the gate")
        # The leg's assertions after the prerequisite are still reached on a PQ output (code, not comment or string text).
        self.assertTrue(pins_code_token(read(HARNESS), "TEST_METHOD(" + HDR_LEG + ")", TONE_CURVE_PIN),
                        "the HdrLeg no longer asserts toneCurveCount >= 2 in code")

    def test_gate_lists_the_leg_as_known_red_and_fails_a_stray_marker(self):
        gate = read(GATE)
        m = re.search(r"\$knownFailures\s*=\s*\[ordered\]@\{(.*?)\n\}", gate, re.S)
        self.assertTrue(m, "$knownFailures not found")
        entry = re.search(r'"' + HDR_LEG + r'"\s*=\s*"([^"]+)"', m.group(1))
        self.assertTrue(entry, "the HdrLeg is not on the known-failure list")
        self.assertIn("S5-HIGH-01", entry.group(1))
        self.assertIn("KNOWN FAILURE", gate)
        self.assertIn("known failure now PASSES", gate)
        classes = gate_classes(["SKIP-NO-PQ-OUTPUT", "SKIP-PQ-OUTPUT"])
        self.assertEqual(classes["SKIP-NO-PQ-OUTPUT"], ["gpu"])
        self.assertNotIn("not_run", classes["SKIP-PQ-OUTPUT"],
                         "the stale SKIP-PQ-OUTPUT pattern would list a bare skip as not run")


class ToneCurvePinNeedsCode(unittest.TestCase):
    """S07 P8 negative controls for the HdrLeg pin: the token only in a comment or only in a string literal does not satisfy
    it; the same token as an expression does."""

    SIG = "TEST_METHOD(Leg)"

    def body(self, inner):
        return "TEST_CLASS(T)\n{\n\t" + self.SIG + "\n\t{\n" + inner + "\t}\n};\n"

    def test_the_token_only_in_a_comment_fails_the_pin(self):
        for inner in ("\t\t// Assert::IsTrue(info.toneCurveCount >= 2);\n",
                      "\t\t/* toneCurveCount >= 2 */ Assert::IsTrue(ok);\n"):
            with self.subTest(inner=inner):
                self.assertFalse(pins_code_token(self.body(inner), self.SIG, TONE_CURVE_PIN))

    def test_the_token_only_in_a_string_fails_the_pin(self):
        # Base's pin (assertIn on the comment-stripped body) accepted this one.
        inner = '\t\tLogger::WriteMessage("expects toneCurveCount >= 2 on PQ");\n'
        self.assertIn("toneCurveCount >= 2", function_body(self.body(inner), self.SIG))
        self.assertFalse(pins_code_token(self.body(inner), self.SIG, TONE_CURVE_PIN))

    def test_negative_control_the_token_in_code_satisfies_the_pin(self):
        inner = "\t\tAssert::IsTrue(info.toneCurveCount >= 2 && info.toneCurveCount <= Max);\n"
        self.assertTrue(pins_code_token(self.body(inner), self.SIG, TONE_CURVE_PIN))


class CalibrationJob(unittest.TestCase):
    def test_meter_and_projector_tests_use_their_kinds_and_categories(self):
        for path, test, kind, category in METER_TESTS:
            with self.subTest(test=test, kind=kind, category=category):
                src = read(path)
                body = function_body(src, "TEST_METHOD(" + test + ")")
                self.assertRegex(body, r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::" + kind + r"\b", test)
                clean = strip_comments(src)
                attr_rx = (
                    r"BEGIN_TEST_METHOD_ATTRIBUTE\(\s*" + re.escape(test) + r"\s*\)"
                    r"([\s\S]*?)"
                    r"END_TEST_METHOD_ATTRIBUTE\(\s*\)"
                )
                m = re.search(attr_rx, clean)
                self.assertIsNotNone(m, "%s missing BEGIN_TEST_METHOD_ATTRIBUTE block" % test)
                self.assertRegex(
                    m.group(1),
                    r'TEST_METHOD_ATTRIBUTE\(\s*L"Category"\s*,\s*L"' + re.escape(category) + r'"\s*\)',
                    "%s missing Category=%s attribute" % (test, category),
                )

    def test_calibration_switch_selects_requires_and_fails_on_skips(self):
        gate = read(GATE)
        self.assertRegex(gate, r"\[switch\]\$Calibration\b")
        self.assertRegex(gate, r"if \(\$Calibration\) \{ \$clauses \+= Get-VpTestFilter -Kind gpu -Categories MeterHardware, ProjectorHardware \}")
        self.assertRegex(gate, r'if \(\$Calibration\) \{ \$env:VP_TEST_REQUIRE_METER = "1"; \$env:VP_TEST_REQUIRE_PROJECTOR = "1" \}')
        saved = re.search(r'foreach \(\$k in (.*?)\) \{\s*\$saved\[\$k\]', gate, re.S)
        self.assertTrue(saved)
        for var in ("VP_TEST_REQUIRE_METER", "VP_TEST_REQUIRE_PROJECTOR"):
            self.assertIn('"' + var + '"', saved.group(1), var + " is saved and restored")
        self.assertRegex(gate, r'if \(\$Calibration\) \{ \$noDedicated \+= @\(\$markers \| Where-Object \{ \$_ -like "SKIP-NO-METER \*" -or \$_ -like "SKIP-NO-PROJECTOR \*" \}\) \}')
        # $noDedicated fails the gate.
        self.assertRegex(gate, r"\$noDedicated\.Count -gt 0[^\n]*Chain gate: FAILED")

    def test_the_kinds_are_armed_by_those_variables(self):
        cpp = read(PREREQ)
        self.assertEqual(case_returns(cpp, "bool Required(Kind kind)", "Meter"), "VP_TEST_REQUIRE_METER")
        self.assertEqual(case_returns(cpp, "bool Required(Kind kind)", "Projector"), "VP_TEST_REQUIRE_PROJECTOR")


class TrxClassifierExecution(unittest.TestCase):
    """Real PowerShell execution of run_chain_gate.ps1's TRX outcome/marker classifier on synthetic TRX files."""

    def test_known_red_hdr_leg_errorinfo_is_known_and_passes(self):
        trx = make_trx(
            '    <UnitTestResult testName="RealGpuPassingTest" outcome="Passed">\n'
            '      <Output><StdOut>ok</StdOut></Output>\n'
            '    </UnitTestResult>\n'
            '    <UnitTestResult testName="' + HDR_LEG + '" outcome="Failed">\n'
            '      <Output><ErrorInfo><Message>Assert failed. SKIP-NO-PQ-OUTPUT ' + HDR_LEG
            + ': SDR output (VP_TEST_REQUIRE_HARDWARE=1 or VP_TEST_REQUIRE_ALL=1: a missing precondition fails)'
            '</Message></ErrorInfo></Output>\n'
            '    </UnitTestResult>'
        )
        rc, out, err = run_gate_on_trx(trx)
        self.assertEqual(rc, 0, "stdout:\n%s\nstderr:\n%s" % (out, err))
        self.assertIn("KNOWN FAILURE (Failed): " + HDR_LEG, out)
        self.assertIn("0 new failure(s), 1 known failure(s)", out)
        self.assertNotIn("GPU evidence missing", out)
        self.assertIn("Chain gate: PASSED", out)

    def test_passed_test_logging_skip_no_pq_output_fails_gate(self):
        for tag in ("StdOut", "DebugTrace"):
            with self.subTest(stream=tag):
                trx = make_trx(
                    '    <UnitTestResult testName="' + HDR_LEG + '" outcome="Passed">\n'
                    '      <Output><' + tag + '>SKIP-NO-PQ-OUTPUT ' + HDR_LEG + ': SDR output</' + tag + '></Output>\n'
                    '    </UnitTestResult>'
                )
                rc, out, err = run_gate_on_trx(trx)
                self.assertEqual(rc, 1, "stdout:\n%s\nstderr:\n%s" % (out, err))
                self.assertIn("GPU evidence missing (skipped, fails the gate): SKIP-NO-PQ-OUTPUT " + HDR_LEG, out)
                self.assertIn("Chain gate: FAILED", out)

    def test_passed_test_logging_readback_or_no_before_fails_gate(self):
        for marker in ("SKIP-READBACK OccludedTest", "SKIP-NO-BEFORE TimingTest"):
            with self.subTest(marker=marker):
                trx = make_trx(
                    '    <UnitTestResult testName="SomeGpuTest" outcome="Passed">\n'
                    '      <Output><StdOut>' + marker + ': reason</StdOut></Output>\n'
                    '    </UnitTestResult>'
                )
                rc, out, err = run_gate_on_trx(trx)
                self.assertEqual(rc, 1, "stdout:\n%s\nstderr:\n%s" % (out, err))
                self.assertIn("GPU evidence missing (skipped, fails the gate): " + marker, out)
                self.assertIn("Chain gate: FAILED", out)

    def test_fork_only_pl0004_matches_not_run_and_unclassified_fails_closed(self):
        trx_ok = make_trx(
            '    <UnitTestResult testName="ForkOnlyTest" outcome="Passed">\n'
            '      <Output><StdOut>SKIP-FORK-ONLY-PL0004 ForkOnlyTest: beta host only</StdOut></Output>\n'
            '    </UnitTestResult>'
        )
        rc, out, err = run_gate_on_trx(trx_ok)
        self.assertEqual(rc, 0, "stdout:\n%s\nstderr:\n%s" % (out, err))
        self.assertIn("marker: SKIP-FORK-ONLY-PL0004 ForkOnlyTest", out)
        self.assertIn("evidence not run", out)
        self.assertNotIn("unclassified", out)
        self.assertIn("Chain gate: PASSED", out)

        trx_bad = make_trx(
            '    <UnitTestResult testName="BogusSkipTest" outcome="Passed">\n'
            '      <Output><StdOut>SKIP-INVENTED-99 BogusSkipTest: unknown skip</StdOut></Output>\n'
            '    </UnitTestResult>'
        )
        rc2, out2, err2 = run_gate_on_trx(trx_bad)
        self.assertEqual(rc2, 1, "stdout:\n%s\nstderr:\n%s" % (out2, err2))
        self.assertIn("unclassified skip marker (fails the gate): SKIP-INVENTED-99 BogusSkipTest", out2)
        self.assertIn("Chain gate: FAILED", out2)


if __name__ == "__main__":
    unittest.main()
