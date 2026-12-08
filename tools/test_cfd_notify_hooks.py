# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D B round 3: the two notify hooks granted by HOOK-P3-CFD-SWEEP-NOTIFY (waiver-grants/HOOK-P3-CFD-SWEEP-NOTIFY.md).

refresh rate:       Bill's displayRefreshRate.Switch -> VpvHostAccess::OnRefreshSwitchDone (thunk, LvrHostThunk.inl)
                    -> OnRefreshSwitchDone(void*, inputHz, interlaced, switchWanted) (LvrHostAccess.inl)
                    -> SyncFallback(FallbackCatalog::RefreshRate(kept, contentHz, keptHz, ...)).
subtitle detection: Bill's 5 s subtitle window, after HIS TakeDiagnostics -> VpvHostAccess::OnSubtitleWorkerWindow(failed,
                    dropped, expired) -> SyncFallback(FallbackCatalog::SubtitleDetection(loss)).

The renderer cannot be built in-process in the test project (CallbackGateCoverageTests), so the decisions are read from
the production source and EVALUATED: the handler bodies are translated statement by statement (fail closed: anything
outside the small C++ subset they use refuses) and run on derived cases. Grant conditions are pinned as well: each thunk
returns on the Original pathway before forwarding (negative control: the VP-V path forwards), the Bill blocks equal the
Bill baseline c9a7edae8 once the // VPV-HOOK line is taken out (so Bill's counters and his 5 s log values are untouched),
the hook takes the counters by value, and nothing outside Bill's own line calls TakeDiagnostics.
RED on 953515e85: no hook, no handler.

