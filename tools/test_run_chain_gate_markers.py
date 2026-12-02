# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""W6 fix A1 (tests-tools H1): the chain gate classifies every SKIP marker a test can emit, and the two identity tests'
missing-baseline markers fail the gate.

A skipped native test passes, so run_chain_gate.ps1 decides from the markers: $gpuEvidence fails the gate, $notRunKinds is
listed as not run. At W23 (e52e607db) the identity tests moved to Kind::Corpus (SKIP-NO-CORPUS, "not run"), so a missing
Bill baseline let the gate print PASSED. Static checks only (no vstest, no GPU):
  - every marker HardwarePrerequisites::KindMarker returns, and every literal "SKIP-<KIND> " / "SKIP-<KIND>:" marker in the
    test sources, matches a pattern of $gpuEvidence or $notRunKinds;
  - SKIP-NO-BASELINE and SKIP-INCOMPATIBLE-BASELINE are in $gpuEvidence;
  - the kinds OriginalPathwayByteIdenticalToBill and ByteIdenticalToTheR6BaselineWithThePlaceholdersOff use for their
    reference DLL have markers in $gpuEvidence;
  - the gate passes -BillRendererDll (default Bill's a591ad3b5 build) as VP_TEST_BILL_RENDERER_DLL, saves and restores
    it, and prints each reference DLL's sha256.
"""
import fnmatch
import os
import re
import unittest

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
BILL_DEFAULT = r"D:\codex\baselines\bill-a591ad3b5\vprenderer\VideoProcessorVPRenderer.dll"


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def gate_list(text, name):
    """The quoted patterns of `$name = @( ... )` in the gate."""
    m = re.search(r"^\$" + re.escape(name) + r"\s*=\s*@\((.*?)\)\s*$", text, re.S | re.M)
    if not m:
        raise AssertionError("$%s not found in run_chain_gate.ps1" % name)
    return re.findall(r'"([^"]+)"', m.group(1))


def matches(marker, patterns):
    """PowerShell -like (case-insensitive, * and ?) against the gate's normalised form '<marker> <name>'."""
    probe = (marker + " SomeTest").upper()
    return [p for p in patterns if fnmatch.fnmatchcase(probe, p.upper())]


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


def test_sources():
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
    for path in test_sources():
        for m in re.finditer(r'"(SKIP-[A-Z0-9-]*[A-Z0-9])[ :]', read(path)):
            found.setdefault(m.group(1), os.path.relpath(path, ROOT))
    return found


def test_method_body(harness, name):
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
    @classmethod
    def setUpClass(cls):
        cls.gate = read(GATE)
        cls.gpu = gate_list(cls.gate, "gpuEvidence")
        cls.not_run = gate_list(cls.gate, "notRunKinds")
        cls.prereq = read(PREREQ)
        cls.kinds = kind_markers(cls.prereq)

    def test_the_lists_and_kinds_parse(self):
        self.assertIn("SKIP-NO-GPU *", self.gpu)
        self.assertIn("SKIP-NO-CORPUS *", self.not_run)
        self.assertEqual(self.kinds.get("Gpu"), "SKIP-NO-GPU")
        self.assertEqual(self.kinds.get("Corpus"), "SKIP-NO-CORPUS")

    def test_every_marker_a_test_can_emit_is_classified(self):
        emitted = {m: "HardwarePrerequisites::KindMarker(Kind::%s)" % k for k, m in self.kinds.items()}
        for marker, where in literal_markers().items():
            emitted.setdefault(marker, where)
        self.assertGreater(len(emitted), 8)
        unclassified = sorted("%s (%s)" % (m, w) for m, w in emitted.items() if not matches(m, self.gpu + self.not_run))
        self.assertEqual(unclassified, [], "markers in neither $gpuEvidence nor $notRunKinds")

    def test_gate_marker_regex_matches_every_emitted_marker_including_digits(self):
        pat = gate_marker_regex(self.gate)
        # Regression pin: SKIP-FORK-ONLY-PL0004 contains digits and must match the gate's marker extraction regex.
        m = re.search(pat, "SKIP-FORK-ONLY-PL0004 SomeTest: beta host only")
        self.assertIsNotNone(m, "gate marker regex must match SKIP-FORK-ONLY-PL0004")
        self.assertEqual(m.group(0), "SKIP-FORK-ONLY-PL0004 SomeTest")
        self.assertTrue(matches("SKIP-FORK-ONLY-PL0004", self.not_run))
        emitted = set(self.kinds.values()) | set(literal_markers())
        for marker in sorted(emitted):
            with self.subTest(marker=marker):
                hit = re.search(pat, marker + " SomeTest")
                self.assertIsNotNone(hit, "gate marker regex dropped %s" % marker)
                self.assertEqual(hit.group(0), marker + " SomeTest")

    def test_no_marker_is_in_both_lists(self):
        for marker in set(self.kinds.values()) | set(literal_markers()):
            with self.subTest(marker=marker):
                self.assertFalse(matches(marker, self.gpu) and matches(marker, self.not_run))

    def test_baseline_and_gpu_evidence_markers_fail_the_gate(self):
        for marker in ("SKIP-NO-BASELINE", "SKIP-INCOMPATIBLE-BASELINE", "SKIP-READBACK", "SKIP-NO-BEFORE"):
            with self.subTest(marker=marker):
                self.assertIn(marker + " *", self.gpu)
                self.assertEqual(matches(marker, self.not_run), [])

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
                body_code = strip_comments_and_strings(test_method_body(harness, name))
                kinds = set(re.findall(r"RequireOrSkip\(\s*HardwarePrerequisites::Kind::(\w+)", body_code))
                if "BaselineRendererOrSkip(" in body_code:
                    kinds |= helper_kinds
                self.assertTrue(kinds, "no reference-DLL prerequisite found in %s" % name)
                for kind in sorted(kinds):
                    marker = self.kinds.get(kind, "?")
                    self.assertTrue(matches(marker, self.gpu),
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


if __name__ == "__main__":
    unittest.main()
