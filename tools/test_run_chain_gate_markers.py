# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""W6 fix A1 (tests-tools H1): the chain gate classifies every SKIP marker a test can emit, and the two identity tests'
missing-baseline markers fail the gate.

A skipped native test passes, so run_chain_gate.ps1 decides from the markers: GPU-evidence markers fail the gate, the other
listed markers are printed as not run, anything else fails as unclassified. At W23 (e52e607db) the identity tests moved to
Kind::Corpus (SKIP-NO-CORPUS, "not run"), so a missing Bill baseline let the gate print PASSED. No vstest, no GPU; the
classification is read from the gate's own output on a synthetic TRX (run_chain_gate.ps1 -EvaluateTrx), not from the text of
its lists, so it holds wherever the gate keeps them (SW-TOOLS: tools/skip_markers.json):
  - every marker HardwarePrerequisites::KindMarker returns, and every literal "SKIP-<KIND> " / "SKIP-<KIND>:" marker in the
    test sources, is classified exactly once (GPU evidence missing, or evidence not run);
  - SKIP-NO-BASELINE and SKIP-INCOMPATIBLE-BASELINE are GPU evidence (fail the gate);
  - the kinds OriginalPathwayByteIdenticalToBill and ByteIdenticalToTheR6BaselineWithThePlaceholdersOff use for their
    reference DLL log GPU-evidence markers;
  - the gate passes -BillRendererDll (default Bill's 246353416 build) as VP_TEST_BILL_RENDERER_DLL, saves and restores
    it, and prints each reference DLL's sha256.
"""
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from xml.sax.saxutils import escape

_dir = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(_dir, ".."))
GATE = os.path.join(_dir, "run_chain_gate.ps1")
PREREQ = os.path.join(ROOT, "src", "VP-V", "tests", "support", "HardwarePrerequisites.cpp")
HARNESS = os.path.join(ROOT, "src", "VP-V", "tests", "harness", "RendererCaptureHarnessTests.cpp")
IDENTITY_TESTS = (
    "OriginalPathwayByteIdenticalToBill",
    "ByteIdenticalToTheR6BaselineWithThePlaceholdersOff",
    "DvFidelityDefaultsRenderTheBaseTunnelPicture",
)
# PUBLIC-HYGIENE-OK the gate's documented default for Bill's reference build (W6 fix A1 brief)
BILL_DEFAULT = r"D:\codex\baselines\bill-246353416\vprenderer\VideoProcessorVPRenderer.dll"


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


# The gate's three classification lines (run_chain_gate.ps1), each followed by the normalised marker "<SKIP-KIND> <name>".
CLASS_LINES = (
    ("gpu", "GPU evidence missing (skipped, fails the gate): "),
    ("not_run", "evidence not run (input absent / display or opt-in limited): "),
    ("unclassified", "unclassified skip marker (fails the gate): "),
)


_CPP_TOKEN = re.compile(
    r"//[^\n]*"
    r"|/\*[\s\S]*?\*/"
    r'|(?:u8|[uUL])?R"([^()\s\\]{0,16})\([\s\S]*?\)\1"'
    r'|"(?:[^"\\\n]|\\.)*"'
    r"|(?<![0-9A-Za-z_])(?:u8|[uUL])?'(?:\\(?:[0-7]{1,3}|x[0-9A-Fa-f]+|u[0-9A-Fa-f]{4}|U[0-9A-Fa-f]{8}|.)|[^'\\\n]){1,4}'"
)


def _blank_keep_newlines(s):
    return re.sub(r"[^\r\n]", " ", s)


def strip_comments(text):
    """Strip C++ // and /* */ comments (preserving newlines and string literals)."""
    def _repl(m):
        s = m.group(0)
        return _blank_keep_newlines(s) if s.startswith(("//", "/*")) else s
    return _CPP_TOKEN.sub(_repl, text)


def strip_comments_and_strings(text):
    """Strip C++ comments, raw strings, strings and char literals (preserving lengths and newlines)."""
    def _repl(m):
        s = m.group(0)
        if s.startswith(("//", "/*")):
            return _blank_keep_newlines(s)
        if s.endswith("'"):
            q = s.index("'")
            return s[:q + 1] + " " * (len(s) - q - 2) + "'"
        return '"' + _blank_keep_newlines(s[1:-1]) + '"'
    return _CPP_TOKEN.sub(_repl, text)


def function_body(text, signature):
    clean = strip_comments(text)
    plain = strip_comments_and_strings(text)
    at = plain.find(signature)
    if at < 0:
        return ""
    start = plain.find("{", at)
    if start < 0:
        return ""
    depth = 0
    for i in range(start, len(plain)):
        if plain[i] == "{":
            depth += 1
        elif plain[i] == "}":
            depth -= 1
            if depth == 0:
                return clean[start:i + 1]
    return clean[start:]


def kind_markers(prereq):
    body = function_body(prereq, "const char* KindMarker(Kind kind)")
    return dict(re.findall(r'case Kind::(\w+):\s*return "([^"]+)"', body))


def native_test_sources():
    for base, _dirs, files in os.walk(os.path.join(ROOT, "src")):
        if os.sep + "x64" + os.sep in base + os.sep:
            continue
        for name in files:
            if not name.endswith((".cpp", ".h")):
                continue
            path = os.path.join(base, name)
            if "test" in path.lower():
                yield path


def literal_markers():
    found = {}
    for path in native_test_sources():
        for m in re.finditer(r'"(SKIP-[A-Z0-9-]*[A-Z0-9])[ :]', read(path)):
            found.setdefault(m.group(1), os.path.relpath(path, ROOT))
    return found


def method_body(harness, name):
    body = function_body(harness, "TEST_METHOD(%s)" % name)
    if not body:
        raise AssertionError("TEST_METHOD(%s) not found" % name)
    return body


def gate_marker_regex(gate_text):
    m = re.search(r"\$markerPattern\s*=\s*'([^']+)'", gate_text)
    if not m:
        raise AssertionError("$markerPattern not found in run_chain_gate.ps1")
    return m.group(1)


class GateMarkerClassification(unittest.TestCase):
    PINNED = ("SKIP-NO-GPU", "SKIP-NO-CORPUS", "SKIP-NO-BASELINE", "SKIP-INCOMPATIBLE-BASELINE", "SKIP-READBACK",
              "SKIP-NO-BEFORE", "SKIP-FORK-ONLY-PL0004")

    @classmethod
    def setUpClass(cls):
        cls.gate = read(GATE)
        cls.prereq = read(PREREQ)
        cls.kinds = kind_markers(cls.prereq)
        cls.emitted = {m: "HardwarePrerequisites::KindMarker(Kind::%s)" % k for k, m in cls.kinds.items()}
        for marker, where in literal_markers().items():
            cls.emitted.setdefault(marker, where)
        cls.classes = gate_classes(set(cls.emitted) | set(cls.PINNED))

    def test_the_lists_and_kinds_parse(self):
        self.assertEqual(self.classes["SKIP-NO-GPU"], ["gpu"])
        self.assertEqual(self.classes["SKIP-NO-CORPUS"], ["not_run"])
        self.assertEqual(self.kinds.get("Gpu"), "SKIP-NO-GPU")
        self.assertEqual(self.kinds.get("Corpus"), "SKIP-NO-CORPUS")

    def test_every_marker_a_test_can_emit_is_classified(self):
        self.assertGreater(len(self.emitted), 8)
        unclassified = sorted("%s (%s): %s" % (m, w, self.classes[m]) for m, w in self.emitted.items()
                              if self.classes[m] not in (["gpu"], ["not_run"]))
        self.assertEqual(unclassified, [], "markers the gate neither fails as GPU evidence nor lists as not run")

    def test_gate_marker_regex_matches_every_emitted_marker_including_digits(self):
        pat = gate_marker_regex(self.gate)
        # Regression pin: SKIP-FORK-ONLY-PL0004 contains digits and must match the gate's marker extraction regex.
        m = re.search(pat, "SKIP-FORK-ONLY-PL0004 SomeTest: beta host only")
        self.assertIsNotNone(m, "gate marker regex must match SKIP-FORK-ONLY-PL0004")
        self.assertEqual(m.group(0), "SKIP-FORK-ONLY-PL0004 SomeTest")
        self.assertEqual(self.classes["SKIP-FORK-ONLY-PL0004"], ["not_run"])
        emitted = set(self.kinds.values()) | set(literal_markers())
        for marker in sorted(emitted):
            with self.subTest(marker=marker):
                hit = re.search(pat, marker + " SomeTest")
                self.assertIsNotNone(hit, "gate marker regex dropped %s" % marker)
                self.assertEqual(hit.group(0), marker + " SomeTest")

    def test_no_marker_is_in_both_lists(self):
        for marker in set(self.kinds.values()) | set(literal_markers()):
            with self.subTest(marker=marker):
                self.assertLessEqual(len(self.classes[marker]), 1, self.classes[marker])

    def test_baseline_and_gpu_evidence_markers_fail_the_gate(self):
        for marker in ("SKIP-NO-BASELINE", "SKIP-INCOMPATIBLE-BASELINE", "SKIP-READBACK", "SKIP-NO-BEFORE"):
            with self.subTest(marker=marker):
                self.assertEqual(self.classes[marker], ["gpu"])

    def test_gate_fails_on_no_gpu_and_requires_hardware_before_vstest(self):
        text = self.gate
        self.assertRegex(text, r"\$noGpu\.Count -gt 0[^\n]*Chain gate: FAILED[^\n]*exit 1")
        self.assertRegex(text, r"\$unknownMarkers\.Count -gt 0[^\n]*Chain gate: FAILED[^\n]*exit 1")
        self.assertIn('$env:VP_TEST_REQUIRE_HARDWARE = "1"', text)
        self.assertLess(text.index('$env:VP_TEST_REQUIRE_HARDWARE = "1"'), text.index("& $vstest.FullName"),
                        "VP_TEST_REQUIRE_HARDWARE=1 must be set before vstest runs")

    def test_the_identity_tests_reference_dll_kinds_fail_the_gate(self):
        harness = read(HARNESS)
        problem_code = strip_comments_and_strings(function_body(self.prereq, "std::string BaselineRendererProblem("))
        helper_kinds = set(re.findall(r"Kind::(\w+)", problem_code))
        self.assertTrue(helper_kinds, "no Kind:: found in BaselineRendererProblem")
        # Pin that BaselineRendererOrSkip forwards the out-param `kind` from BaselineRendererProblem straight to RequireOrSkip.
        wrapper_code = strip_comments_and_strings(function_body(self.prereq, "bool BaselineRendererOrSkip("))
        prob_call = re.search(r"\bBaselineRendererProblem\s*\([^;]*,\s*(\w+)\s*\)", wrapper_code)
        self.assertIsNotNone(prob_call, "BaselineRendererOrSkip must call BaselineRendererProblem(..., kind)")
        kind_var = prob_call.group(1)
        self.assertRegex(wrapper_code, r"\bRequireOrSkip\s*\(\s*" + re.escape(kind_var) + r"\s*,",
                         "BaselineRendererOrSkip must forward kind from BaselineRendererProblem to RequireOrSkip")
        for name in IDENTITY_TESTS:
            with self.subTest(test=name):
                body_code = strip_comments_and_strings(method_body(harness, name))
                kinds = set(re.findall(r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::(\w+)", body_code))
                if "BaselineRendererOrSkip(" in body_code:
                    kinds |= helper_kinds
                self.assertTrue(kinds, "no reference-DLL prerequisite found in %s" % name)
                for kind in sorted(kinds):
                    marker = self.kinds.get(kind, "?")
                    self.assertEqual(self.classes.get(marker), ["gpu"],
                                    "%s: Kind::%s logs %s, which the gate does not fail on" % (name, kind, marker))

    def test_the_gate_passes_the_bill_renderer_and_prints_the_hashes(self):
        text = self.gate
        m = re.search(r'\[string\]\$BillRendererDll\s*=\s*"([^"]*)"', text)
        self.assertIsNotNone(m, "-BillRendererDll parameter")
        self.assertEqual(m.group(1).lower(), BILL_DEFAULT.lower())
        m = re.search(r'\[string\]\$BaselineRendererDll\s*=\s*"([^"]*)"', text)
        self.assertIsNotNone(m, "-BaselineRendererDll parameter")
        self.assertTrue(m.group(1), "-BaselineRendererDll has a default")
        self.assertIn('"VP_TEST_BILL_RENDERER_DLL", $BillRendererDll', text)
        saved = re.search(r'foreach \(\$k in ([^)]*)\)\s*\{\s*\r?\n\s*\$saved\[\$k\]', text)
        self.assertIsNotNone(saved)
        for var in ("VP_TEST_BILL_RENDERER_DLL", "VP_TEST_BASELINE_RENDERER_DLL"):
            self.assertIn('"%s"' % var, saved.group(1), "%s saved and restored" % var)
        self.assertIn("Get-FileHash -Algorithm SHA256", text)
        self.assertLess(text.index('"VP_TEST_BILL_RENDERER_DLL", $BillRendererDll'), text.index("& $vstest.FullName"),
                        "set before the vstest run")


# P6-HARNESS-TESTS S5: the soak marker Phase12b / Phase13 log through CheckSoakOptInOrSkip (VirtualHdmiExhaustiveSoakTests.cpp).
SOAK_MARKER = ("SKIP-SOAK-OPT-IN Phase13_SeededRandomizedMultiHourChaosSoak: set VP_SOAK_CHAOS=1 "
               "(requires explicit VP_SOAK_HOURS, VP_SOAK_RUNS, or VP_SOAK_RUN_INDEX) to run multi-hour soak")
SOAK_ENV = ("VP_SOAK_ENDURANCE", "VP_SOAK_CHAOS", "VP_TEST_REQUIRE_SOAK")


def _child_env(soak_env=None):
    """The child's environment: python on PATH, every VP_SOAK_* opt-in removed (the caller's shell cannot decide the
    outcome), then soak_env applied."""
    env = {k: v for k, v in os.environ.items() if k.upper() not in SOAK_ENV}
    env["PATH"] = os.path.dirname(os.path.abspath(sys.executable)) + os.pathsep + env.get("PATH", "")
    env.update(soak_env or {})
    return env


def evaluate_gate(stdout_text, switches=(), soak_env=None):
    """Run run_chain_gate.ps1 -EvaluateTrx on a one-result TRX (Passed, the given StdOut); no vstest, no GPU."""
    xml = (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
        "  <Results>\n"
        '    <UnitTestResult testName="Phase13_SeededRandomizedMultiHourChaosSoak" outcome="Passed">\n'
        "      <Output>\n"
        "        <StdOut>%s</StdOut>\n"
        "      </Output>\n"
        "    </UnitTestResult>\n"
        "  </Results>\n"
        "</TestRun>\n"
    ) % escape(stdout_text)
    with tempfile.NamedTemporaryFile(mode="w", suffix=".trx", delete=False, encoding="utf-8") as fh:
        fh.write(xml)
        trx_path = fh.name
    try:
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-EvaluateTrx", trx_path]
        cmd += list(switches)
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_child_env(soak_env))
        return p.returncode, p.stdout + p.stderr
    finally:
        os.remove(trx_path)


def evaluate_results(stdout_texts, gate=GATE, switches=()):
    """run_chain_gate.ps1 -EvaluateTrx on a TRX with one Passed result (Probe<i>) per StdOut text; (rc, output)."""
    results = "".join(
        '    <UnitTestResult testName="Probe%d" outcome="Passed">\n'
        "      <Output><StdOut>%s</StdOut></Output>\n"
        "    </UnitTestResult>\n" % (i, escape(text)) for i, text in enumerate(stdout_texts))
    xml = ('<?xml version="1.0" encoding="utf-8"?>\n'
           '<TestRun xmlns="http://microsoft.com/schemas/VisualStudio/TeamTest/2010">\n'
           "  <Results>\n" + results + "  </Results>\n</TestRun>\n")
    with tempfile.NamedTemporaryFile(mode="w", suffix=".sw-tools-markers.trx", delete=False, encoding="utf-8") as fh:
        fh.write(xml)
        trx_path = fh.name
    try:
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", gate, "-EvaluateTrx", trx_path]
        cmd += list(switches)
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_child_env())
        return p.returncode, p.stdout + p.stderr
    finally:
        os.remove(trx_path)


def classes_in(out, probe):
    """The CLASS_LINES labels whose line names exactly `probe` ("<SKIP-KIND> <name>") in the gate output."""
    lines = {line.strip() for line in out.splitlines()}
    return [label for label, prefix in CLASS_LINES if prefix + probe in lines]


def gate_classes(markers, gate=GATE):
    """{marker: [labels]} as the gate prints them for a passed test logging "<marker> Probe<i>: ..." (one gate run)."""
    ordered = sorted(set(markers))
    _rc, out = evaluate_results(["%s Probe%d: classification probe" % (m, i) for i, m in enumerate(ordered)], gate)
    return {m: classes_in(out, "%s Probe%d" % (m, i)) for i, m in enumerate(ordered)}


class SoakOptInMarkerFailsOnlyWhenTheSoakWasRequested(unittest.TestCase):
    """S5: SKIP-SOAK-OPT-IN was always "not run", and the Bench job's dedicated pattern (SKIP-OPT-IN *) does not match it,
    so a requested multi-hour soak that never ran still printed PASSED. Requested (-Soak, VP_SOAK_ENDURANCE=1 or
    VP_SOAK_CHAOS=1) it must fail the gate; not requested it stays a visible not-run line and does not fail.
    Old form caught: the c9a7edae8 gate (no requested-soak clause) exits 0 on every requested leg below."""

    TEST = "SKIP-SOAK-OPT-IN Phase13_SeededRandomizedMultiHourChaosSoak"
    NOT_RUN_LINE = "evidence not run (input absent / display or opt-in limited): " + TEST
    FAIL_LINE = "dedicated job evidence missing (skipped, fails the gate): " + TEST

    def test_the_marker_is_classified_not_run_and_not_gpu_evidence(self):
        self.assertEqual(gate_classes(["SKIP-SOAK-OPT-IN"])["SKIP-SOAK-OPT-IN"], ["not_run"])
        # The Bench job's own pattern does not cover it, which is why the gate needs the requested-soak clause.
        self.assertFalse(fnmatch.fnmatchcase("SKIP-SOAK-OPT-IN SOMETEST", "SKIP-OPT-IN *"))

    def test_not_requested_it_stays_a_visible_not_run(self):
        for switches in ((), ("-Bench",)):
            with self.subTest(switches=switches):
                rc, out = evaluate_gate(SOAK_MARKER, switches)
                self.assertEqual(rc, 0, out)
                self.assertIn(self.NOT_RUN_LINE, out)
                self.assertNotIn(self.FAIL_LINE, out)
                self.assertIn("Chain gate: PASSED", out)

    def test_an_opt_in_variable_other_than_1_does_not_request_the_soak(self):
        # CheckSoakOptInOrSkip opts in only on the exact value "1"; the gate must agree.
        for name in ("VP_SOAK_ENDURANCE", "VP_SOAK_CHAOS"):
            with self.subTest(var=name):
                rc, out = evaluate_gate(SOAK_MARKER, ("-Bench",), {name: "0"})
                self.assertEqual(rc, 0, out)
                self.assertNotIn(self.FAIL_LINE, out)

    def test_requested_it_fails_the_gate(self):
        legs = (
            ("-Soak switch", ("-Soak",), {}),
            ("VP_SOAK_ENDURANCE=1", ("-Bench",), {"VP_SOAK_ENDURANCE": "1"}),
            ("VP_SOAK_CHAOS=1", ("-Bench",), {"VP_SOAK_CHAOS": "1"}),
            ("VP_SOAK_CHAOS=1 without -Bench", (), {"VP_SOAK_CHAOS": "1"}),
        )
        for label, switches, soak_env in legs:
            with self.subTest(leg=label):
                rc, out = evaluate_gate(SOAK_MARKER, switches, soak_env)
                self.assertEqual(rc, 1, out)
                self.assertIn(self.FAIL_LINE, out)
                self.assertIn("Chain gate: FAILED", out)
                self.assertNotIn("Chain gate: PASSED", out)

    def test_negative_control_a_requested_soak_that_ran_passes(self):
        # The failure comes from the marker, not from the switch or the variables: the same requests with a soak that
        # actually ran (no SKIP marker) pass.
        for switches, soak_env in ((("-Soak",), {}), (("-Bench",), {"VP_SOAK_CHAOS": "1"})):
            with self.subTest(switches=switches, env=soak_env):
                rc, out = evaluate_gate("Phase 13 chaos soak: 12 runs, 0 faults", switches, soak_env)
                self.assertEqual(rc, 0, out)
                self.assertIn("Chain gate: PASSED", out)

    def test_the_soak_switch_selects_the_bench_job(self):
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", GATE, "-PrintFilter", "-NoHarness",
               "-Names", "X", "-Soak"]
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=_child_env())
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        lines = [ln.strip() for ln in p.stdout.splitlines() if ln.strip()]
        self.assertIn("Category=Bench", lines[0].split("|"))
        self.assertIn("env Bench: VP_TEST_BENCH=1;VP_TEST_REQUIRE_BENCH=1", lines)


