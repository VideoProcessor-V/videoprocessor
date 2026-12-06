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

    def test_pinned_message_fragments_reject_unrelated_assert_and_accept_match(self):
        # RA4-L2: a broken fixture assert or unexpected exception on an expected-red test must fail when fragments are
        # pinned. Positive-control messages are hardcoded from real MSVC TRX outputs (independent of production table).
        import importlib.util
        spec = importlib.util.spec_from_file_location("expected_red_verdict", os.path.join(_dir, "expected_red_verdict.py"))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        real_msvc_messages = {
            "CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy": "Unhandled C++ Exception",
            "CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking": "Unhandled C++ Exception",
            "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts": "Unhandled C++ Exception",
            "DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges": "Assert failed",
            "BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard": "Assert failed",
            "DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation":
                "Assert failed. !(==) must agree with != while the EOTF is unknown",
            "DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate":
                "Assert failed. Expected:<60> Actual:<59>",
            "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction":
                "Assert failed. Expected:<8.333> Actual:<8>",
            "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision":
                "Assert failed. Expected:<8.333> Actual:<8> - was 8",
        }
        exception_tests = {
            "CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy",
            "CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking",
            "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts",
        }
        distinctive_assert_tests = {
            "DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation",
            "DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate",
            "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction",
            "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision",
        }
        all_assert_tests = set(NAMES) - exception_tests

        # Positive control: independent realistic MSVC messages pass cleanly under pinned + required fragments.
        real_results = {n: ("Failed", real_msvc_messages[n]) for n in NAMES}
        self.assertEqual(
            mod.verdict(real_results, NAMES, expected_fragments=mod.PINNED_EXPECTED_MESSAGES, require_fragments=True),
            [],
        )

        # Negative control 1: unrelated generic assertion fails on all 3 exception tests + all 4 distinctive asserts.
        generic_results = {n: ("Failed", "Assert failed. Expected:<1> Actual:<0>") for n in NAMES}
        generic_probs = mod.verdict(
            generic_results, NAMES, expected_fragments=mod.PINNED_EXPECTED_MESSAGES, require_fragments=True
        )
        for name in sorted(exception_tests | distinctive_assert_tests):
            self.assertTrue(any(p.startswith(name + ":") for p in generic_probs), (name, generic_probs))

        # Negative control 2: 'Unhandled C++ Exception' fails on all 6 assertion-pinned tests.
        exc_results = {n: ("Failed", "Unhandled C++ Exception") for n in NAMES}
        exc_probs = mod.verdict(
            exc_results, NAMES, expected_fragments=mod.PINNED_EXPECTED_MESSAGES, require_fragments=True
        )
        for name in sorted(all_assert_tests):
            self.assertTrue(any(p.startswith(name + ":") for p in exc_probs), (name, exc_probs))
        self.assertEqual(len(exc_probs), len(all_assert_tests), exc_probs)

        # Negative control 3: plain 'Assert failed' fails on all 3 exception-pinned tests (and all 4 distinctive ones).
        plain_assert_results = {n: ("Failed", "Assert failed") for n in NAMES}
        plain_probs = mod.verdict(
            plain_assert_results, NAMES, expected_fragments=mod.PINNED_EXPECTED_MESSAGES, require_fragments=True
        )
        for name in sorted(exception_tests | distinctive_assert_tests):
            self.assertTrue(any(p.startswith(name + ":") for p in plain_probs), (name, plain_probs))

        # Exact Class::Method lookup: a fragment or result for AnotherClass::SameMethod never matches TargetClass::SameMethod.
        self.assertIsNone(mod._lookup_fragment({"OtherClass::Shared": "frag"}, "TargetClass::Shared"))
        cross_probs = mod.verdict(
            {"OtherClass::Shared": ("Failed", "Assert failed. frag")},
            ["TargetClass::Shared"],
            expected_fragments={"TargetClass::Shared": "frag"},
            require_fragments=True,
        )
        self.assertEqual(cross_probs, ["missing: TargetClass::Shared"])

        # Missing fragment fails closed under require_fragments=True.
        partial = dict(mod.PINNED_EXPECTED_MESSAGES)
        dropped = NAMES[0]
        del partial[dropped]
        missing_probs = mod.verdict(real_results, NAMES, expected_fragments=partial, require_fragments=True)
        self.assertEqual(missing_probs, ["%s: no expected message fragment pinned" % dropped])

    def test_fragments_cli_formats_errors_and_precedence(self):
        # RA4-L2: --fragments supports flat dicts and {"fragments": {...}}, fails closed (exit 2) on malformed JSON
        # or empty fragments, and obeys precedence PINNED < manifest expectedMessage < --fragments.
        script = os.path.join(_dir, "expected_red_verdict.py")
        target = "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision"

        def run_cli(rows, *extra_args, man_data=None):
            with tempfile.TemporaryDirectory() as d:
                trx_path = os.path.join(d, "er.trx")
                with open(trx_path, "w", encoding="utf-8") as f:
                    f.write(trx(rows))
                args = [sys.executable, "-I", script, trx_path]
                if man_data is not None:
                    man_path = os.path.join(d, "manifest.json")
                    with open(man_path, "w", encoding="utf-8") as f:
                        json.dump(man_data, f)
                    args += ["--manifest", man_path]
                args += list(extra_args)
                p = subprocess.run(args, capture_output=True, text=True, timeout=120)
                return p.returncode, p.stdout + p.stderr

        with tempfile.TemporaryDirectory() as td:
            # 1. Flat JSON dict.
            flat_path = os.path.join(td, "flat.json")
            with open(flat_path, "w", encoding="utf-8") as f:
                json.dump({target: "cli-flat-marker"}, f)
            rc_bad, out_bad = run_cli(all_failed(), "--fragments", flat_path, man_data=manifest(NAMES))
            self.assertEqual(rc_bad, 1, out_bad)
            self.assertIn("cli-flat-marker", out_bad)
            flat_rows = [(n, "Failed", "Assert failed. cli-flat-marker") if n == target else (n, o, m)
                         for n, o, m in all_failed()]
            rc_ok, out_ok = run_cli(flat_rows, "--fragments", flat_path, man_data=manifest(NAMES))
            self.assertEqual(rc_ok, 0, out_ok)

            # 2. Wrapped {"fragments": {...}} JSON dict.
            wrap_path = os.path.join(td, "wrapped.json")
            with open(wrap_path, "w", encoding="utf-8") as f:
                json.dump({"_comment": "ignored", "fragments": {target: "cli-wrapped-marker"}}, f)
            rc_wbad, out_wbad = run_cli(all_failed(), "--fragments", wrap_path, man_data=manifest(NAMES))
            self.assertEqual(rc_wbad, 1, out_wbad)
            self.assertIn("cli-wrapped-marker", out_wbad)
            wrap_rows = [(n, "Failed", "Assert failed. cli-wrapped-marker") if n == target else (n, o, m)
                         for n, o, m in all_failed()]
            rc_wok, out_wok = run_cli(wrap_rows, "--fragments", wrap_path, man_data=manifest(NAMES))
            self.assertEqual(rc_wok, 0, out_wok)

            # 3. Malformed JSON and empty fragment both exit 2 (error).
            bad_json = os.path.join(td, "broken.json")
            with open(bad_json, "w", encoding="utf-8") as f:
                f.write("{not valid json")
            rc_m, out_m = run_cli(all_failed(), "--fragments", bad_json, man_data=manifest(NAMES))
            self.assertEqual(rc_m, 2, out_m)

            empty_frag = os.path.join(td, "empty.json")
            with open(empty_frag, "w", encoding="utf-8") as f:
                json.dump({target: "   "}, f)
            rc_e, out_e = run_cli(all_failed(), "--fragments", empty_frag, man_data=manifest(NAMES))
            self.assertEqual(rc_e, 2, out_e)

            # 4. Precedence: PINNED < manifest expectedMessage < --fragments.
            single = [target]
            man_override = manifest(single)
            man_override["entries"][0]["expectedMessage"] = "manifest-wins-over-pinned"
            # Manifest overrides PINNED: real pinned message fails, manifest message passes.
            rc_p1, out_p1 = run_cli(
                [(target, "Failed", "Assert failed. Expected:&lt;8.333&gt; Actual:&lt;8&gt; - was 8")],
                "--use-pinned-fragments", man_data=man_override,
            )
            self.assertEqual(rc_p1, 1, out_p1)
            self.assertIn("manifest-wins-over-pinned", out_p1)
            rc_p2, out_p2 = run_cli(
                [(target, "Failed", "Assert failed. manifest-wins-over-pinned")],
                "--use-pinned-fragments", man_data=man_override,
            )
            self.assertEqual(rc_p2, 0, out_p2)
            # --fragments overrides manifest: manifest message fails, --fragments message passes.
            rc_p3, out_p3 = run_cli(
                [(target, "Failed", "Assert failed. manifest-wins-over-pinned")],
                "--use-pinned-fragments", "--fragments", flat_path, man_data=man_override,
            )
            self.assertEqual(rc_p3, 1, out_p3)
            self.assertIn("cli-flat-marker", out_p3)
            rc_p4, out_p4 = run_cli(
                [(target, "Failed", "Assert failed. cli-flat-marker")],
                "--use-pinned-fragments", "--fragments", flat_path, man_data=man_override,
            )
            self.assertEqual(rc_p4, 0, out_p4)

    def test_run_chain_gate_wires_expected_red_lane_and_fails_on_drift(self):
        # RA4-L2: run_expected_red.ps1 enforces pinned fragments; run_chain_gate.ps1 invokes run_expected_red.ps1
        # by default (-NoExpectedRed skips), and -ExpectedRedTrx fails closed when an expected-red test drifts.
        real_msvc_xml_messages = {
            "CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy": "Unhandled C++ Exception",
            "CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking": "Unhandled C++ Exception",
            "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts": "Unhandled C++ Exception",
            "DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges": "Assert failed",
            "BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard": "Assert failed",
            "DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation":
                "Assert failed. !(==) must agree with != while the EOTF is unknown",
            "DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate":
                "Assert failed. Expected:&lt;60&gt; Actual:&lt;59&gt;",
            "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction":
                "Assert failed. Expected:&lt;8.333&gt; Actual:&lt;8&gt;",
            "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision":
                "Assert failed. Expected:&lt;8.333&gt; Actual:&lt;8&gt; - was 8",
        }

        gate = os.path.join(_dir, "run_chain_gate.ps1")
        with open(gate, encoding="utf-8") as f:
            gate_text = f.read()
        self.assertIn("[switch]$NoExpectedRed", gate_text)
        self.assertIn("if (-not $NoExpectedRed)", gate_text)
        self.assertIn("run_expected_red.ps1", gate_text)
        self.assertIn("--use-pinned-fragments --require-fragments", gate_text)

        runner = os.path.join(_dir, "run_expected_red.ps1")
        with open(runner, encoding="utf-8") as f:
            runner_text = f.read()
        self.assertIn("--use-pinned-fragments --require-fragments", runner_text)

        env = os.environ.copy()
        env["PATH"] = os.path.dirname(os.path.abspath(sys.executable)) + os.pathsep + env.get("PATH", "")
        with tempfile.TemporaryDirectory() as d:
            main_trx = os.path.join(d, "main.trx")
            with open(main_trx, "w", encoding="utf-8") as f:
                f.write(trx([("KindTests::TheTest", "Passed", "")]))

            # Positive control: independent realistic MSVC messages pass the gate.
            good_er = os.path.join(d, "er-good.trx")
            good_rows = [(n, "Failed", real_msvc_xml_messages[n]) for n in NAMES]
            with open(good_er, "w", encoding="utf-8") as f:
                f.write(trx(good_rows))
            p_ok = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", gate,
                 "-EvaluateTrx", main_trx, "-ExpectedRedTrx", good_er],
                capture_output=True, text=True, timeout=120, env=env,
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stdout + p_ok.stderr)
            self.assertIn("Chain gate: PASSED", p_ok.stdout)

            # Negative control 1: unrelated generic assertions fail the gate.
            bad_er = os.path.join(d, "er-bad.trx")
            with open(bad_er, "w", encoding="utf-8") as f:
                f.write(trx(all_failed()))
            p_bad = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", gate,
                 "-EvaluateTrx", main_trx, "-ExpectedRedTrx", bad_er],
                capture_output=True, text=True, timeout=120, env=env,
            )
            self.assertEqual(p_bad.returncode, 1, p_bad.stdout + p_bad.stderr)
            self.assertIn("expected-red verdict FAILED", p_bad.stdout)
            self.assertIn("Chain gate: FAILED", p_bad.stdout)

            # Negative control 2: unexpected C++ exception on an assertion-pinned test fails the gate.
            crash_rows = [
                (n, "Failed", "Unhandled C++ Exception")
                if n == "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction"
                else (n, "Failed", real_msvc_xml_messages[n])
                for n in NAMES
            ]
            crash_er = os.path.join(d, "er-crash.trx")
            with open(crash_er, "w", encoding="utf-8") as f:
                f.write(trx(crash_rows))
            p_crash = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", gate,
                 "-EvaluateTrx", main_trx, "-ExpectedRedTrx", crash_er],
                capture_output=True, text=True, timeout=120, env=env,
            )
            self.assertEqual(p_crash.returncode, 1, p_crash.stdout + p_crash.stderr)
            self.assertIn("expected-red verdict FAILED", p_crash.stdout)
            self.assertIn("Chain gate: FAILED", p_crash.stdout)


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
        env = os.environ.copy()
        env["PATH"] = os.path.dirname(os.path.abspath(sys.executable)) + os.pathsep + env.get("PATH", "")
        proc = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script,
                               "-Plan", plan_path, "-TrxDir", os.path.join(d, "trx"), "-Summary", md],
                              capture_output=True, text=True, timeout=600, cwd=_root, env=env)
        text = ""
        if os.path.isfile(md):
            with open(md, encoding="utf-8-sig") as f:
                text = f.read()
        return proc.returncode, text, proc.stdout + proc.stderr


