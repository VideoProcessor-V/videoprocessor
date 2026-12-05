# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P-BILL-3 (red contract): ten more Bill lines come back verbatim, each with a guarded VP-V addition (owner A1 12-05).

After P-BILL-3 every Bill line of these sites (Bill base 246353416) is byte-identical in its own file at its own site,
the ten register rows that covered them are gone from docs/audit/bill-line-edits.json, and the drift guard
tools/check_bill_lines_kept.py is clean:
  C1  LVR `const bool nativeRgbUpload = ...;`: Bill's 6 lines, a VP-V `IsRawRgbUpload(...) |` term before each arm
      (bitwise: both operands run, so Bill's GetAlphaNativeRgbLayout still fills nativeRgbLayout);
  C2  LVR Bill's 6-line temporalRenderer.Begin(...) statement, guarded by `if (!VpvHostAccess::BeginResolvedMotion(...))`;
  C3  LVR `const bool effectiveRepeatCadence=...;`: Bill's 3 lines, one VP-V `KeepsDisplayRepeat(...) &&` term inside;
  C4  LVR PrefillTargetLocked: Bill's body, a VP-V TryResolveQueueTarget early return before Bill's return;
  C5  DebugLog.h Log: Bill's `if (!sink && !GetLoggingEnabled()...)`, preceded by `if (!<observer>)`;
  C6  TemporalRenderer.h ProcessSource: Bill's cache-check if, preceded by a VP-V history-colour invalidation;
  C7  TemporalRenderer.h held branch: Bill's MatchesProcessedOutput if, preceded by the same invalidation;
  C8  TemporalRenderer.h Bill's Render untouched, only the historyColorOverride member added; VP-V callers use
      Vpv::TemporalHistoryColor::RenderWithHistoryColor (scope the override, then Bill's 5-argument Render);
  C9  LibplaceboPluginVideoRenderer.cpp and Directory.Build.targets: every line added to Bill's file is tagged.
plus the VP-V side the hooks call (VpvLvrSeam.h declarations; KeepsDisplayRepeat, TryResolveQueueTarget and
BeginResolvedMotion bodies), whose behaviour runs only inside the renderer DLL (no CPU export): their order-of-effects
contract is checked on the source here and their pixels by the Original-pathway identity matrix on the train.
Bill's text is read from git object 246353416 and the pre-change hook text from 33d4b71b8; a literal in this file is
only an anchor used to locate a site (or a name the spec fixes). The negative controls run check_bill_lines_kept.py on
fixture repositories (Bill's file as base, one site transplanted as the tip), the pattern of test_bill2_restored_lines.py.
Needs git on PATH: without it the tests error (never skip).
"""
import collections
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_dir)
SCRIPT = os.path.join(_dir, "check_bill_lines_kept.py")
BILL_BASE = "246353416"
OLD_REV = "33d4b71b8"   # the P-BILL-3 base: its hook text is the "edited in place" negative control
LVR = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
DEBUGLOG = "src/VideoProcessor-Lib/DebugLog.h"
TR = "src/VideoProcessor-Lib/vprenderer/TemporalRenderer.h"
PLUGIN = "src/VideoProcessor-Lib/vprenderer/LibplaceboPluginVideoRenderer.cpp"
TARGETS = "Directory.Build.targets"
HISTORY_COLOR = "src/VP-V/host/VpvTemporalHistoryColor.h"
REGISTER = "docs/audit/bill-line-edits.json"
HOST_DIR = "src/VP-V"
SEAM = "src/VP-V/host/VpvLvrSeam.h"
HOOK_TAG = "VPV-HOOK"
BEGIN_ASSERT_MESSAGE = "Bill changed TemporalRenderer::Begin: re-check VPV BeginResolvedMotion"


# ---------------------------------------------------------------- text helpers
def git_text(rev, path, cwd=ROOT):
    done = subprocess.run(["git", "show", "%s:%s" % (rev, path)], cwd=cwd, capture_output=True)
    if done.returncode != 0:
        raise AssertionError("git show %s:%s failed: %s" % (rev, path, done.stderr.decode("utf-8", "replace")))
    return done.stdout.decode("utf-8")


def lines_of(text):
    """Lines without their line ending (CRLF and LF trees compare equal)."""
    return [ln.rstrip("\r") for ln in text.replace("\r\n", "\n").split("\n")]


def read_work(path):
    with open(os.path.join(ROOT, *path.split("/")), encoding="utf-8", newline="") as fh:
        return lines_of(fh.read())


def code_only(line):
    """The line without string/char literals and // comments (enough for brace counting in these files)."""
    out, i, quote = [], 0, None
    while i < len(line):
        ch = line[i]
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = None
            i += 1
            continue
        if ch in "\"'":
            quote = ch
        elif line.startswith("//", i):
            break
        else:
            out.append(ch)
        i += 1
    return "".join(out)


def squeeze(text):
    """Code without comments, literals' quotes kept out, and without any whitespace (layout-free comparison)."""
    return "".join("".join(code_only(ln).split()) for ln in text) if isinstance(text, list) else \
        "".join(code_only(text).split())


def is_hook(line):
    return HOOK_TAG in line


def unique_index(lines, predicate, what, start=0):
    hits = [i for i in range(start, len(lines)) if predicate(lines[i])]
    if len(hits) != 1:
        raise AssertionError("%s: expected exactly one line, found %d" % (what, len(hits)))
    return hits[0]


def next_index(lines, predicate, what, start):
    for i in range(start, len(lines)):
        if predicate(lines[i]):
            return i
    raise AssertionError("%s: no line after %d" % (what, start + 1))


def block_end(lines, start):
    """Index of the line closing the first { at or after lines[start]."""
    depth, opened = 0, False
    for i in range(start, len(lines)):
        for ch in code_only(lines[i]):
            if ch == "{":
                depth, opened = depth + 1, True
            elif ch == "}":
                depth -= 1
                if opened and depth == 0:
                    return i
    raise AssertionError("no closing brace after line %d" % (start + 1))


def statement_end(lines, start):
    """Index of the line that ends the statement starting at lines[start] (first `;` outside comments)."""
    for i in range(start, len(lines)):
        if ";" in code_only(lines[i]):
            return i
    raise AssertionError("no statement end after line %d" % (start + 1))


def hooks_before(lines, at):
    """Index of the first of the contiguous hook-tagged lines that end right before lines[at] (at when none)."""
    i = at
    while i > 0 and is_hook(lines[i - 1]):
        i -= 1
    return i


def call_text(line, name):
    """The squeezed text of the call `name(...)` in line, through its matching parenthesis."""
    s = squeeze(line)
    at = s.index(name + "(")
    depth = 0
    for j in range(at + len(name), len(s)):
        if s[j] == "(":
            depth += 1
        elif s[j] == ")":
            depth -= 1
            if depth == 0:
                return s[at:j + 1]
    raise AssertionError("unbalanced call %s in %r" % (name, line))


# ---------------------------------------------------------------- site locators (work on Bill, 33d4b71b8 and the tree)
def _c1(lines):
    s = unique_index(lines, lambda x: "const bool nativeRgbUpload =" in x, "C1 nativeRgbUpload")
    return s, statement_end(lines, s)


def _c2(lines):
    epoch = unique_index(lines, lambda x: "const uint64_t temporalCaptureEpoch=" in x, "C2 temporalCaptureEpoch")
    s = statement_end(lines, epoch) + 1
    return s, statement_end(lines, s)


def _c3(lines):
    s = unique_index(lines, lambda x: "const bool effectiveRepeatCadence=" in x, "C3 effectiveRepeatCadence")
    return s, statement_end(lines, s)


def _c4(lines):
    s = unique_index(lines, lambda x: "PrefillTargetLocked() const" in x, "C4 PrefillTargetLocked")
    return s, block_end(lines, s)


def _c5(lines):
    sink = unique_index(lines, lambda x: "ExternalSink sink = GetExternalSink().load(" in x, "C5 sink load")
    s = sink + 1
    return s, next_index(lines, lambda x: code_only(x).strip() == "return;", "C5 return", s)


def _if_condition(anchor_text):
    def locate(lines):
        a = unique_index(lines, lambda x: anchor_text in x and not is_hook(x), anchor_text)
        return hooks_before(lines, a), next_index(lines, lambda x: code_only(x).rstrip().endswith("{"), anchor_text, a)
    return locate


def _c8(lines):
    a = unique_index(lines, lambda x: "bool Render(pl_renderer renderer," in x and not is_hook(x), "C8 Bill's Render")
    end = next_index(lines, lambda x: x.strip() == "lastSubmittedField=PL_FIELD_NONE;", "C8 Render body", a) - 1
    return hooks_before(lines, a), end


Site = collections.namedtuple("Site", "name path locate")
SITES = [
    Site("C1", LVR, _c1),
    Site("C2", LVR, _c2),
    Site("C3", LVR, _c3),
    Site("C4", LVR, _c4),
    Site("C5", DEBUGLOG, _c5),
    Site("C6", TR, _if_condition("if(cached.valid&&cached.epoch==epoch&&")),
    Site("C7", TR, _if_condition("if(output&&MatchesProcessedOutput(")),
    Site("C8", TR, _c8),
]
SITE = {s.name: s for s in SITES}


def region(lines, site):
    s, e = site.locate(lines)
    return lines[s:e + 1]


_cache = {}


def bill_lines(path):
    key = ("bill", path)
    if key not in _cache:
        _cache[key] = lines_of(git_text(BILL_BASE, path))
    return _cache[key]


def old_lines(path):
    key = ("old", path)
    if key not in _cache:
        _cache[key] = lines_of(git_text(OLD_REV, path))
    return _cache[key]


def old_register_rows():
    if "oldreg" not in _cache:
        _cache["oldreg"] = json.loads(git_text(OLD_REV, REGISTER))["entries"]
    return _cache["oldreg"]


def site_rows(site):
    """The 33d4b71b8 register rows that cover a Bill line of this site (what P-BILL-3 must delete)."""
    texts = region(bill_lines(site.path), site)
    return [r for r in old_register_rows() if r.get("file") == site.path and r.get("base_line") in texts]


def groups(rw):
    """rw split into runs: [('bill', [lines]) | ('hook', [lines])] in order."""
    out = []
    for ln in rw:
        kind = "hook" if is_hook(ln) else "bill"
        if out and out[-1][0] == kind:
            out[-1][1].append(ln)
        else:
            out.append((kind, [ln]))
    return out


def register_rows(path=os.path.join(ROOT, *REGISTER.split("/"))):
    with open(path, encoding="utf-8") as fh:
        doc = json.load(fh)
    return doc, doc["entries"]


def run_checker(root, register=None, base=None):
    cmd = [sys.executable, "-I", "-B", SCRIPT, "--root", root]
    if base:
        cmd += ["--base", base]
    if register:
        cmd += ["--register", register]
    done = subprocess.run(cmd, cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=900)
    return done.returncode, done.stdout + done.stderr


# ================================================================ (a) the rows and the gate on the real tree
class RegisterAndGate(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.doc, cls.rows = register_rows()
        cls.restored = {s.name: site_rows(s) for s in SITES}

    def test_a_each_site_had_rows_at_the_base(self):
        # Derivation of the "10 rows": every site's in-place edit was a registered row at 33d4b71b8.
        for name, rows in self.restored.items():
            self.assertTrue(rows, "%s: at %s a register row covers a Bill line of this site" % (name, OLD_REV))
        self.assertEqual(sum(len(r) for r in self.restored.values()), 10,
                         "the spec's ten rows: C1 x2, C2, C3, C4 x2, C5, C6, C7, C8")

    def test_a_register_is_the_base_register_minus_the_restored_rows(self):
        gone = collections.Counter((r["file"], r["base_line"]) for rows in self.restored.values() for r in rows)
        expected = collections.Counter((r["file"], r["base_line"]) for r in old_register_rows()) - gone
        actual = collections.Counter((r.get("file"), r.get("base_line")) for r in self.rows)
        self.assertEqual(actual, expected, "bill-line-edits.json must be the %s register without the ten rows "
                                           "of the restored Bill lines (and nothing else changed)" % OLD_REV)

    def test_a_restored_lines_not_registered(self):
        for name, rows in self.restored.items():
            for r in rows:
                hits = [x for x in self.rows if x.get("file") == r["file"] and x.get("base_line") == r["base_line"]]
                self.assertEqual(hits, [], "%s: Bill line %r must not be a register row" % (name, r["base_line"]))

    def test_a_checker_clean_on_tree(self):
        code, out = run_checker(ROOT)
        self.assertEqual(code, 0, "check_bill_lines_kept.py must exit 0 on the tree\n" + out)

    def test_a_checker_clean_without_rows_for_the_restored_lines(self):
        # The same gate with every row of the ten lines removed: clean only when the lines are back verbatim.
        texts = {(r["file"], r["base_line"]) for rows in self.restored.values() for r in rows}
        kept = [r for r in self.rows if (r.get("file"), r.get("base_line")) not in texts]
        tmp = tempfile.mkdtemp(prefix="vp-bill3-reg-")
        self.addCleanup(shutil.rmtree, tmp, True)
        reg = os.path.join(tmp, "bill-line-edits.json")
        doc = dict(self.doc)
        doc["entries"] = kept
        with open(reg, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(doc, fh, indent=1)
        code, out = run_checker(ROOT, register=reg)
        self.assertEqual(code, 0, "with no rows for the C1-C8 Bill lines the gate must still be clean "
                                  "(defect: a restored line is still edited in place)\n" + out)


# ================================================================ (b) every site: Bill verbatim + the A1 shape
class RestoredSitesInTree(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.work = {p: read_work(p) for p in (LVR, DEBUGLOG, TR)}

    def rb(self, name):
        return region(bill_lines(SITE[name].path), SITE[name])

    def rw(self, name):
        return region(self.work[SITE[name].path], SITE[name])

    def ro(self, name):
        return region(old_lines(SITE[name].path), SITE[name])

    def shape(self, name):
        """(Bill region, work region, work groups) after asserting the untagged lines ARE Bill's, in order."""
        rb, rw = self.rb(name), self.rw(name)
        self.assertEqual([ln for ln in rw if not is_hook(ln)], rb,
                         "%s: the untagged lines of the site must be Bill's lines, byte-identical and in order" % name)
        return rb, rw, groups(rw)

    def test_b_every_site_keeps_bill_verbatim(self):
        for site in SITES:
            with self.subTest(site=site.name):
                self.shape(site.name)

    def test_c1_raw_rgb_term_is_bitwise_or_before_each_arm(self):
        rb, rw, g = self.shape("C1")
        kinds = [k for k, _ in g]
        self.assertEqual(kinds, ["bill", "hook", "bill", "hook", "bill"], "C1: one VP-V group after Bill's first line "
                                                                          "and one after the true arm: %r" % kinds)
        self.assertEqual((g[0][1], g[2][1], g[4][1]), ([rb[0]], [rb[1]], rb[2:]), "C1: hooks sit before each arm")
        old_call = next(call_text(ln, "VpvHostAccess::IsRawRgbUpload") for ln in self.ro("C1")
                        if "IsRawRgbUpload(" in ln)
        for _, hook in (g[1], g[3]):
            code = squeeze(hook)
            self.assertIn(old_call, code, "C1: the VP-V term is today's call %s" % old_call)
            self.assertTrue(code.endswith("|") and not code.endswith("||"),
                            "C1: bitwise | (never ||: short-circuit would skip GetAlphaNativeRgbLayout): %r" % code)

    def test_c2_begin_guarded_by_begin_resolved_motion(self):
        rb, rw, g = self.shape("C2")
        self.assertEqual([k for k, _ in g], ["hook", "bill"], "C2: a VP-V guard directly before Bill's Begin")
        guard = squeeze(g[0][1])
        tail = squeeze(rb[4:])
        self.assertTrue(tail.endswith(");"), tail)
        self.assertTrue(guard.startswith("if(!VpvHostAccess::BeginResolvedMotion(*this,captureRateHz,state,"),
                        "C2: the guard is `if (!VpvHostAccess::BeginResolvedMotion(*this, captureRateHz, state, ...` "
                        "with Bill's statement as its body: %r" % guard)
        self.assertTrue(guard.endswith(tail[:-2] + "))"),
                        "C2: the guard passes Bill's own trailing Begin arguments %r" % tail[:-2])

    def test_c3_keeps_display_repeat_term_inside_bill_statement(self):
        rb, rw, g = self.shape("C3")
        self.assertEqual([k for k, _ in g], ["bill", "hook", "bill"], "C3: one VP-V group after Bill's first line")
        args = squeeze(rb[2])
        self.assertTrue(args.endswith(");"), args)
        expected = "VpvHostAccess::KeepsDisplayRepeat(*this," + args[:-2] + ")&&"
        self.assertEqual(squeeze(g[1][1]), expected, "C3: the VP-V term takes Bill's UseRepeatCadence arguments")
        self.assertFalse(any("VpSchedulesRefreshes" in ln for ln in rw),
                         "C3: VpSchedulesRefreshes moves into KeepsDisplayRepeat (no direct call at the site)")

    def test_c4_try_resolve_queue_target_returns_before_bill(self):
        rb, rw, g = self.shape("C4")
        self.assertEqual([k for k, _ in g], ["bill", "hook", "bill"], "C4: one VP-V group inside the body")
        self.assertEqual(squeeze(g[0][1]), squeeze(rb[:2]), "C4: the VP-V group opens the body")
        code = squeeze(g[1][1])
        self.assertIn("VpvHostAccess::TryResolveQueueTarget(*this,", code)
        self.assertIn("return", code, "C4: the VP-V group returns its resolved target")
        self.assertFalse(any(re.search(r"VpvHostAccess::ResolveQueueTarget\(", ln) for ln in self.work[LVR]),
                         "C4: the old ResolveQueueTarget(r, billTarget) wrap has no host caller left")

    def test_c5_observer_guard_before_bill_if(self):
        rb, rw, g = self.shape("C5")
        self.assertEqual([k for k, _ in g], ["hook", "bill"], "C5: VP-V lines, then Bill's if and return")
        names = [m.group(1) for m in (re.search(r"const auto (\w+) = Vpv::CrashLogObserver::Load\(\)", ln)
                                      for ln in g[0][1]) if m]
        self.assertEqual(len(names), 1, "C5: the observer is loaded once before Bill's if")
        self.assertEqual(squeeze(g[0][1][-1]), "if(!%s)" % names[0],
                         "C5: `if (!%s)` guards Bill's if directly (no else)" % names[0])
        notify = [ln for ln in old_lines(DEBUGLOG) if "CrashLogObserver::Notify(" in ln]
        self.assertEqual(len(notify), 1)
        self.assertIn(notify[0], self.work[DEBUGLOG], "C5: the Notify hook stays as it is")

    def _invalidation(self, name, owner_expr_line_key):
        rb, rw, g = self.shape(name)
        self.assertEqual([k for k, _ in g], ["hook", "bill"], "%s: one VP-V line directly before Bill's if" % name)
        self.assertEqual(len(g[0][1]), 1, "%s: a single VP-V line" % name)
        old = [ln for ln in self.ro(name) if owner_expr_line_key in ln and is_hook(ln)]
        self.assertEqual(len(old), 1, "%s: at %s the Matches term was edited into Bill's if" % (name, OLD_REV))
        expr = call_text(old[0], old[0].strip().split("(")[0])
        return rb, expr, squeeze(g[0][1][0])

    def test_c6_process_source_cache_invalidated_before_bill_if(self):
        rb, expr, hook = self._invalidation("C6", "vpColor.Matches(")
        bill = bill_lines(TR)
        a = unique_index(bill, lambda x: x == rb[0], "C6 Bill if")
        reset = next(x for x in bill[block_end(bill, a) + 1:] if x.strip())
        self.assertEqual(hook, "if(!" + expr + ")" + squeeze(reset),
                         "C6: a cache miss on the history colour clears the entry as Bill's own next line does")

    def test_c7_held_entry_invalidated_before_bill_if(self):
        rb, expr, hook = self._invalidation("C7", "vpColor.Matches(")
        owner = expr.split("->vpColor")[0]
        self.assertEqual(hook, "if(!" + expr + ")" + owner + "->valid=false;",
                         "C7: a history-colour mismatch marks the held entry invalid (Bill then reprocesses)")

    def test_c8_member_only_and_bill_render_untouched(self):
        # Contract (integrator, 12-05 revision): no Render overload in TemporalRenderer.h; the only addition at the
        # site is the historyColorOverride member; VP-V callers go through Vpv::TemporalHistoryColor::
        # RenderWithHistoryColor (test_c8_helper_scopes_the_override_around_bill_render).
        rb, rw, g = self.shape("C8")
        self.assertEqual([k for k, _ in g], ["hook", "bill"], "C8: the VP-V member line, then Bill's Render")
        member = [ln for ln in self.ro("C8") if "historyColorOverride" in ln and "=" in ln and "MakeScope" not in ln]
        self.assertEqual(len(member), 1)
        self.assertEqual(g[0][1], member, "C8: the historyColorOverride member line is the only VP-V line at the site")
        bill = bill_lines(TR)
        work = self.work[TR]
        b = unique_index(bill, lambda x: x == rb[0], "C8 Bill Render")
        w = unique_index(work, lambda x: x == rb[0], "C8 work Render")
        self.assertEqual(work[w:block_end(work, w) + 1], bill[b:block_end(bill, b) + 1],
                         "C8: Bill's Render is byte-identical, no hook inside (the MakeScope line leaves it)")
        overloads = [ln for ln in work if is_hook(ln) and re.search(r"\bbool\s+Render\(", ln)]
        self.assertEqual(overloads, [], "C8: no VP-V Render overload in TemporalRenderer.h")

    def test_c8_helper_scopes_the_override_around_bill_render(self):
        with open(os.path.join(ROOT, *HISTORY_COLOR.split("/")), encoding="utf-8") as fh:
            lines = lines_of(fh.read())
        at = unique_index(lines, lambda x: "RenderWithHistoryColor(" in x, "RenderWithHistoryColor definition")
        start = at - 1 if "template" in lines[at - 1] else at
        code = squeeze(lines[start:block_end(lines, at) + 1])
        # Bill's Render parameters (from git), with epoch's default dropped, after the renderer object, then the colour.
        sig_bill = squeeze(region(bill_lines(TR), SITE["C8"]))
        self.assertIn("uint64_tepoch=0){", sig_bill)
        params = sig_bill[len("boolRender("):sig_bill.index("uint64_tepoch=0){")] + "uint64_tepoch,"
        m = re.match(r"template<class(\w+)>inlineboolRenderWithHistoryColor\(\1&(\w+),%sconstpl_color_space\*(\w+)\)\{"
                     % re.escape(params), code)
        self.assertTrue(m, "C8 helper: template<class T> inline bool RenderWithHistoryColor(T& t, <Bill's Render "
                           "parameters, epoch without default>, const pl_color_space* historyColor): %r" % code[:300])
        t, color = m.group(2), m.group(3)
        scope = code.index("MakeScope(%s.historyColorOverride,%s)" % (t, color))
        call = code.index("return%s.Render(renderer,source,target,params,epoch);" % t)
        self.assertLess(scope, call, "C8 helper: the override is scoped before Bill's 5-argument Render runs")


# ================================================================ (c) the VP-V side the hooks call
def vpv_sources():
    """(path, text) of every non-test VP-V source file."""
    for path in glob.glob(os.path.join(ROOT, "src", "VP-V", "**", "*.*"), recursive=True):
        if path.endswith((".inl", ".h", ".cpp")) and os.sep + "tests" + os.sep not in path:
            with open(path, encoding="utf-8", errors="replace") as fh:
                yield path, fh.read()


def host_definition(name):
    """(path, lines, start, end) of the definition of VpvHostAccess::<name> that holds the Original gate.

    A thin thunk overload (LvrHostThunk.inl style) may exist beside it; the gated body is the one that is judged."""
    pat = re.compile(r"^[A-Za-z_][\w:<>]*\s+VpvHostAccess::%s\(" % name)
    hits = []
    for path, text in vpv_sources():
        lines = lines_of(text)
        for i, ln in enumerate(lines):
            if pat.match(ln):
                end = block_end(lines, i)
                if "OriginalPathwayOf(" in squeeze(lines[i:end + 1]):
                    hits.append((path, lines, i, end))
    if len(hits) != 1:
        raise AssertionError("VpvHostAccess::%s: expected one gated definition under src/VP-V, found %d" % (
            name, len(hits)))
    return hits[0]


def ordered(test, code, tokens, what):
    at = -1
    for t in tokens:
        nxt = code.find(t, at + 1)
        test.assertGreater(nxt, at, "%s: %r must follow the previous step %r" % (what, t, tokens))
        at = nxt


def resolved_helper_body(name):
    """Squeezed body of the gated VpvHostAccess::<name> definition, or None."""
    try:
        _, lines, s, e = host_definition(name)
    except AssertionError:
        return None
    return squeeze(lines[s:e + 1])


def _first_after(code, token, start):
    at = code.find(token, start)
    return at if at >= 0 else None


def begin_resolved_motion_problem(code, helper_body):
    """None when BeginResolvedMotion's squeezed body meets the C2 contract, else the reason.

    Original exit (return false) first; then the resolved-settings check, either inline (hasResolvedMotionSettings
    ... return false) or through `if(!Helper(r,V))returnfalse;` where Helper's own body has the Original exit, then
    the hasResolvedMotionSettings exit, then fills its out parameter from resolvedMotionSettings before `return true`;
    then temporalRenderer.Begin with those resolved settings as its first argument; then return true."""
    gate = _first_after(code, "OriginalPathwayOf(", 0)
    if gate is None:
        return "no Original gate"
    exit_ = _first_after(code, "returnfalse;", gate)
    begin = _first_after(code, "temporalRenderer.Begin(", 0)
    if exit_ is None or begin is None or begin < exit_:
        return "the Original exit (return false) must precede temporalRenderer.Begin"
    window = code[exit_:begin]
    inline = re.search(r"hasResolvedMotionSettings\)*returnfalse;", window)
    call = re.search(r"if\(!(?:VpvHostAccess::)?(\w+)\(\w+,(\w+)\)\)returnfalse;", window)
    if inline:
        if not re.match(r"temporalRenderer\.Begin\(\w+->resolvedMotionSettings,captureRateHz,", code[begin:]):
            return "Begin must take the resolved settings (->resolvedMotionSettings) as its first argument"
    elif call:
        name, var = call.group(1), call.group(2)
        body = helper_body(name)
        if body is None:
            return "helper %s has no gated VpvHostAccess definition" % name
        out = re.search(r"\(constLibplaceboVideoRenderer&\w+,MotionConfig::Settings&(\w+)\)\{", body)
        if not out:
            return "helper %s must be (const LibplaceboVideoRenderer&, MotionConfig::Settings& out)" % name
        steps = ["OriginalPathwayOf(", "returnfalse;", "hasResolvedMotionSettings", "returnfalse;",
                 "%s=" % out.group(1), "returntrue;"]
        at = 0
        for t in steps:
            nxt = body.find(t, at)
            if nxt < 0:
                return "helper %s: %r missing or out of order (%r)" % (name, t, steps)
            at = nxt + len(t)
        fill = body[body.find("%s=" % out.group(1)):]
        if not re.match(r"%s=\w+->resolvedMotionSettings;" % re.escape(out.group(1)), fill):
            return "helper %s must fill %s from resolvedMotionSettings" % (name, out.group(1))
        if not code[begin:].startswith("temporalRenderer.Begin(%s,captureRateHz," % var):
            return "Begin must take %s (filled by %s) as its first argument" % (var, name)
    else:
        return "no resolved-settings check between the Original exit and Begin"
    if _first_after(code, "returntrue;", begin) is None:
        return "return true after Begin"
    return None


def split_args(text):
    """Top-level comma split of a squeezed argument list (no surrounding parentheses; () and [] nest)."""
    out, depth, cur = [], 0, ""
    for ch in text:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    out.append(cur)
    return out


def call_args(code, name):
    """Squeezed argument list of the first call `name(...)` in squeezed code, split at top level."""
    at = code.index(name + "(") + len(name) + 1
    depth = 1
    for j in range(at, len(code)):
        if code[j] == "(":
            depth += 1
        elif code[j] == ")":
            depth -= 1
            if depth == 0:
                return split_args(code[at:j])
    raise AssertionError("unbalanced call %s" % name)


def raw_param_names(lines):
    """Parameter names of the definition starting at lines[0] (whitespace kept, so `uint64_t epoch` -> epoch)."""
    text = " ".join(code_only(ln) for ln in lines)
    inner = text[text.index("(") + 1:text.index("{")]
    inner = inner[:inner.rindex(")")]
    return [re.search(r"(\w+)\s*$", p).group(1) for p in inner.split(",") if p.strip()]


def begin_argument_mismatches(bill_begin_args, guard_args, params, body):
    """[(index, vpv_expr, bill_expr)] for every Begin argument after the motion settings that does not reproduce Bill's.

    BeginResolvedMotion's own Begin arguments are expanded back to the host's expressions: a local
    (`const T x = expr;`) becomes its initializer, a parameter becomes the guard's argument at the same position, and
    the renderer parameter bound to `*this` drops its `r.` prefix. The result must equal Bill's argument token for
    token (whitespace-free); argument 0 is the resolved motion settings, the one intended difference."""
    if len(params) != len(guard_args):
        return [(-1, "%d parameters" % len(params), "%d guard arguments" % len(guard_args))]
    bind = dict(zip(params, guard_args))
    locals_ = dict(re.findall(r"const(?:bool|int|auto|double|uint64_t|size_t)(\w+)=([^;]+);", body))
    vpv = call_args(body, "temporalRenderer.Begin")
    if len(vpv) != len(bill_begin_args):
        return [(-1, "%d Begin arguments" % len(vpv), "Bill's %d" % len(bill_begin_args))]
    bad = []
    for i in range(1, len(vpv)):
        expr = locals_.get(vpv[i], vpv[i])
        for name, arg in bind.items():
            if arg == "*this":
                expr = re.sub(r"\b%s\." % re.escape(name), "", expr)
                expr = re.sub(r"\b%s\b" % re.escape(name), "*this", expr)
            else:
                expr = re.sub(r"(?<![\w.>])%s\b" % re.escape(name), lambda _m, a=arg: a, expr)
        if expr != bill_begin_args[i]:
            bad.append((i, expr, bill_begin_args[i]))
    return bad


class VpvSideContract(unittest.TestCase):

    def test_seam_declares_the_three_entry_points(self):
        with open(os.path.join(ROOT, *SEAM.split("/")), encoding="utf-8") as fh:
            seam = squeeze(lines_of(fh.read()))
        for name, pattern in (
                ("TryResolveQueueTarget", r"staticboolTryResolveQueueTarget\(constLibplaceboVideoRenderer&\w*,size_t&\w*\);"),
                ("KeepsDisplayRepeat", r"staticboolKeepsDisplayRepeat\((?:const)?LibplaceboVideoRenderer&\w*,bool\w*,bool\w*\);"),
                ("BeginResolvedMotion", r"staticboolBeginResolvedMotion\(")):
            self.assertTrue(re.search(pattern, seam), "VpvLvrSeam.h declares VpvHostAccess::%s (spec signature)" % name)

    def test_keeps_display_repeat_order_of_effects(self):
        _, lines, s, e = host_definition("KeepsDisplayRepeat")
        code = squeeze(lines[s:e + 1])
        # Original -> true; every-vsync not requested (or mixing) -> true BEFORE VpSchedulesRefreshes can engage or
        # release the "display repeat" fallback; else the negation of VpSchedulesRefreshes.
        ordered(self, code, ["OriginalPathwayOf(", "returntrue;", "UseRepeatCadence(", "returntrue;",
                             "VpSchedulesRefreshes("], "KeepsDisplayRepeat")
        gate = code.index("returntrue;", code.index("UseRepeatCadence("))
        self.assertGreater(code.index("VpSchedulesRefreshes("), gate,
                           "KeepsDisplayRepeat: no VpSchedulesRefreshes call before the every-vsync early return")
        self.assertRegex(code, r"return!(?:VpvHostAccess::)?VpSchedulesRefreshes\(")
        self.assertNotIn("EngageFallback", code, "KeepsDisplayRepeat: the fallback notice stays in VpSchedulesRefreshes")

    def test_vp_schedules_refreshes_only_from_keeps_display_repeat(self):
        lvr = read_work(LVR)
        self.assertFalse(any("VpSchedulesRefreshes" in ln for ln in lvr), "no host call of VpSchedulesRefreshes left")

    def test_try_resolve_queue_target_order_of_effects(self):
        path, lines, s, e = host_definition("TryResolveQueueTarget")
        code = squeeze(lines[s:e + 1])
        ordered(self, code, ["OriginalPathwayOf(", "returnfalse;", "PrefillTargetLocked()",
                             "RendererExtension::ResolveQueueTarget(&", "returntrue;"], "TryResolveQueueTarget")
        for field in ("m_frameQueueDesiredDepth", "m_frameQueueMaxSize"):
            self.assertIn(field, code, "TryResolveQueueTarget: QueueTargetContext filled as today (%s)" % field)
        with open(path, encoding="utf-8") as fh:
            self.assertIn("thread_local", fh.read(), "TryResolveQueueTarget: a thread_local re-entry flag")

    def test_begin_resolved_motion_order_of_effects(self):
        _, lines, s, e = host_definition("BeginResolvedMotion")
        code = squeeze(lines[s:e + 1])
        problem = begin_resolved_motion_problem(code, resolved_helper_body)
        self.assertIsNone(problem, "BeginResolvedMotion: %s" % problem)
        bill = bill_lines(LVR)
        rb = region(bill, SITE["C2"])
        self.assertIn(squeeze(rb[1])[:-1], code, "BeginResolvedMotion: Bill's display-refresh argument")
        for arg in (rb[2], rb[3]):
            self.assertIn(squeeze(arg)[:-1], code, "BeginResolvedMotion: interlaced/order exactly as Bill's argument")

    def test_begin_resolved_motion_negative_controls(self):
        gate = "constboolo=OriginalPathwayOf(r);if(o)returnfalse;"
        begin = "r.m_impl->temporalRenderer.Begin(%s,captureRateHz,x);returntrue;"
        inline = gate + "constImplState*s=F(r);if(!s||!s->hasResolvedMotionSettings)returnfalse;" + \
            begin % "s->resolvedMotionSettings"
        helper = gate + "MotionConfig::Settingsresolved;if(!TryResolved(r,resolved))returnfalse;" + begin % "resolved"
        good = "boolVpvHostAccess::TryResolved(constLibplaceboVideoRenderer&r,MotionConfig::Settings&out){" + gate + \
            "constImplState*s=F(r);if(!s||!s->hasResolvedMotionSettings)returnfalse;" + \
            "out=s->resolvedMotionSettings;returntrue;}"
        bodies = {"TryResolved": good}
        self.assertIsNone(begin_resolved_motion_problem(inline, bodies.get), "control: the inline form passes")
        self.assertIsNone(begin_resolved_motion_problem(helper, bodies.get), "control: the helper form passes")
        self.assertIsNotNone(begin_resolved_motion_problem(helper.replace(gate, ""), bodies.get),
                             "no Original exit before Begin is caught")
        self.assertIsNotNone(begin_resolved_motion_problem(inline.replace("hasResolvedMotionSettings", "valid"),
                                                           bodies.get), "no resolved-settings check is caught")
        self.assertIsNotNone(begin_resolved_motion_problem(helper.replace("Begin(resolved,", "Begin(billMotion,"),
                                                           bodies.get), "Begin without the resolved settings is caught")
        for broken, why in ((good.replace("if(o)returnfalse;", ""), "a helper without the Original gate"),
                            (good.replace("||!s->hasResolvedMotionSettings", ""), "a helper without the resolved check"),
                            (good.replace("out=s->resolvedMotionSettings;", ""), "a helper that does not fill out")):
            self.assertIsNotNone(begin_resolved_motion_problem(helper, {"TryResolved": broken}.get),
                                 "%s is caught" % why)
        self.assertIsNotNone(begin_resolved_motion_problem(helper, {}.get), "an unknown helper is caught")

    def begin_argument_inputs(self):
        bill = squeeze(region(bill_lines(LVR), SITE["C2"]))
        bill_args = call_args(bill, "temporalRenderer.Begin")
        rw = region(read_work(LVR), SITE["C2"])
        guard = squeeze([ln for ln in rw if is_hook(ln)])
        self.assertIn("BeginResolvedMotion(", guard, "C2: the LVR guard calls BeginResolvedMotion")
        guard_args = call_args(guard, "BeginResolvedMotion")
        _, lines, s, e = host_definition("BeginResolvedMotion")
        code = squeeze(lines[s:e + 1])
        brace = code.index("{")
        return bill_args, guard_args, raw_param_names(lines[s:e + 1]), code[brace + 1:-1]

    def test_begin_resolved_motion_copies_every_bill_argument(self):
        # R4: every argument BeginResolvedMotion hands to Begin, the tail included (epoch, sequence, pts,
        # discontinuity, subtitle composition, cadence repeat), traced back through its parameters to the guard's
        # arguments in LVR.cpp, equals Bill's Begin argument token for token (Bill's text read from git).
        bill_args, guard_args, params, body = self.begin_argument_inputs()
        self.assertEqual(len(bill_args), 11, "Bill's Begin takes 11 arguments at 246353416: %r" % bill_args)
        self.assertEqual(begin_argument_mismatches(bill_args, guard_args, params, body), [],
                         "BeginResolvedMotion must reproduce Bill's Begin arguments 1..%d" % (len(bill_args) - 1))

    def test_begin_resolved_motion_argument_negative_controls(self):
        bill_args, guard_args, params, body = self.begin_argument_inputs()
        self.assertEqual(begin_argument_mismatches(bill_args, guard_args, params, body), [], "control: the tree passes")
        begin = "temporalRenderer.Begin("
        at = body.index(begin) + len(begin)
        vpv = call_args(body, "temporalRenderer.Begin")
        original = ",".join(vpv)
        for i, j in ((6, 7), (8, 10), (5, 9)):
            swapped = list(vpv)
            swapped[i], swapped[j] = swapped[j], swapped[i]
            mutated = body[:at] + ",".join(swapped) + body[at + len(original):]
            got = begin_argument_mismatches(bill_args, guard_args, params, mutated)
            self.assertEqual(sorted(k for k, _, _ in got), [i, j], "Begin arguments %d and %d swapped are caught" % (i, j))
        for i, j in ((4, 5), (6, 7)):
            swapped = list(guard_args)
            swapped[i], swapped[j] = swapped[j], swapped[i]
            self.assertTrue(begin_argument_mismatches(bill_args, swapped, params, body),
                            "guard arguments %d and %d swapped in LVR.cpp are caught" % (i, j))
        local = re.search(r"constint(\w+)=", body)
        self.assertTrue(local, "the order local")
        wrong_order = body.replace("FirstFieldOrder()):0", "FirstFieldOrder()):1", 1)
        self.assertNotEqual(wrong_order, body)
        self.assertTrue(begin_argument_mismatches(bill_args, guard_args, params, wrong_order),
                        "a changed field-order default is caught")
        tail = body[:at] + original.replace(",cadenceRepeat", ",false") + body[at + len(original):]
        self.assertTrue(begin_argument_mismatches(bill_args, guard_args, params, tail), "a dropped cadenceRepeat is caught")

    def test_begin_signature_pinned_by_static_assert(self):
        hits = [text for _, text in vpv_sources() if BEGIN_ASSERT_MESSAGE in text]
        self.assertEqual(len(hits), 1, "one VP-V source carries %r" % BEGIN_ASSERT_MESSAGE)
        text = hits[0]
        at = text.index(BEGIN_ASSERT_MESSAGE)
        head = text[max(0, text.rfind("static_assert", 0, at)):at]
        self.assertTrue(head.startswith("static_assert"), "the message belongs to a static_assert")
        self.assertIn("TemporalRenderer::Begin", head, "the static_assert pins TemporalRenderer::Begin's pointer type")


# ================================================================ (c2) grant HOOK-P3-PBILL3-INPLACE: Original equivalence
def host_definitions(name):
    """[(path, header, body)] squeezed, for every definition of VpvHostAccess::<name> under src/VP-V (non-test)."""
    pat = re.compile(r"^[A-Za-z_][\w:<> ]*\s+VpvHostAccess::%s\(" % name)
    out = []
    for path, text in vpv_sources():
        lines = lines_of(text)
        for i, ln in enumerate(lines):
            if pat.match(ln):
                code = squeeze(lines[i:block_end(lines, i) + 1])
                brace = code.index("{")
                out.append((path, code[:brace], code[brace + 1:-1]))
    return out


def param_names(header):
    """Parameter names of a squeezed definition header (`...Name(T&r,constU&billMotion)`)."""
    inner = header[header.index("(") + 1:header.rindex(")")]
    return [re.search(r"(\w+)$", p).group(1) for p in inner.split(",") if p]


def original_gate_first(body, host, value):
    """True when the body's FIRST statement(s) return `value` on the Original pathway of `host`, before anything else.

    Accepted forms: `const bool X = OriginalPathwayOf(host); if (X) return value;` or
    `if (OriginalPathwayOf(host)) return value;`."""
    h, v = re.escape(host), re.escape(value)
    return re.match(r"(?:constbool(\w+)=OriginalPathwayOf\(%s\);if\(\1\)|if\(OriginalPathwayOf\(%s\)\))return%s;"
                    % (h, h, v), body) is not None


class OriginalInPlaceEquivalence(unittest.TestCase):
    """The three LVR lines that stay edited in place (grant HOOK-P3-PBILL3-INPLACE) are Bill-identical on the Original
    pathway only because their VP-V calls return Bill's value first: PlanPresentInterval -> 1u (Bill's
    Present(1, 0)) without PlanPresent or the presenter; ResolveMotionEngine -> billMotion unchanged, without
    ConsumePendingVpvSettingsLocked or hasResolvedMotionSettings. The bodies run only in the renderer DLL (no CPU
    export), so the order is pinned on the source; the pixels by the identity matrix."""

    def test_plan_present_interval_returns_1u_first_on_original(self):
        defs = host_definitions("PlanPresentInterval")
        self.assertTrue(defs, "VpvHostAccess::PlanPresentInterval is defined under src/VP-V")
        for path, header, body in defs:
            host = param_names(header)[0]
            self.assertTrue(original_gate_first(body, host, "1u"),
                            "%s: PlanPresentInterval(%s) must return 1u as its first statement on Original: %r"
                            % (os.path.basename(path), host, body[:160]))
            gate_end = body.index("return1u;") + len("return1u;")
            for effect in ("PlanPresent(", "renderAheadPresenter"):
                self.assertNotIn(effect, body[:gate_end], "the Original exit precedes %s" % effect)

    def test_resolve_motion_engine_returns_bill_motion_first_on_original(self):
        defs = host_definitions("ResolveMotionEngine")
        self.assertEqual(len(defs), 1, "one VpvHostAccess::ResolveMotionEngine definition")
        path, header, body = defs[0]
        names = param_names(header)
        self.assertEqual(len(names), 2, header)
        host, bill = names
        self.assertTrue(original_gate_first(body, host, bill),
                        "ResolveMotionEngine must return %s unchanged as its first statement on Original: %r"
                        % (bill, body[:160]))
        gate_end = body.index("return%s;" % bill) + len("return%s;" % bill)
        for effect in ("ConsumePendingVpvSettingsLocked", "hasResolvedMotionSettings", "resolvedMotionSettings="):
            self.assertNotIn(effect, body[:gate_end], "no %s before the Original exit" % effect)

    def test_negative_controls_on_mutated_bodies(self):
        _, header, body = host_definitions("ResolveMotionEngine")[0]
        host, bill = param_names(header)
        self.assertTrue(original_gate_first(body, host, bill), "control: the real body passes")
        gate = "constbooloriginalPathway=OriginalPathwayOf(%s);if(originalPathway)return%s;" % (host, bill)
        self.assertTrue(original_gate_first(gate + "x();", host, bill), "control: the canonical form passes")
        self.assertTrue(original_gate_first("if(OriginalPathwayOf(%s))return%s;x();" % (host, bill), host, bill))
        late = "VpvLvrHelpers::ConsumePendingVpvSettingsLocked(*s);" + gate
        self.assertFalse(original_gate_first(late, host, bill), "a side effect before the gate is caught")
        wrong = gate.replace("return%s;" % bill, "returns->resolvedMotionSettings;")
        self.assertFalse(original_gate_first(wrong, host, bill), "a VP-V value on Original is caught")
        other = gate.replace("OriginalPathwayOf(%s)" % host, "OriginalPathwayOf(nullptr)")
        self.assertFalse(original_gate_first(other, host, bill), "a gate on another object is caught")
        plan = "constboolo=OriginalPathwayOf(h);if(o)return1u;"
        self.assertTrue(original_gate_first(plan, "h", "1u"), "control: PlanPresentInterval's form passes")
        self.assertFalse(original_gate_first("RendererExtension::PlanPresent(&s,plan);" + plan, "h", "1u"),
                         "PlanPresent before the gate is caught")
        self.assertFalse(original_gate_first(plan.replace("return1u;", "returnplan.interval;"), "h", "1u"),
                         "returning the planned interval on Original is caught")


# ================================================================ (d) negative controls on fixture repositories
class FixtureNegativeControl(unittest.TestCase):
    """Bill's file as the base commit; the tip carries ONE site in the 33d4b71b8 form or in the tree's form."""

    def setUp(self):
        self.assertTrue(os.path.isfile(SCRIPT), "tools/check_bill_lines_kept.py is missing")

    def fixture(self, path):
        d = tempfile.mkdtemp(prefix="vp-bill3-fix-")
        self.addCleanup(shutil.rmtree, d, True)
        for args in (["init", "-q"], ["config", "user.email", "t@example.com"], ["config", "user.name", "t"],
                     ["config", "core.autocrlf", "false"]):
            self.git(d, *args)
        self.write(d, path, bill_lines(path))
        # The register is not part of the base commit (it is not a Bill file); each tip writes its own.
        self.git(d, "add", "-A")
        self.git(d, "commit", "-q", "-m", "bill base")
        return d, self.git(d, "rev-parse", "HEAD")

    def git(self, d, *args):
        done = subprocess.run(["git", *args], cwd=d, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def write(self, d, rel, lines, entries=None):
        full = os.path.join(d, *rel.split("/"))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        text = "\n".join(lines) if lines is not None else json.dumps({"schema": 1, "entries": entries}, indent=1)
        with open(full, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)

    def transplant(self, site, donor):
        bill = bill_lines(site.path)
        bs, be = site.locate(bill)
        ds, de = site.locate(donor)
        return bill[:bs] + donor[ds:de + 1] + bill[be + 1:]

    def judge(self, site, donor, rows):
        d, base = self.fixture(site.path)
        self.write(d, site.path, self.transplant(site, donor))
        self.write(d, REGISTER, None, [{"file": r["file"], "base_line": r["base_line"], "reason": "fixture",
                                        "approval": "fixture-approval-1"} for r in rows])
        return run_checker(d, base=base)

    def test_d_old_form_fails_unregistered(self):
        for site in SITES:
            with self.subTest(site=site.name):
                rows = site_rows(site)
                code, out = self.judge(site, old_lines(site.path), [])
                self.assertEqual(code, 1, "%s in its %s form must fail the drift guard\n%s" % (site.name, OLD_REV, out))
                for r in rows:
                    self.assertIn(r["base_line"].strip()[:140], out)
                self.assertEqual(out.count("UNREGISTERED"), len(rows), out)

    def test_d_old_form_passes_only_with_its_rows(self):
        # Why the base tree passes: each in-place edit is covered by the rows P-BILL-3 deletes.
        for site in SITES:
            with self.subTest(site=site.name):
                code, out = self.judge(site, old_lines(site.path), site_rows(site))
                self.assertEqual(code, 0, "control: %s old form with its rows passes\n%s" % (site.name, out))

    def test_d_tree_form_passes_without_rows(self):
        for site in SITES:
            with self.subTest(site=site.name):
                code, out = self.judge(site, read_work(site.path), [])
                self.assertEqual(code, 0, "%s: the tree's form keeps Bill's lines (pure addition, no row)\n%s"
                                 % (site.name, out))

    def test_d_tree_form_with_leftover_rows_fails_stale(self):
        for site in SITES:
            with self.subTest(site=site.name):
                code, out = self.judge(site, read_work(site.path), site_rows(site))
                self.assertEqual(code, 1, "%s: a row left behind for a restored line is STALE\n%s" % (site.name, out))
                self.assertIn("STALE register row", out)


# ================================================================ (e) C9: additions to Bill files are all tagged
def additions_and_removals(bill, work):
    """(+ lines, - lines) of `git diff --no-index -U0` from Bill's lines to the given lines."""
    tmp = tempfile.mkdtemp(prefix="vp-bill3-diff-")
    try:
        paths = []
        for name, lines in (("a", bill), ("b", work)):
            paths.append(os.path.join(tmp, name))
            with open(paths[-1], "w", encoding="utf-8", newline="\n") as fh:
                fh.write("\n".join(lines))
        done = subprocess.run(["git", "diff", "--no-index", "--no-color", "-U0", paths[0], paths[1]],
                              capture_output=True)
        if done.returncode not in (0, 1):
            raise AssertionError("git diff --no-index failed: %s" % done.stderr.decode("utf-8", "replace"))
    finally:
        shutil.rmtree(tmp, True)
    added, removed, in_hunk = [], [], False
    for raw in done.stdout.decode("utf-8").split("\n"):
        if raw.startswith("@@"):
            in_hunk = True
        elif in_hunk and raw.startswith("+"):
            added.append(raw[1:])
        elif in_hunk and raw.startswith("-"):
            removed.append(raw[1:])
    return added, removed


class TaggedAdditions(unittest.TestCase):

    def check(self, bill, work):
        added, removed = additions_and_removals(bill, work)
        return removed, [ln for ln in added if HOOK_TAG not in ln]

    def test_e_plugin_and_targets_only_tagged_additions(self):
        for path in (PLUGIN, TARGETS):
            with self.subTest(path=path):
                removed, untagged = self.check(bill_lines(path), read_work(path))
                self.assertEqual(removed, [], "%s: no Bill line removed or changed" % path)
                self.assertEqual(untagged, [], "%s: every added line carries %s (blank lines too)" % (path, HOOK_TAG))

    def test_e_negative_controls(self):
        bill = bill_lines(TARGETS)
        close = unique_index(bill, lambda x: x.strip() == "</Project>", "targets end")
        tagged = bill[:close] + ["  <Import Project=\"x.targets\" /> <!-- %s -->" % HOOK_TAG] + bill[close:]
        self.assertEqual(self.check(bill, tagged), ([], []), "control: a tagged addition passes")
        blank = bill[:close] + [""] + bill[close:]
        self.assertEqual(self.check(bill, blank)[1], [""], "an untagged blank addition is caught")
        old = old_lines(PLUGIN)
        self.assertTrue(self.check(bill_lines(PLUGIN), old)[1], "the %s plugin file carries the untagged blank" % OLD_REV)


if __name__ == "__main__":
    unittest.main()
