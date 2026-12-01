# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-X2: run_chain_gate.ps1 -Footage / -Corpus / -Bench select their category and take the env from the generator.

Uses -PrintFilter, which prints the filter (and each job's env) and exits before any power, vstest or GPU step.
"""
import os
import subprocess
import tempfile
import unittest
from xml.sax.saxutils import escape

_dir = os.path.dirname(os.path.abspath(__file__))
GATE = os.path.join(_dir, "run_chain_gate.ps1")
INSTALLER_IDENTITY_TEST = os.path.join(_dir, "test_installer_identity.ps1")


def print_filter(*switches, names="X", no_harness=True):
    cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-PrintFilter", "-Names", names]
    if no_harness:
        cmd.append("-NoHarness")
    cmd += list(switches)
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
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
        self.assertEqual(lines, ["FullyQualifiedName~X"])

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
                self.assertIn(clause, lines[0].split("|"))
                self.assertIn("FullyQualifiedName~X", lines[0].split("|"))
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
        for kind in ("Footage", "Corpus", "Bench"):
            self.assertNotIn("Category=" + kind, clauses)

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
        for script in ("test_build_identity.ps1", "test_installer_identity.ps1"):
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


if __name__ == "__main__":
    unittest.main()