def _load_manifest():
    with open(os.path.join(_dir, "test-categories.json"), encoding="utf-8") as f:
        return json.load(f)["entries"]


class SummaryShowsTheLanes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.summary_result = summary()

    def test_summary_prints_the_expected_red_line_and_the_nine_names(self):
        rc, text, log = self.summary_result
        self.assertEqual(rc, 0, log)
        self.assertIn(LANE_LINE % 9, text)
        for name in NAMES:
            self.assertIn(name.split("::")[-1], text)
        # Contrast: an ordinary passing test is not listed under the lane.
        self.assertNotIn(LANE_LINE % 0, text)

    def test_summary_prints_the_parked_code_block(self):
        parked = sorted(e["value"] for e in _load_manifest() if e["category"] == "ParkedCode")
        self.assertGreaterEqual(len(parked), 30)
        rc, text, log = self.summary_result
        self.assertEqual(rc, 0, log)
        self.assertIn(PARKED_HEADER % len(parked), text)
        for name in parked:
            self.assertIn(name.split("::")[-1], text)

    def test_summary_count_follows_the_manifest(self):
        red = [e for e in _load_manifest() if e["category"] == "UpstreamPrExpectedRed"]
        self.assertEqual(len(red), 9, "the lane count in the summary comes from these nine entries")


if __name__ == "__main__":
    unittest.main()
