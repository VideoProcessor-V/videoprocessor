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
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_run_chain_gate_markers import GATE, HARNESS, PREREQ, ROOT, function_body, gate_list, matches, read

METER_TESTS = (
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationMeterTests.cpp"),
     "RealMeterReadsThroughSpotread", "Meter"),
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationPhase2Tests.cpp"),
     "ProjectorRestoreOnTheRealPort", "Projector"),
    (os.path.join(ROOT, "src", "VP-V", "modules", "output", "calibration_lut", "tests", "CalibrationPhase2Tests.cpp"),
     "RecordRealSpotreadTranscript", "Meter"),
)
HDR_LEG = "CalibrationToneCurveReportedWithTheOutput_HdrLeg"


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
        # The leg's assertions after the prerequisite are still reached on a PQ output.
        self.assertIn("toneCurveCount >= 2", body)

    def test_gate_lists_the_leg_as_known_red_and_fails_a_stray_marker(self):
        gate = read(GATE)
        m = re.search(r"\$knownFailures\s*=\s*\[ordered\]@\{(.*?)\n\}", gate, re.S)
        self.assertTrue(m, "$knownFailures not found")
        entry = re.search(r'"' + HDR_LEG + r'"\s*=\s*"([^"]+)"', m.group(1))
        self.assertTrue(entry, "the HdrLeg is not on the known-failure list")
        self.assertIn("S5-HIGH-01", entry.group(1))
        self.assertIn("KNOWN FAILURE", gate)
        self.assertIn("known failure now PASSES", gate)
        self.assertTrue(matches("SKIP-NO-PQ-OUTPUT", gate_list(gate, "gpuEvidence")))
        self.assertFalse(matches("SKIP-PQ-OUTPUT", gate_list(gate, "notRunKinds")),
                         "the stale SKIP-PQ-OUTPUT pattern would list a bare skip as not run")


class CalibrationJob(unittest.TestCase):
    def test_meter_and_projector_tests_use_their_kinds(self):
        for path, test, kind in METER_TESTS:
            body = function_body(read(path), "TEST_METHOD(" + test + ")")
            self.assertRegex(body, r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::" + kind + r"\b", test)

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


if __name__ == "__main__":
    unittest.main()
