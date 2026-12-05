# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P-LOST A15: the expected-red lane verdict (tools/expected_red_verdict.py) and the CPU summary lines.

The lane passes only when every manifest test ran and failed by assertion: a pass means Bill fixed the file
upstream (move the test to Cpu); a missing, not-executed or crashed test fails the lane. Synthetic TRX only.
"""
import json
import os
import subprocess
import sys
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
_root = os.path.dirname(_dir)

NAMES = sorted([
    "CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy",
    "CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking",
    "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts",
    "DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation",
    "DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges",
    "DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate",
    "BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard",
    "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision",
    "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction",
])
LANE_LINE = "Expected-red lane (upstream PR pending): %d tests, not run here; run tools/run_expected_red.ps1"
PARKED_HEADER = "ParkedCode (code not in the shipping build): %d tests"
ASSERT_MESSAGE = "Assert failed. Expected:&lt;1&gt; Actual:&lt;0&gt;"
NS = "http://microsoft.com/schemas/VisualStudio/TeamTest/2010"


def trx(rows):
    """rows: list of (Class::Method, outcome, error message or '')."""
    defs, res = [], []
    for i, (name, outcome, message) in enumerate(rows):
        tid = "00000000-0000-0000-0000-%012d" % i
        cls, meth = name.split("::")
        defs.append('<UnitTest name="%s" id="%s"><TestMethod className="VideoProcessorTest.%s" name="VideoProcessorTest::%s::%s" />'
                    '</UnitTest>' % (meth, tid, cls, cls, meth))
        body = "<Output><ErrorInfo><Message>%s</Message></ErrorInfo></Output>" % message if message else ""
        res.append('<UnitTestResult testId="%s" testName="%s" outcome="%s">%s</UnitTestResult>' % (tid, meth, outcome, body))
    failed = sum(1 for r in rows if r[1] == "Failed")
    passed = sum(1 for r in rows if r[1] == "Passed")
    summary = ('<ResultSummary outcome="Failed"><Counters total="%d" executed="%d" passed="%d" failed="%d" /></ResultSummary>'
               % (len(rows), len(rows), passed, failed))
    return ('<?xml version="1.0" encoding="utf-8"?>\n<TestRun xmlns="%s"><Results>%s</Results>'
            '<TestDefinitions>%s</TestDefinitions>%s</TestRun>' % (NS, "".join(res), "".join(defs), summary))


def manifest(names):
    return {"entries": [{"kind": "method", "value": n, "category": "UpstreamPrExpectedRed",
                         "note": "upstreamPr=Bill Fake.cpp; register=DIV-TEST-01."} for n in names]}


def verdict(rows, names=NAMES, use_manifest=True):
    """(rc, stdout + stderr) of expected_red_verdict.py on a synthetic TRX (and manifest)."""
    with tempfile.TemporaryDirectory() as d:
        trx_path = os.path.join(d, "expected-red.trx")
        with open(trx_path, "w", encoding="utf-8") as f:
            f.write(trx(rows))
        args = [sys.executable, os.path.join(_dir, "expected_red_verdict.py"), trx_path]
        if use_manifest:
            man_path = os.path.join(d, "manifest.json")
            with open(man_path, "w", encoding="utf-8") as f:
                json.dump(manifest(names), f)
            args += ["--manifest", man_path]
        proc = subprocess.run(args, capture_output=True, text=True, timeout=120)
        return proc.returncode, proc.stdout + proc.stderr


def all_failed(names=NAMES):
    return [(n, "Failed", ASSERT_MESSAGE) for n in names]


class ExpectedRedVerdict(unittest.TestCase):
    def test_all_failed_by_assertion_passes(self):
        rc, out = verdict(all_failed())
        self.assertEqual(rc, 0, out)

    def test_all_failed_against_the_repository_manifest_passes(self):
        rc, out = verdict(all_failed(), use_manifest=False)
        self.assertEqual(rc, 0, out)

    def test_one_passed_fails_naming_it(self):
        rows = all_failed()
        fixed = "DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges"
        rows = [(n, "Passed", "") if n == fixed else (n, o, m) for n, o, m in rows]
        rc, out = verdict(rows)
        self.assertNotEqual(rc, 0, out)
        self.assertIn("Bill fixed %s upstream: move it to Cpu" % fixed, out)
        # Contrast: the other eight are not named as fixed.
        self.assertNotIn("Bill fixed QueueTimingFixesTests::TimingClockDiffKeepsTheFraction", out)

    def test_one_not_found_fails(self):
        lost = "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts"
        rows = [r for r in all_failed() if r[0] != lost]
        rows.append(("FileFrameFormatterTests::SomeOtherTest", "Failed", ASSERT_MESSAGE))
        rc, out = verdict(rows)
        self.assertNotEqual(rc, 0, out)
        self.assertIn("missing: %s" % lost, out)

    def test_count_eight_fails(self):
        rows = all_failed()[:8]
        rc, out = verdict(rows)
        self.assertNotEqual(rc, 0, out)
        self.assertIn("count 8 != 9", out)
        self.assertIn("missing: %s" % NAMES[8], out)

    def test_not_executed_or_failed_without_assertion_fails(self):
        for outcome, message in (("NotExecuted", ""), ("Failed", ""), ("Timeout", "")):
            with self.subTest(outcome=outcome, message=message):
                rows = all_failed()
                rows[3] = (rows[3][0], outcome, message)
                rc, out = verdict(rows)
                self.assertNotEqual(rc, 0, out)
                self.assertIn(rows[3][0], out)

    def test_empty_manifest_list_fails_against_nine_results(self):
        # Negative control: the lane list emptied while nine tests still run (and fail) is not a pass.
        rc, out = verdict(all_failed(), names=[])
        self.assertNotEqual(rc, 0, out)
        self.assertIn("count 9 != 0", out)


def summary(include_red=True):
    """The Markdown summary of tools/ci/summarize_test_shards.ps1 on a one-test synthetic shard."""
    plan = {"shards": [{"index": 0, "classes": ["VideoProcessorTest::KindTests"], "exact": [], "tests": 1}],
            "includedTests": ["VideoProcessorTest::KindTests::TheTest"]}
    with tempfile.TemporaryDirectory() as d:
        plan_path = os.path.join(d, "shards.json")
        with open(plan_path, "w", encoding="utf-8") as f:
            json.dump(plan, f)
        os.makedirs(os.path.join(d, "trx"))
        body = trx([("KindTests::TheTest", "Passed", "")])
        with open(os.path.join(d, "trx", "cpu-tests-shard0.trx"), "w", encoding="utf-8") as f:
            f.write(body)
        md = os.path.join(d, "summary.md")
        script = os.path.join(_root, "tools", "ci", "summarize_test_shards.ps1")
        proc = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script,
                               "-Plan", plan_path, "-TrxDir", os.path.join(d, "trx"), "-Summary", md],
                              capture_output=True, text=True, timeout=600, cwd=_root)
        text = ""
        if os.path.isfile(md):
            with open(md, encoding="utf-8-sig") as f:
                text = f.read()
        return proc.returncode, text, proc.stdout + proc.stderr


def _load_manifest():
    with open(os.path.join(_dir, "test-categories.json"), encoding="utf-8") as f:
        return json.load(f)["entries"]


class SummaryShowsTheLanes(unittest.TestCase):
    def test_summary_prints_the_expected_red_line_and_the_nine_names(self):
        rc, text, log = summary()
        self.assertEqual(rc, 0, log)
        self.assertIn(LANE_LINE % 9, text)
        for name in NAMES:
            self.assertIn(name.split("::")[-1], text)
        # Contrast: an ordinary passing test is not listed under the lane.
        self.assertNotIn(LANE_LINE % 0, text)

    def test_summary_prints_the_parked_code_block(self):
        parked = sorted(e["value"] for e in _load_manifest() if e["category"] == "ParkedCode")
        self.assertGreaterEqual(len(parked), 30)
        rc, text, log = summary()
        self.assertEqual(rc, 0, log)
        self.assertIn(PARKED_HEADER % len(parked), text)
        for name in parked:
            self.assertIn(name.split("::")[-1], text)

    def test_summary_count_follows_the_manifest(self):
        red = [e for e in _load_manifest() if e["category"] == "UpstreamPrExpectedRed"]
        self.assertEqual(len(red), 9, "the lane count in the summary comes from these nine entries")


if __name__ == "__main__":
    unittest.main()