class NamedSkipMarkersFromTheSharedList(unittest.TestCase):
    """SW-TOOLS T-14 / S07 P9 + P10. Base (e25669215) extracts free "SKIPPED <text>" lines and lists them as "evidence not
    run" through the "SKIPPED*" pattern, so any test could pass the gate by printing the word. And the gate's two marker
    lists and check_bespoke_skips.py's KNOWN_SKIP_MARKERS were separate copies that disagreed (the checker lacked
    SKIP-FORK-ONLY-PL0004 and SKIP-SOAK-OPT-IN). Contract: tools/skip_markers.json = {"markers": [{"name": "SKIP-<KIND>",
    "meaning": "..."}]} is the one list. The gate classifies only the named markers listed there; any other SKIP text,
    free "SKIPPED" included, fails the gate."""

    MARKER_FILE = os.path.join(_dir, "skip_markers.json")
    # Every marker either list held at e25669215: the gate's $gpuEvidence and $notRunKinds kinds (21, the "SKIPPED*" text
    # patterns excluded) and check_bespoke_skips.KNOWN_SKIP_MARKERS (19, all among the gate's). The shared list keeps them all.
    BASE_MARKERS = (
        "SKIP-NO-GPU", "SKIP-NO-HARDWARE", "SKIP-NO-BASELINE", "SKIP-INCOMPATIBLE-BASELINE", "SKIP-NO-PQ-OUTPUT",
        "SKIP-NO-ORIGINAL", "SKIP-NO-ENGINE", "SKIP-NO-CLIP", "SKIP-READBACK", "SKIP-NO-BEFORE",
        "SKIP-NO-CORPUS", "SKIP-NO-FOOTAGE", "SKIP-NO-LOOPBACK", "SKIP-NO-RECORDINGS", "SKIP-NO-METER", "SKIP-NO-PROJECTOR",
        "SKIP-OPT-IN", "SKIP-SOAK-OPT-IN", "SKIP-NO-DISPLAY-TIMING", "SKIP-FORK-ONLY-PL0004", "SKIP-PARKED-NETS",
    )
    NOT_RUN_LINE = dict(CLASS_LINES)["not_run"]
    UNCLASSIFIED_LINE = dict(CLASS_LINES)["unclassified"]

    @classmethod
    def listed_names(cls, path=None):
        with open(path or cls.MARKER_FILE, encoding="utf-8") as f:
            data = json.load(f)
        return [entry["name"] for entry in data["markers"]]

    @staticmethod
    def run_gate(stdout_lines, gate=GATE):
        return evaluate_results(stdout_lines, gate)

    @staticmethod
    def classes_of(out, probe):
        return classes_in(out, probe)

    def test_the_marker_file_has_the_contract_shape_and_every_base_marker(self):
        with open(self.MARKER_FILE, encoding="utf-8") as f:
            data = json.load(f)
        self.assertEqual(list(data), ["markers"])
        names = []
        for entry in data["markers"]:
            self.assertEqual(sorted(entry), ["meaning", "name"], entry)
            self.assertRegex(entry["name"], r"^SKIP-[A-Z0-9]+(?:-[A-Z0-9]+)*$")
            self.assertTrue(entry["meaning"].strip(), entry)
            names.append(entry["name"])
        self.assertEqual(len(names), len(set(names)), "duplicate marker names")
        self.assertEqual(sorted(set(self.BASE_MARKERS) - set(names)), [], "markers dropped from the shared list")

    def test_free_text_skipped_fails_the_gate(self):
        for text in ("SKIPPED foo", "SKIPPED: corpus missing", "Beta camera accuracy: SKIPPED pan_24p_1440"):
            with self.subTest(text=text):
                rc, out = self.run_gate([text])
                self.assertEqual(rc, 1, out)
                self.assertIn("Chain gate: FAILED", out)
                self.assertNotIn("Chain gate: PASSED", out)
                self.assertNotIn(self.NOT_RUN_LINE + "SKIPPED", out)

    def test_negative_control_the_same_run_without_the_skip_text_passes(self):
        rc, out = self.run_gate(["foo: 3 cases run"])
        self.assertEqual(rc, 0, out)
        self.assertIn("Chain gate: PASSED", out)

    def test_every_listed_marker_is_classified(self):
        names = self.listed_names()
        rc, out = self.run_gate(["%s Probe%d: reason" % (name, i) for i, name in enumerate(names)])
        for i, name in enumerate(names):
            with self.subTest(marker=name):
                self.assertEqual(len(self.classes_of(out, "%s Probe%d" % (name, i))), 1, out)
                self.assertNotIn(self.UNCLASSIFIED_LINE + "%s Probe%d" % (name, i), out)

    def test_a_named_not_run_marker_is_classified_and_passes(self):
        rc, out = self.run_gate(["SKIP-NO-CORPUS Probe0: no corpus on this rig"])
        self.assertEqual(rc, 0, out)
        self.assertIn(self.NOT_RUN_LINE + "SKIP-NO-CORPUS Probe0", out)
        self.assertIn("Chain gate: PASSED", out)

    def test_an_unlisted_marker_fails_the_gate(self):
        self.assertNotIn("SKIP-NOT-IN-THE-LIST", self.listed_names())
        rc, out = self.run_gate(["SKIP-NOT-IN-THE-LIST Probe0: invented"])
        self.assertEqual(rc, 1, out)
        self.assertIn(self.UNCLASSIFIED_LINE + "SKIP-NOT-IN-THE-LIST Probe0", out)
        self.assertIn("Chain gate: FAILED", out)

    def test_the_gate_takes_its_list_from_the_marker_file(self):
        # A copy of the gate next to an edited copy of the list: a marker added only to the file is classified, a
        # not-run marker removed only from the file becomes unclassified. A second hard-coded list would ignore both.
        names = self.listed_names()
        self.assertIn("SKIP-NO-CORPUS", names)
        with tempfile.TemporaryDirectory(prefix="sw-tools-gate-") as root:
            tools = os.path.join(root, "tools")
            os.makedirs(tools)
            shutil.copy2(GATE, tools)
            with open(self.MARKER_FILE, encoding="utf-8") as f:
                data = json.load(f)
            data["markers"] = [e for e in data["markers"] if e["name"] != "SKIP-NO-CORPUS"]
            data["markers"].append({"name": "SKIP-ZZ-PROBE-ONLY", "meaning": "test-only marker (SW-TOOLS shared-list probe)"})
            with open(os.path.join(tools, "skip_markers.json"), "w", encoding="utf-8", newline="\n") as f:
                json.dump(data, f, indent=2)
            gate = os.path.join(tools, os.path.basename(GATE))
            rc, out = self.run_gate(["SKIP-ZZ-PROBE-ONLY Probe0: listed only in the copy"], gate)
            self.assertIn(self.classes_of(out, "SKIP-ZZ-PROBE-ONLY Probe0"), (["gpu"], ["not_run"]), out)
            rc, out = self.run_gate(["SKIP-NO-CORPUS Probe0: removed from the copy"], gate)
            self.assertEqual(rc, 1, out)
            self.assertIn(self.UNCLASSIFIED_LINE + "SKIP-NO-CORPUS Probe0", out)