Run: python -I tools/test_cfd_notify_hooks.py
"""
import importlib.util
import math
import os
import re
import subprocess
import unittest

_TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_TOOLS)


def _lib():
    p = os.path.join(_TOOLS, "compliance_lib.py")
    s = importlib.util.spec_from_file_location("compliance_lib", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


L = _lib()
BILL = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
ACCESS = "src/VP-V/host/LvrHostSettingsAndPathway.cpp"
REFRESH_QUERY = "src/VP-V/modules/output/presentation/MonitorRefreshQuery.cpp"
THUNK = "src/VP-V/host/LvrHostThunk.inl"
SEAM = "src/VP-V/host/VpvLvrSeam.h"
BILL_BASELINE = "c9a7edae8"   # the Bill baseline the compliance gates judge against (OPERATING-RULES rule 15)
REFRESH_ANCHOR = "displayRefreshRate.Switch(videoHwnd, *state, settings);"
SUBTITLE_ANCHOR = "if(subtitlePerfNow-subtitlePerfTick>=5000) {"


def read(rel):
    return L.read(os.path.join(ROOT, rel))


def function_body(text, head):
    """The comment-stripped {...} body of the first function whose header matches the regex head, or None."""
    stripped = L.strip_comments(text)
    m = re.search(head + r"[^;{]*\{", stripped)
    if not m:
        return None
    depth, i = 0, m.end() - 1
    for j in range(i, len(stripped)):
        if stripped[j] == "{":
            depth += 1
        elif stripped[j] == "}":
            depth -= 1
            if depth == 0:
                return stripped[i + 1:j]
    return None


def block_from(text, anchor):
    """The lines of the brace block opened on (or right after) the anchor line; None when the anchor is absent."""
    lines = text.replace("\r\n", "\n").split("\n")
    start = next((i for i, line in enumerate(lines) if anchor in line), None)
    if start is None:
        return None
    first = start
    while first > 0 and "{" not in lines[first]:
        first -= 1
    depth, out = 0, []
    for line in lines[first:]:
        out.append(line)
        depth += line.count("{") - line.count("}")
        if depth <= 0 and len(out) > 1:
            return out
    return None


def git_show(rev, rel):
    r = subprocess.run(["git", "-C", ROOT, "show", "%s:%s" % (rev, rel)], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        raise AssertionError("cannot read %s at %s (the Bill baseline must be present): %s" % (rel, rev, r.stderr.strip()[:200]))
    return r.stdout


# ---- a fail-closed reader for the handler bodies (declarations, if/return, ternaries, && || !, std::floor / fabs) ----
ALLOWED = re.compile(r"^[\w\s.+\-*/<>=()!,&|?:]*$")


def to_python(expr):
    if "!=" in expr or "==" in expr or not ALLOWED.match(expr):
        raise ValueError("outside the subset: " + expr)
    e = expr.replace("std::floor", "math.floor").replace("std::fabs", "abs").replace("std::isfinite", "math.isfinite")
    e = e.replace("::", ".")
    e = re.sub(r"\btrue\b", "True", e)
    e = re.sub(r"\bfalse\b", "False", e)
    e = e.replace("&&", " and ").replace("||", " or ")
    e = re.sub(r"!(?!=)", " not ", e)
    m = re.match(r"^\s*(.+?)\s*\?\s*(.+?)\s*:\s*(.+)$", e)
    if m:
        e = "((%s) if (%s) else (%s))" % (to_python_atom(m.group(2)), m.group(1), to_python(m.group(3)))
    return e


def to_python_atom(expr):
    return to_python(expr)


def translate(body, drops, calls):
    """Python source for a C++ handler body. drops: regexes of statements to leave out (the store lookup); calls: {cpp
    call regex: python replacement} for the host reads and the SyncFallback decision."""
    out = []
    for stmt in [s.strip() for s in re.split(r";", body) if s.strip()]:
        stmt = re.sub(r"\s+", " ", stmt)
        if any(re.search(d, stmt) for d in drops):
            continue
        for cpp, py in calls.items():
            stmt = re.sub(cpp, py, stmt)
        m = re.match(r"^if \((.+)\) return (.+)$", stmt)
        if m:
            out.append("if %s: return %s" % (to_python(m.group(1)), to_python(m.group(2))))
            continue
        m = re.match(r"^(?:const |constexpr )?(?:double|bool|auto|uint64_t|MonitorRefreshReading|FallbackCatalog::SubtitleLoss) (\w+) = (.+)$", stmt)
        if m:
            out.append("%s = %s" % (m.group(1), to_python(m.group(2))))
            continue
        m = re.match(r"^return (.+)$", stmt)
        if m:
            out.append("return " + to_python(m.group(1)))
            continue
        m = re.match(r"^DECIDE\((.+)\)$", stmt)
        if m:
            out.append("return (%s)" % m.group(1))
            continue
        raise ValueError("statement outside the subset: " + stmt)
    return out


def make_function(name, params, lines, extra=None):
    src = "def %s(%s):\n" % (name, ", ".join(params)) + "".join("    %s\n" % line for line in lines)
    scope = {"math": math, "__builtins__": {"abs": abs}}
    scope.update(extra or {})
    exec(compile(src, "<production:%s>" % name, "exec"), scope)
    return scope[name]


class MonitorRefreshReading:
    def __init__(self, hz=0.0, exact=False):
        self.hz = hz
        self.exact = exact


def refresh_law(access_text, query_text=None):
    """f(inputHz, interlaced, switchWanted, displayHz, exactSource=False) -> (engaged, contentHz, keptHz) from production."""
    if query_text is None:
        query_text = read(REFRESH_QUERY)
    matches = function_body(query_text, r"bool\s+RefreshRateMatches\s*\(\s*double\s+actualHz\s*,\s*double\s+targetHz\s*,\s*bool\s+exactSource\s*\)")
    handler = function_body(access_text, r"void\s+VpvHostAccess::OnRefreshSwitchDone\s*\(\s*void\s*\*\s*h\s*,")
    if matches is None or handler is None:
        return None
    rate_matches = make_function("RefreshRateMatches", ["actualHz", "targetHz", "exactSource"], translate(matches, [], {}))
    handler = re.sub(r"\{\s*std::lock_guard<std::mutex>\s+guard\(s->llPaceMutex\)\s*;\s*s->llPaceAnchor\s*=\s*ImplState::LowLatencyPaceAnchor\{\}\s*;\s*\}", "", handler)
    lines = translate(handler, [
        r"^if \( ?OriginalPathwayOf\s*\(\s*h\s*\) ?\) return$",
        r"FindImpl(?:Shared)?\s*\(",
        r"^if \( ?! ?s(?:\s*\|\|\s*s->pipelineSlots\.OriginalPathway\(\))? ?\) return$",
        r"InvalidateOutputDepthCache\s*\(",
        r"lowLatencyDiscontinuityPending",
        r"lastLowLatencyRepeatVsyncs",
    ], {
        r"MonitorExactRefreshHz\s*\(\s*s->videoHwnd\s*\)": "MonitorRefreshReading(monitorHz, monitorExact)",
        r"MonitorRefreshReading\s*\{\s*\}": "MonitorRefreshReading(0.0, False)",
        r"^s->SyncFallback\s*\(\s*FallbackCatalog\.?:?:?RefreshRate\s*\(([\w.]+)\s*,\s*([\w.]+)\s*,\s*([\w.]+)\s*,.*\)\s*\)$":
            r"DECIDE(\1, \2, \3)",
    })
    if not any(line.startswith("return (") for line in lines):
        return None
    return make_function(
        "OnRefreshSwitchDone",
        ["inputHz", "interlaced", "switchWanted", "monitorHz", "monitorExact=False"],
        lines,
        {"RefreshRateMatches": rate_matches, "MonitorRefreshReading": MonitorRefreshReading},
    )


class Loss:
    WorkerError = "WorkerError"
    JobsDropped = "JobsDropped"
    CueDropped = "CueDropped"
    none = "None"


def subtitle_law(access_text):
    handler = function_body(access_text, r"void\s+VpvHostAccess::OnSubtitleWorkerWindow\s*\(\s*void\s*\*\s*h\s*,")
    if handler is None:
        return None
    handler = handler.replace("FallbackCatalog::SubtitleLoss::None", "Loss.none")
    handler = handler.replace("FallbackCatalog::SubtitleLoss::", "Loss.")
    lines = translate(handler, [
        r"^if \( ?OriginalPathwayOf\s*\(\s*h\s*\) ?\) return$",
        r"FindImpl(?:Shared)?\s*\(",
        r"^if \( ?! ?s(?:\s*\|\|\s*s->pipelineSlots\.OriginalPathway\(\))? ?\) return$",
    ], {
        r"^s->SyncFallback\s*\(\s*FallbackCatalog::SubtitleDetection\s*\((\w+)\)\s*\)$": r"DECIDE(\1)",
    })
    if not any(line.startswith("return (") for line in lines):
        return None
    return make_function("OnSubtitleWorkerWindow", ["failed", "dropped", "expired"], lines, {"Loss": Loss})


class RefreshRateRowEngagesOnTheRealCondition(unittest.TestCase):
    """Engaged = a switch was asked for and the display was left at a rate that is not a whole multiple of the content
    rate (interlaced content counts fields). Cases are derived from the content/display ratio, never a rate list."""

    @classmethod
    def setUpClass(cls):
        cls.law = (refresh_law(read(ACCESS), read(REFRESH_QUERY)),)   # a tuple: a plain function attribute would bind as a method

    def engaged(self, input_hz, interlaced, wanted, display_hz, exact=False):
        self.assertIsNotNone(self.law[0], "OnRefreshSwitchDone / RefreshRateMatches not found or outside the readable subset")
        return bool(self.law[0](input_hz, interlaced, wanted, display_hz, exact)[0])

    def test_a_non_multiple_display_after_a_wanted_switch_engages(self):
        for content, display in ((24.0, 60.0), (25.0, 60.0), (30.0, 50.0), (23.976, 59.94), (50.0, 60.0)):
            ratio = display / content
            self.assertGreater(abs(ratio - round(ratio)), 0.02 * round(ratio), "case is a non-multiple by construction")
            self.assertTrue(self.engaged(content, False, True, display), (content, display))
            self.assertTrue(self.engaged(content, False, True, display, exact=True), (content, display, "exact"))

    def test_a_whole_multiple_releases(self):
        for content, display in ((24.0, 48.0), (24.0, 120.0), (25.0, 50.0), (30.0, 60.0), (23.976, 24.0), (59.94, 60.0)):
            self.assertFalse(self.engaged(content, False, True, display, exact=False), (content, display))
        for content, display in ((24.0, 48.0), (24.0, 120.0), (25.0, 50.0), (30.0, 60.0),
                                 (24000.0 / 1001.0, 48000.0 / 1001.0), (60000.0 / 1001.0, 60000.0 / 1001.0)):
            self.assertFalse(self.engaged(content, False, True, display, exact=True), (content, display, "exact"))
        # Exact DisplayConfig source rejects 1000/1001 NTSC partner mismatch (23.976 on 24.000, 59.94 on 60.000).
        self.assertTrue(self.engaged(24000.0 / 1001.0, False, True, 24.0, exact=True), "exact 23.976 on 24.000 engages")
        self.assertTrue(self.engaged(60000.0 / 1001.0, False, True, 60.0, exact=True), "exact 59.94 on 60.000 engages")

    def test_interlaced_content_counts_fields(self):
        self.assertFalse(self.engaged(29.97, True, True, 60.0), "59.94 fields on 60 Hz is a match")
        self.assertTrue(self.engaged(25.0, True, True, 60.0), "50 fields on 60 Hz is kept")
        self.assertTrue(self.engaged(29.97, False, True, 50.0), "progressive control: 29.97 on 50 is kept")

    def test_negative_controls_release(self):
        self.assertFalse(self.engaged(24.0, False, False, 60.0), "no switch asked for: nothing to claim")
        self.assertFalse(self.engaged(0.0, False, True, 60.0), "unknown input rate")
        self.assertFalse(self.engaged(24.0, False, True, 0.0), "unknown display rate")

    def test_the_row_carries_the_measured_rates(self):
        self.assertIsNotNone(self.law[0])
        engaged, content, kept = self.law[0](25.0, True, True, 60.0)
        self.assertTrue(engaged)
        self.assertEqual((content, kept), (50.0, 60.0))


class SubtitleRowEngagesOnTheRealCondition(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.law = (subtitle_law(read(ACCESS)),)

    def loss(self, failed, dropped, expired):
        self.assertIsNotNone(self.law[0], "OnSubtitleWorkerWindow not found or outside the readable subset")
        return self.law[0](failed, dropped, expired)

    def test_each_counter_engages_its_loss(self):
        self.assertEqual(self.loss(1, 0, 0), Loss.WorkerError)
        self.assertEqual(self.loss(0, 3, 0), Loss.JobsDropped)
        self.assertEqual(self.loss(0, 0, 2), Loss.CueDropped)

    def test_the_worst_loss_wins(self):
        self.assertEqual(self.loss(1, 5, 5), Loss.WorkerError)
        self.assertEqual(self.loss(0, 5, 5), Loss.JobsDropped)

    def test_negative_control_a_clean_window_releases(self):
        self.assertEqual(self.loss(0, 0, 0), Loss.none)


class GrantConditions(unittest.TestCase):
    HOOKS = (
        ("OnRefreshSwitchDone", r"void\s+VpvHostAccess::OnRefreshSwitchDone\s*\(\s*HostImpl\s*&\s*h\s*,"),
        ("OnSubtitleWorkerWindow", r"void\s+VpvHostAccess::OnSubtitleWorkerWindow\s*\(\s*HostImpl\s*&\s*h\s*,"),
    )

    @staticmethod
    def gate_then_forward(body, name):
        """True when the body returns on the Original pathway before anything else is called, and then forwards to the
        void* handler (the VP-V path)."""
        if body is None:
            return False
        stmts = [re.sub(r"\s+", " ", s).strip() for s in body.split(";") if s.strip()]
        gate = next((i for i, s in enumerate(stmts)
                     if re.search(r"if \( ?(OriginalPathwayOf\s*\(\s*h\s*\)|originalPathway) ?\) return$", s)), None)
        forward = next((i for i, s in enumerate(stmts) if re.match(r"^%s\s*\(\s*static_cast<void\s*\*>\(&h\)" % name, s)), None)
        if gate is None or forward is None or forward < gate:
            return False
        before = stmts[:gate]
        return all(re.fullmatch(r"const bool originalPathway = OriginalPathwayOf\s*\(\s*h\s*\)", s) for s in before)

    def test_each_hook_is_a_no_op_on_original_and_forwards_on_vp_v(self):
        text = read(THUNK)
        for name, head in self.HOOKS:
            self.assertTrue(self.gate_then_forward(function_body(text, head), name), name)

    def test_gate_reader_negative_controls(self):
        ok = "const bool originalPathway = OriginalPathwayOf(h); if (originalPathway) return; X(static_cast<void*>(&h), 1);"
        self.assertTrue(self.gate_then_forward(ok, "X"))
        self.assertFalse(self.gate_then_forward("X(static_cast<void*>(&h), 1); if (OriginalPathwayOf(h)) return;", "X"),
                         "forwarding before the gate is refused")
        self.assertFalse(self.gate_then_forward("Touch(h); if (OriginalPathwayOf(h)) return; X(static_cast<void*>(&h));", "X"),
                         "work before the gate is refused")
        self.assertFalse(self.gate_then_forward("if (OriginalPathwayOf(h)) return;", "X"), "a VP-V path that never forwards")

    def test_bill_blocks_are_the_baseline_plus_one_hook_line(self):
        now, base = read(BILL), git_show(BILL_BASELINE, BILL)
        for anchor, hook in ((REFRESH_ANCHOR, "VpvHostAccess::OnRefreshSwitchDone("),
                             (SUBTITLE_ANCHOR, "VpvHostAccess::OnSubtitleWorkerWindow(")):
            cur, ref = block_from(now, anchor), block_from(base, anchor)
            self.assertIsNotNone(ref, "baseline block for " + anchor)
            self.assertIsNotNone(cur, "current block for " + anchor)
            hooks = [line for line in cur if "// VPV-HOOK" in line]
            self.assertEqual(len([h for h in hooks if hook in h]), 1, "exactly one %s line in the block" % hook)
            self.assertEqual([line for line in cur if "// VPV-HOOK" not in line], ref, "Bill's lines are verbatim: " + anchor)

    def test_the_subtitle_hook_gets_a_copy_after_bills_take(self):
        block = block_from(read(BILL), SUBTITLE_ANCHOR)
        self.assertIsNotNone(block, "Bill's 5 s subtitle block")
        take = next((i for i, line in enumerate(block) if "TakeDiagnostics()" in line), None)
        hook = next((i for i, line in enumerate(block) if "OnSubtitleWorkerWindow(" in line), None)
        self.assertIsNotNone(take, "Bill's TakeDiagnostics line")
        self.assertIsNotNone(hook, "the subtitle notify hook line")
        self.assertGreater(hook, take, "the hook reads what Bill already took")
        self.assertRegex(block[take], r"const\s+auto\s+worker\s*=", "Bill's counters are a const local")
        self.assertRegex(block[hook], r"OnSubtitleWorkerWindow\(\*this,\s*worker\.failed,\s*worker\.dropped,\s*worker\.expired\)")
        seam = L.strip_comments(read(SEAM))
        decl = re.search(r"OnSubtitleWorkerWindow\s*\(\s*void\s*\*\s*h\s*,([^)]*)\)", seam)
        self.assertIsNotNone(decl)
        params = [p.strip() for p in decl.group(1).split(",")]
        self.assertEqual(params, ["uint64_t failed", "uint64_t dropped", "uint64_t expired"],
                         "by value, in Bill's field order: the hook cannot write Bill's counters")

    def test_nothing_but_bills_line_calls_take_diagnostics(self):
        callers = []
        for scan in ("src/VP-V", "src/VideoProcessor-Lib"):
            for dp, dn, fn in os.walk(os.path.join(ROOT, scan)):
                dn[:] = [d for d in dn if d not in ("tests", "x64", "3rdparty")]
                for f in fn:
                    if not f.endswith((".cpp", ".h", ".inl", ".hpp")) or f.endswith(("Tests.cpp", "Test.cpp")):
                        continue
                    rel = os.path.relpath(os.path.join(dp, f), ROOT).replace(os.sep, "/")
                    code = L.strip_comments(L.read(os.path.join(dp, f)))
                    for m in re.finditer(r"(?<![\w:])(\w+\s*(?:\.|->)\s*)?TakeDiagnostics\s*\(\s*\)", code):
                        if re.search(r"Diagnostics\s+TakeDiagnostics\s*\(\s*\)\s*\{", code[max(0, m.start() - 40):m.end() + 3]):
                            continue   # a definition
                        callers.append((rel, code[max(0, m.start() - 30):m.end()].strip()))
        expected = [c for c in callers if c[0] == BILL and "subtitleMeasurementWorker.TakeDiagnostics()" in c[1]]
        other = [c for c in callers if c not in expected and not (c[0].endswith("SubtitleMeasurementWorker.h")
                 and "m_scanner.TakeDiagnostics()" in c[1])]
        self.assertEqual(len(expected), 1, "Bill's one 5 s take")
        self.assertEqual(other, [], "nothing else may reset Bill's subtitle counters")


class ReaderNegativeControls(unittest.TestCase):
    def test_the_reader_refuses_code_outside_its_subset(self):
        with self.assertRaises(ValueError):
            translate("Foo(bar);", [], {})
        with self.assertRaises(ValueError):
            translate("const double x = a == b ? 1.0 : 2.0;", [], {})

    def test_a_wrong_refresh_law_is_caught(self):
        query = ("bool RefreshRateMatches(double actualHz, double targetHz, bool exactSource)\n{\n"
                 " if (!(actualHz > 0.0) || !(targetHz > 0.0) || !std::isfinite(actualHz) || !std::isfinite(targetHz))\n  return false;\n"
                 " const double ratio = actualHz / targetHz;\n"
                 " const double nearest = std::floor(ratio + 0.5);\n"
                 " if (!(nearest >= 1.0))\n  return false;\n"
                 " const double expectedHz = nearest * targetHz;\n"
                 " constexpr double kExactRelativeTolerance = 0.5 / 1001.0;\n"
                 " if (std::fabs(actualHz - expectedHz) <= kExactRelativeTolerance * expectedHz)\n  return true;\n"
                 " if (exactSource)\n  return false;\n"
                 " const double floored = std::floor(expectedHz);\n"
                 " const double rounded = std::floor(expectedHz + 0.5);\n"
                 " return std::fabs(actualHz - floored) <= 1e-6 || std::fabs(actualHz - rounded) <= 1e-6;\n}\n")
        good = ("void VpvHostAccess::OnRefreshSwitchDone(void* h, double inputHz, bool interlaced, bool switchWanted)\n{\n"
                " ImplState* s = VpvHostStore::FindImpl(h);\n if (!s)\n  return;\n"
                " const double contentHz = interlaced ? inputHz * 2.0 : inputHz;\n"
                " const MonitorRefreshReading kept = switchWanted ? MonitorExactRefreshHz(s->videoHwnd) : MonitorRefreshReading{};\n"
                " const bool mismatch = switchWanted && contentHz > 0.0 && kept.hz > 0.0 && !RefreshRateMatches(kept.hz, contentHz, kept.exact);\n"
                " s->SyncFallback(FallbackCatalog::RefreshRate(mismatch, contentHz, kept.hz, \"x\"));\n}\n")
        f = refresh_law(good, query)
        self.assertTrue(f(24.0, False, True, 60.0)[0])
        self.assertFalse(f(24.0, False, True, 48.0)[0])
        bad = refresh_law(good.replace("&& !RefreshRateMatches", "&& RefreshRateMatches"), query)
        self.assertFalse(bad(24.0, False, True, 60.0)[0], "an inverted law gives the opposite answer")
        self.assertTrue(f(25.0, True, True, 75.0)[0], "50 fields on 75 Hz is kept")
        fields = refresh_law(good.replace("inputHz * 2.0", "inputHz"), query)
        self.assertFalse(fields(25.0, True, True, 75.0)[0], "a law that ignores fields gives the opposite answer")


if __name__ == "__main__":
    unittest.main()
