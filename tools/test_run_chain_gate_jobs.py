# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-X2: run_chain_gate.ps1 -Footage / -Corpus / -Bench select their category and take the env from the generator.

Uses -PrintFilter, which prints the filter (and each job's env) and exits before any power, vstest or GPU step.
"""
import os
import subprocess
import sys
import tempfile
import unittest
from xml.sax.saxutils import escape

_dir = os.path.dirname(os.path.abspath(__file__))
GATE = os.path.join(_dir, "run_chain_gate.ps1")
INSTALLER_IDENTITY_TEST = os.path.join(_dir, "test_installer_identity.ps1")


def _ps_env():
    env = os.environ.copy()
    py_dir = os.path.dirname(os.path.abspath(sys.executable))
    env["PATH"] = py_dir + os.pathsep + env.get("PATH", "")
    return env


def print_filter(*switches, names="X", no_harness=True):
    cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-PrintFilter"]
    if names is not None:
        cmd += ["-Names", names]
    if no_harness:
        cmd.append("-NoHarness")
    cmd += list(switches)
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_ps_env())
    return p.returncode, [ln.strip() for ln in p.stdout.splitlines() if ln.strip()], p.stderr


def evaluate_trx(test_name, outcome, stdout_text, *extra_switches):
    xml = (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
        "  <Results>\n"
        f'    <UnitTestResult testName="{escape(test_name)}" outcome="{escape(outcome)}">\n'
        "      <Output>\n"
        f"        <StdOut>{escape(stdout_text)}</StdOut>\n"
        "      </Output>\n"
        "    </UnitTestResult>\n"
        "  </Results>\n"
        "</TestRun>\n"
    )
    with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh:
        fh.write(xml)
        trx_path = fh.name
    try:
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-EvaluateTrx", trx_path]
        cmd += list(extra_switches)
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        return p.returncode, p.stdout, p.stderr
    finally:
        os.remove(trx_path)


class DedicatedJobSwitches(unittest.TestCase):
    def test_no_switch_selects_no_dedicated_category(self):
        rc, lines, err = print_filter()
        self.assertEqual(rc, 0, err)
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("FullyQualifiedName~X&"), lines[0])
        for kind in ("Footage", "Corpus", "Bench", "GpuOnScreen", "LoopRig", "ParkedNets"):
            self.assertIn("Category!=" + kind, lines[0])
            self.assertNotIn("Category=" + kind, lines[0].split("|"))

    def test_each_switch_adds_its_category_and_prints_its_env(self):
        expected = {
            "-Footage": ("Category=Footage", "env Footage: VP_TEST_REQUIRE_FOOTAGE=1"),
            "-Corpus": ("Category=Corpus", "env Corpus: VP_TEST_REQUIRE_CORPUS=1"),
            "-Bench": ("Category=Bench", "env Bench: VP_TEST_BENCH=1;VP_TEST_REQUIRE_BENCH=1"),
        }
        for switch, (clause, env_line) in expected.items():
            with self.subTest(switch=switch):
                rc, lines, err = print_filter(switch)
                self.assertEqual(rc, 0, err)
                clauses = lines[0].split("|")
                self.assertIn(clause, clauses)
                self.assertTrue(any(c.startswith("FullyQualifiedName~X") for c in clauses), clauses)
                self.assertIn(env_line, lines)

    def test_a_dedicated_switch_does_not_pull_in_the_other_categories(self):
        rc, lines, err = print_filter("-Footage")
        self.assertEqual(rc, 0, err)
        self.assertNotIn("Category=Corpus", lines[0].split("|"))
        self.assertNotIn("Category=Bench", lines[0].split("|"))

    def test_default_hardware_set_never_holds_the_dedicated_categories(self):
        rc, lines, err = print_filter(names="X", no_harness=False)
        self.assertEqual(rc, 0, err)
        clauses = lines[0].split("|")
        for kind in ("Footage", "Corpus", "Bench", "GpuOnScreen"):
            self.assertNotIn("Category=" + kind, clauses)
        # Positive control: -OnScreen explicitly opts GpuOnScreen back into the harness filter.
        rc_on, lines_on, err_on = print_filter("-OnScreen", names="X", no_harness=False)
        self.assertEqual(rc_on, 0, err_on)
        self.assertIn("Category=GpuOnScreen", lines_on[0].split("|"))

    def test_the_gate_fails_on_a_requested_jobs_skip_markers(self):
        with open(GATE, encoding="utf-8") as f:
            text = f.read()
        for marker in ("SKIP-NO-FOOTAGE *", "SKIP-NO-CORPUS *", "SKIP-OPT-IN *"):
            self.assertIn('"%s"' % marker, text)
        self.assertIn("$noDedicated.Count -gt 0", text)

    def test_the_py_lane_runs_by_default_after_the_build_and_fails_the_gate(self):
        # TQ-RG-P1: the lane is a default step (-NoPySuites skips it), runs with VP_BUILD_ROOT at the Test DLL's folder,
        # and a non-zero exit throws.
        with open(GATE, encoding="utf-8") as f:
            text = f.read()
        self.assertIn("[switch]$NoPySuites", text)
        self.assertIn("if (-not $NoPySuites)", text)
        self.assertIn('"run_py_suites.py") --no-skips', text)
        self.assertIn("$env:VP_BUILD_ROOT = Split-Path -Parent $Dll", text)
        self.assertIn('throw "PY lane failed', text)
        self.assertLess(text.index("if (-not $NoPySuites)"), text.index("vstest.console.exe"))
        self.assertGreater(text.index("if (-not $NoPySuites)"), text.index("$Dll = (Resolve-Path $Dll).Path"))

    def test_identity_scripts_are_wired_into_chain_gate_and_clean_up_temp(self):
        with open(GATE, encoding="utf-8") as f:
            text = f.read()
        for script in ("test_build_identity.ps1", "test_installer_identity.ps1",
                       "test_face_model_packaging.ps1", "test_runtime_packaging_onnx.ps1"):
            self.assertIn(script, text)
        self.assertIn('throw "VP-V identity check failed:', text)
        self.assertIn("Invoke-VpIdentityChecks", text)
        self.assertIn("powershell -NoProfile -ExecutionPolicy $childPolicy -File $idPath *>&1", text)
        self.assertLess(text.index("Invoke-VpIdentityChecks -RepoRoot $root"), text.index("vstest.console.exe"))

        self.assertNotIn("-ExecutionPolicy " + "Bypass", text)
        self.assertIn("installer-identity-tests-*", text)
        self.assertIn("Remove-Item -LiteralPath $_.FullName -Recurse -Force", text)

    def test_identity_runner_isolation_fail_closed_and_artifact_cleanup(self):
        root = os.path.dirname(_dir)
        artifacts = os.path.join(root, "artifacts")
        pass_dir = os.path.join(artifacts, "installer-identity-tests-selftestpass01")
        fail_dir = os.path.join(artifacts, "installer-identity-tests-selftestfail02")

        # 1. Passing script that triggers an internal non-zero child exit (like test_build_identity's negative control)
        #    and creates an artifacts\installer-identity-tests-* folder: must exit 0 and remove the new artifact dir.
        pass_script = (
            f"$null = New-Item -ItemType Directory -Path '{pass_dir}' -Force\n"
            "cmd /c exit 1\n"
            "Write-Host 'identity pass ok'\n"
            "exit 0\n"
        )
        # 2. Failing script that creates an artifacts\installer-identity-tests-* folder and exits 1:
        #    must fail closed (rc != 0) AND still delete the newly created artifact folder in finally.
        fail_script = (
            f"$null = New-Item -ItemType Directory -Path '{fail_dir}' -Force\n"
            "Write-Host 'identity fail boom'\n"
            "exit 1\n"
        )
        with tempfile.NamedTemporaryFile(mode="w", suffix=".ps1", delete=False, encoding="utf-8") as pf:
            pf.write(pass_script)
            pass_path = pf.name
        with tempfile.NamedTemporaryFile(mode="w", suffix=".ps1", delete=False, encoding="utf-8") as ff:
            ff.write(fail_script)
            fail_path = ff.name
        try:
            p_ok = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-RunIdentityOnly", "-IdentityScripts", pass_path],
                capture_output=True, text=True, timeout=120,
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stdout + p_ok.stderr)
            self.assertIn("identity pass ok", p_ok.stdout)
            self.assertFalse(os.path.exists(pass_dir), "newly created artifact dir must be cleaned up on pass")

            p_bad = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-RunIdentityOnly", "-IdentityScripts", fail_path],
                capture_output=True, text=True, timeout=120,
            )
            self.assertNotEqual(p_bad.returncode, 0, "failing identity script must fail closed")
            self.assertIn("VP-V identity check failed:", p_bad.stdout + p_bad.stderr)
            self.assertFalse(os.path.exists(fail_dir), "newly created artifact dir must be cleaned up on failure too")
        finally:
            os.remove(pass_path)
            os.remove(fail_path)

    def test_evaluate_trx_negative_controls_fail_closed_on_gpu_and_unknown_skips(self):
        # Positive control: clean Passed TRX with no skip markers passes.
        rc_ok, out_ok, err_ok = evaluate_trx("OriginalPathwayByteIdenticalToBill", "Passed", "all frames matched")
        self.assertEqual(rc_ok, 0, out_ok + err_ok)
        self.assertIn("Chain gate: PASSED", out_ok)

        # Negative controls: SKIP-READBACK, SKIP-NO-BASELINE, SKIP-INCOMPATIBLE-BASELINE, and unknown markers MUST fail closed.
        for marker in (
            "SKIP-READBACK SomeReadbackTest: desktop occluded",
            "SKIP-NO-BASELINE OriginalPathwayByteIdenticalToBill: missing dll",
            "SKIP-INCOMPATIBLE-BASELINE OriginalPathwayByteIdenticalToBill: wrong api",
            "SKIP-UNKNOWN-MARKER SomeTest: unclassified",
        ):
            with self.subTest(marker=marker):
                rc, out, err = evaluate_trx("SomeTest", "Passed", marker)
                self.assertEqual(rc, 1, f"expected gate failure for {marker}:\n{out}\n{err}")
                self.assertIn("Chain gate: FAILED", out)

    def test_check_trx_coverage_is_wired_into_chain_gate_and_fails_closed(self):
        # B11 M5: run_chain_gate.ps1 must invoke check_trx_coverage.py after vstest with names-only filter
        # and fail closed whenever a selected filter term has 0 executed tests or a run is partial/aborted.
        with open(GATE, encoding="utf-8") as f:
            text = f.read()
        self.assertIn("check_trx_coverage.py", text)
        self.assertIn("ConvertTo-VpNamesOnlyFilter", text)
        self.assertIn("-or $coverageFailed", text)
        self.assertGreater(text.index('$covScript = Join-Path $PSScriptRoot "check_trx_coverage.py"'),
                           text.index("vstest.console.exe"))

        def make_full_trx(rows, extra_counters=""):
            defs, res = [], []
            for i, (cls, meth, outcome, stdout_text) in enumerate(rows, 1):
                tid = f"00000000-0000-0000-0000-{i:012d}"
                defs.append(
                    f'    <UnitTest name="{escape(meth)}" id="{tid}">'
                    f'<TestMethod codeBase="VideoProcessor-Test.dll" className="{escape(cls)}" name="{escape(meth)}" />'
                    f"</UnitTest>"
                )
                body = f"<Output><StdOut>{escape(stdout_text)}</StdOut></Output>" if stdout_text else ""
                res.append(f'    <UnitTestResult testId="{tid}" testName="{escape(meth)}" outcome="{escape(outcome)}">{body}</UnitTestResult>')
            n = len(rows)
            passed = sum(1 for _, _, o, _ in rows if o == "Passed")
            return (
                '<?xml version="1.0" encoding="utf-8"?>\n'
                '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
                f'  <ResultSummary outcome="Completed"><Counters total="{n}" executed="{n}" passed="{passed}" '
                f'failed="0" error="0" timeout="0" aborted="0" inconclusive="0" notRunnable="0" '
                f'{extra_counters or "notExecuted=" + chr(34) + "0" + chr(34)} /></ResultSummary>\n'
                "  <TestDefinitions>\n" + "\n".join(defs) + "\n  </TestDefinitions>\n"
                "  <Results>\n" + "\n".join(res) + "\n  </Results>\n"
                "</TestRun>\n"
            )

        def run_with_cov(xml_text, cov_filter):
            with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh:
                fh.write(xml_text)
                trx_path = fh.name
            try:
                env = os.environ.copy()
                import sys as _sys
                py_dir = os.path.dirname(os.path.abspath(_sys.executable))
                env["PATH"] = py_dir + os.pathsep + env.get("PATH", "")
                p = subprocess.run(
                    ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE,
                     "-EvaluateTrx", trx_path, "-CoverageFilter", cov_filter],
                    capture_output=True, text=True, timeout=120, env=env,
                )
                return p.returncode, p.stdout, p.stderr
            finally:
                os.remove(trx_path)

        flt = "FullyQualifiedName~AlphaTests|FullyQualifiedName~BetaTests"
        # Positive control: both filter terms executed cleanly -> exits 0.
        ok_xml = make_full_trx([("Ns.AlphaTests", "RunA", "Passed", ""), ("Ns.BetaTests", "RunB", "Passed", "")])
        rc_ok, out_ok, err_ok = run_with_cov(ok_xml, flt)
        self.assertEqual(rc_ok, 0, out_ok + err_ok)
        self.assertIn("Chain gate: PASSED", out_ok)

        # Negative control 1: BetaTests dropped from TRX -> coverage fails closed (exit 1).
        miss_xml = make_full_trx([("Ns.AlphaTests", "RunA", "Passed", "")])
        rc_miss, out_miss, err_miss = run_with_cov(miss_xml, flt)
        self.assertEqual(rc_miss, 1, out_miss + err_miss)
        self.assertIn("TRX coverage check FAILED", out_miss)
        self.assertIn("Chain gate: FAILED", out_miss)

        # Negative control 2: aborted/partial TRX counter (notExecuted=1) -> coverage fails closed (exit 1).
        partial_xml = make_full_trx(
            [("Ns.AlphaTests", "RunA", "Passed", ""), ("Ns.BetaTests", "RunB", "Passed", "")],
            extra_counters='notExecuted="1"',
        )
        rc_part, out_part, err_part = run_with_cov(partial_xml, flt)
        self.assertEqual(rc_part, 1, out_part + err_part)
        self.assertIn("TRX coverage check FAILED", out_part)

    def test_default_generated_gpu_filter_passes_trx_coverage_without_dedicated_or_onscreen_skips(self):
        # 10-NEW-01 & audit #671 CRITICAL-01 end-to-end regression test: invoke TRUE zero-arg default
        # run_chain_gate.ps1 -PrintFilter (keeping default $Names AND harness GpuHardware) and verify
        # BOTH the full unstripped filter AND the names-only $covFilter never select Bench/Corpus/Footage/
        # GpuOnScreen tests (including GemErSpeedupTimingBench and GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus).
        rc_f, lines_f, err_f = print_filter(names=None, no_harness=False)
        self.assertEqual(rc_f, 0, err_f)
        raw_filter = lines_f[0]
        # Strip Category= / Category!= clauses the same way ConvertTo-VpNamesOnlyFilter does.
        or_parts = []
        for or_part in raw_filter.split("|"):
            and_parts = [p for p in or_part.split("&") if p and not p.startswith(("Category=", "Category!="))]
            if and_parts:
                or_parts.append("&".join(and_parts))
        cov_filter = "|".join(or_parts)
        # Harness exclusions:
        self.assertIn("FullyQualifiedName!~RendererCaptureHarnessTests::H3LookaheadCostCropSubtitle4K", cov_filter)
        self.assertIn("FullyQualifiedName!~RendererCaptureHarnessTests::OnScreenRenderAheadExtras", cov_filter)
        self.assertIn("FullyQualifiedName!~RendererCaptureHarnessTests::LDETRealClipReplaySuite", cov_filter)
        self.assertNotIn("D8SceneJudgeAgreementTests", cov_filter)
        self.assertNotIn("TextureRestoreGpuTiming", cov_filter)
        # Default $Names exclusions (CRITICAL-01):
        self.assertIn("FullyQualifiedName~ExtendedRange", cov_filter)
        self.assertIn("FullyQualifiedName!~ExtendedRangeHookTests::GemErSpeedupTimingBench", cov_filter)
        self.assertIn("FullyQualifiedName~DolbyVision", cov_filter)
        self.assertIn("FullyQualifiedName!~DvTunnelUnpackHookTests::GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus", cov_filter)
        # Category=GpuHardware must be qualified with Category!= guards (HIGH-01):
        self.assertNotIn("Category=GpuHardware", raw_filter.split("|"))
        self.assertIn(
            "Category=GpuHardware&Category!=Bench&Category!=Corpus&Category!=Footage"
            "&Category!=GpuOnScreen&Category!=LoopRig&Category!=ParkedNets",
            raw_filter.split("|"),
        )

        # Build a synthetic TRX that satisfies every positive leaf of the REAL default zero-arg filter,
        # AND includes excluded Bench/Corpus tests logging SKIP-OPT-IN / SKIP-NO-CORPUS (must be ignored
        # because they are outside the filter!).
        import importlib.util
        spec = importlib.util.spec_from_file_location("check_trx_coverage", os.path.join(_dir, "check_trx_coverage.py"))
        cov = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cov)
        _ast, leaves = cov.parse_filter(cov_filter)
        rows = []
        for idx, lf in enumerate(leaves):
            if lf["op"].startswith("!"):
                continue
            val = lf["value"]
            if lf["prop"] == "Name":
                rows.append(("Tests.SyntheticClass", val, "Passed", ""))
            else:
                rows.append((f"Tests.{val}", f"RegularGpuMethod_{idx}", "Passed", ""))
        # Excluded dedicated-job methods from harness AND default $Names logging skip markers: outside the filter!
        rows.append(("Tests.RendererCaptureHarnessTests", "H3LookaheadCostCropSubtitle4K", "Passed",
                     "SKIP-OPT-IN H3LookaheadCostCropSubtitle4K: set VP_TEST_BENCH=1"))
        rows.append(("Tests.ExtendedRangeHookTests", "GemErSpeedupTimingBench", "Passed",
                     "SKIP-OPT-IN GemErSpeedupTimingBench: set VP_TEST_BENCH=1"))
        rows.append(("Tests.DvTunnelUnpackHookTests", "GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus", "Passed",
                     "SKIP-NO-CORPUS GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus: no corpus"))

        defs, res = [], []
        for i, (cls, meth, outcome, stdout_text) in enumerate(rows, 1):
            tid = f"00000000-0000-0000-0000-{i:012d}"
            ns, short = cls.split(".", 1)
            defs.append(
                f'    <UnitTest name="{escape(meth)}" id="{tid}">'
                f'<TestMethod codeBase="VideoProcessor-Test.dll" className="{escape(cls)}" name="{escape(ns)}::{escape(short)}::{escape(meth)}" />'
                f"</UnitTest>"
            )
            body = f"<Output><StdOut>{escape(stdout_text)}</StdOut></Output>" if stdout_text else ""
            res.append(f'    <UnitTestResult testId="{tid}" testName="{escape(meth)}" outcome="{escape(outcome)}">{body}</UnitTestResult>')
        n = len(rows)
        trx_xml = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
            f'  <ResultSummary outcome="Completed"><Counters total="{n}" executed="{n}" passed="{n}" '
            'failed="0" error="0" timeout="0" aborted="0" inconclusive="0" notRunnable="0" notExecuted="0" /></ResultSummary>\n'
            "  <TestDefinitions>\n" + "\n".join(defs) + "\n  </TestDefinitions>\n"
            "  <Results>\n" + "\n".join(res) + "\n  </Results>\n"
            "</TestRun>\n"
        )
        with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh:
            fh.write(trx_xml)
            trx_path = fh.name
        try:
            p = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE,
                 "-EvaluateTrx", trx_path, "-CoverageFilter", cov_filter],
                capture_output=True, text=True, timeout=120, env=_ps_env(),
            )
            self.assertEqual(p.returncode, 0, f"Real generated default GPU filter failed TRX coverage:\n{p.stdout}\n{p.stderr}")
            self.assertIn("Chain gate: PASSED", p.stdout)
        finally:
            os.remove(trx_path)

        # Negative control + positive control for SKIP-FORK-ONLY-PL0004 alignment with -BetaTrx:
        fork_fqn = "Tests::AlphaTests::ForkOnlyMethod"
        fork_trx_xml = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
            '  <ResultSummary outcome="Completed"><Counters total="1" executed="1" passed="1" '
            'failed="0" error="0" timeout="0" aborted="0" inconclusive="0" notRunnable="0" notExecuted="0" /></ResultSummary>\n'
            '  <TestDefinitions><UnitTest name="ForkOnlyMethod" id="00000000-0000-0000-0000-000000000001">'
            f'<TestMethod codeBase="VideoProcessor-Test.dll" className="Tests.AlphaTests" name="{fork_fqn}" />'
            '</UnitTest></TestDefinitions>\n'
            '  <Results><UnitTestResult testId="00000000-0000-0000-0000-000000000001" testName="ForkOnlyMethod" outcome="Passed">'
            f'<Output><StdOut>SKIP-FORK-ONLY-PL0004 ForkOnlyMethod: Beta-host evidence: BETA-RAN {fork_fqn}</StdOut></Output>'
            '</UnitTestResult></Results>\n'
            '</TestRun>\n'
        )
        beta_trx_xml = (
            '<?xml version="1.0" encoding="utf-8"?>\n'
            '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
            '  <ResultSummary outcome="Completed"><Counters total="1" executed="1" passed="1" '
            'failed="0" error="0" timeout="0" aborted="0" inconclusive="0" notRunnable="0" notExecuted="0" /></ResultSummary>\n'
            '  <TestDefinitions><UnitTest name="RunBetaSuite" id="00000000-0000-0000-0000-000000000002">'
            '<TestMethod codeBase="VideoProcessorBetaTestsHost.dll" className="Tests.BetaSuite" name="Tests::BetaSuite::RunBetaSuite" />'
            '</UnitTest></TestDefinitions>\n'
            '  <Results><UnitTestResult testId="00000000-0000-0000-0000-000000000002" testName="RunBetaSuite" outcome="Passed">'
            f'<Output><StdOut>BETA-RAN {fork_fqn}\nwhole chain passed\n</StdOut></Output>'
            '</UnitTestResult></Results>\n'
            '</TestRun>\n'
        )
        with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh1:
            fh1.write(fork_trx_xml)
            fork_path = fh1.name
        with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh2:
            fh2.write(beta_trx_xml)
            beta_path = fh2.name
        try:
            # Without -BetaTrx: fails closed (uncredited fork-only skip).
            p_fail = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE,
                 "-EvaluateTrx", fork_path, "-CoverageFilter", "FullyQualifiedName~AlphaTests"],
                capture_output=True, text=True, timeout=120, env=_ps_env(),
            )
            self.assertEqual(p_fail.returncode, 1, p_fail.stdout + p_fail.stderr)
            self.assertIn("TRX coverage check FAILED", p_fail.stdout)
            # With -BetaTrx: credited cleanly -> passes!
            p_ok = subprocess.run(
                ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE,
                 "-EvaluateTrx", fork_path, "-CoverageFilter", "FullyQualifiedName~AlphaTests", "-BetaTrx", beta_path],
                capture_output=True, text=True, timeout=120, env=_ps_env(),
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stdout + p_ok.stderr)
            self.assertIn("Chain gate: PASSED", p_ok.stdout)
        finally:
            os.remove(fork_path)
            os.remove(beta_path)


if __name__ == "__main__":
    unittest.main()