class FilterGraphCommentNamesTheMarkersItLogs(unittest.TestCase):
    """SW-TOOLS S07 S14: VPRendererFilterGraphTests.cpp's gate comment said a missing clip logs "SKIP-NO-CLIP <name>", but its
    GateOrSkip uses Kind::Footage (SKIP-NO-FOOTAGE). A stale marker in a comment also feeds literal_markers(), keeping a
    marker no test emits on the classified lists. Every SKIP-<KIND> its comments name must be one its code logs."""

    SOURCE = os.path.join(ROOT, "src", "VP-V", "tests", "suite", "VPRendererFilterGraphTests.cpp")

    def test_comment_markers_match_the_kinds_the_code_requires(self):
        text = read(self.SOURCE)
        code = strip_comments_and_strings(text)
        kinds = set(re.findall(r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::(\w+)", code))
        self.assertEqual(kinds, {"Gpu", "Footage"})
        logged = {kind_markers(read(PREREQ))[k] for k in kinds}
        comments = "\n".join(m.group(0) for m in re.finditer(r"//[^\n]*", text))
        named = set(re.findall(r"SKIP-[A-Z0-9]+(?:-[A-Z0-9]+)*", comments))
        self.assertTrue(named, "the gate comment names no marker")
        self.assertEqual(sorted(named - logged), [], "markers named in comments that the code never logs")


if __name__ == "__main__":
    unittest.main()
