#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Shared parsing for the test-category manifest (tools/test-categories.json).

The unit tests are Microsoft native tests: TEST_CLASS(Name) / TEST_METHOD(Name), with an optional
BEGIN_TEST_METHOD_ATTRIBUTE(Name) ... TEST_METHOD_ATTRIBUTE(L"Category", L"X") ... END block before
the method. A method "uses the GPU" when its body references a GPU fixture (the patterns below) or
its name has the word "gpu" (any case). The manifest gives the category of tests that carry no attribute, so a
source file (Bill's LibplaceboLutParserTests.cpp) need not be edited.

Rules for test authors:
- A test-method name must not be ALL CAPS (^[A-Z][A-Z0-9_]*$, e.g. TEST_METHOD(HDR)): the scan raises
  ScanError, gen_test_filters exits 2 with no filter and check_test_categories FAILs. Such a name looks
  like a macro parameter, and vstest's Name~ / Name!~ is a case-insensitive substring match, so a clause
  on it would select or drop every test whose name holds it. Use mixed case (HdrOutputStaysTen).
- Test macros are found in code only: comments and string / character literals are blanked first, so a
  commented-out TEST_METHOD or a wrapper call inside a comment or string is not a test.
"""
import json
import os
import re

GPU_PATTERNS = re.compile(r'TestDeviceParams|VP_TEST_GPU|TargetLutGpuFixture|pl_d3d11_create|D3D11CreateDevice|EnumAdapters|CreateDXGIFactory')
CLASS_RE = re.compile(r'\bTEST_CLASS\s*\(\s*(\w+)\s*\)')
METHOD_RE = re.compile(r'\bTEST_METHOD\s*\(\s*(\w+)\s*\)')
BEGIN_RE = re.compile(r'\bBEGIN_TEST_METHOD_ATTRIBUTE\s*\(\s*(\w+)\s*\)')
CAT_RE = re.compile(r'TEST_METHOD_ATTRIBUTE\s*\(\s*L"Category"\s*,\s*L"(\w+)"\s*\)')
REQUIRE_KIND_RE = re.compile(
    r'\bRequireOrSkip\s*\(\s*(?:[\w:]+::)?Kind::(Footage|Corpus|Bench)\b'
)
HELPER_DEF_RE = re.compile(r'\b([A-Za-z_]\w*)\s*\([^;{}]*\)\s*(?:(?:const|noexcept|override|final)\s*)*\{')

# Bill's own tests that a later Bill (upstream) commit made stale (UpstreamStale): kept out of the CPU run without
# deleting or weakening any test; select explicitly with --gpu --categories UpstreamStale.
QUARANTINED = ['UpstreamStale']
# Expected-red lane: W6 unit tests that strictly assert an unmerged Bill-upstream PR fix on untouched Bill files.
# They FAIL by design until Bill merges the fix, so they run only in their own lane (tools/run_expected_red.ps1 and
# tools/expected_red_verdict.py: every test must fail with an assertion; a pass means Bill fixed it upstream and the
# test moves to Cpu). Excluded from the CPU run and the default GPU run.
EXPECTED_RED = ['UpstreamPrExpectedRed']
# UpstreamPrPending is the rejected old name of the expected-red category (a quarantine that hid the tests as
# "not run"); no manifest entry or Category attribute may use it any more.
LEGACY_REJECTED_CATEGORIES = ['UpstreamPrPending']
# ParkedCode: tests of VP-V units whose code is not in the shipping build (no production caller). They DO run in the
# CPU run (they test real code); the category only marks them so the summary can list them and
# tools/check_test_categories.py can fail a stale park (the unit gained a production caller). The note of each entry
# must carry unit=<path> and register=<id>.
PARKED_CODE = ['ParkedCode']
# Categories that must not run in the CPU CI (a real device, a screen, a meter, a projector, real footage,
# a corpus, a benchmark).
# LoopRig: needs the DeckLink loop rig; run by tools/looprig/run_loop_tier.ps1 only.
# Footage / Corpus / Bench (TQ-X2): tests whose input (real clips, a generated corpus) or opt-in (a timing
# benchmark) is absent in the CPU and WARP lanes, where HardwarePrerequisites::RequireOrSkip would log a
# SKIP-NO-FOOTAGE / SKIP-NO-CORPUS / SKIP-OPT-IN marker and PASS. They run only in a dedicated job that
# sets JOB_ENV, so a missing clip or corpus FAILS there (VP_TEST_REQUIRE_<KIND>=1); in every other lane they
# are not selected at all. Like LoopRig they are excluded from the CPU run AND from the default --gpu set
# (DEDICATED_JOB_ONLY); select one with --gpu --categories Footage (and print its env with --job-env Footage).
# Category -> the environment its dedicated job must set (queue-line env= field, or the chain gate switch).
# Bench is a timing benchmark that is opt-in by VP_TEST_BENCH=1: the job opts in and requires it.
JOB_ENV = {
    'Footage': {'VP_TEST_REQUIRE_FOOTAGE': '1'},
    'Corpus': {'VP_TEST_REQUIRE_CORPUS': '1'},
    'Bench': {'VP_TEST_BENCH': '1', 'VP_TEST_REQUIRE_BENCH': '1'},
}
# ParkedNets (ced6d204a): owner-parked neural-net tests log SKIP-PARKED-NETS; excluded everywhere, no dedicated job (parked).
DEDICATED_JOB_ONLY = ['LoopRig'] + list(JOB_ENV) + ['ParkedNets']
EXCLUDED_FROM_CPU = ['GpuHardware', 'GpuOnScreen', 'MeterHardware', 'ProjectorHardware', 'Slow'] + DEDICATED_JOB_ONLY + QUARANTINED + EXPECTED_RED
GPU_DEFAULT_EXCLUDED = [c for c in EXCLUDED_FROM_CPU if c not in DEDICATED_JOB_ONLY and c not in QUARANTINED
                       and c not in EXPECTED_RED]
DEDICATED_ONLY = tuple(DEDICATED_JOB_ONLY)   # ced6d204a's name for the same set
KNOWN_CATEGORIES = EXCLUDED_FROM_CPU + PARKED_CODE + ['GpuWarp', 'Cpu']


def repo_root():
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_manifest(path=None):
    path = path or os.path.join(repo_root(), 'tools', 'test-categories.json')
    with open(path, encoding='utf-8') as f:
        return json.load(f)


WORD_RE = re.compile(r'[A-Z]+(?![a-z])|[A-Z]?[a-z]+|[0-9]+')


def name_says_gpu(name):
    # A whole camel/snake-case word "gpu" in any case (WaitingPulse does not count).
    return any(w.lower() == 'gpu' for w in WORD_RE.findall(name))


class ScanError(Exception):
    """A test source the scanner cannot read reliably (callers print it and exit non-zero)."""


# A #define logical line: the directive and every backslash-continued line after it.
DEFINE_RE = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)(\([^)]*\))?((?:[^\n]*\\\r?\n)*[^\n]*)', re.M)
# An ALL-CAPS name (a macro parameter such as NAME), never a real test name: MSTest's Name~ / Name!~ is a
# case-insensitive substring match, so a clause on it would select or drop every test whose name holds it.
PLACEHOLDER_RE = re.compile(r'^[A-Z][A-Z0-9_]*$')


def _split_args(text, start):
    """Top-level comma-separated arguments of the call whose '(' is at text[start]; None if it never closes."""
    depth, args, cur = 0, [], []
    for i in range(start, len(text)):
        ch = text[i]
        if ch == '(':
            depth += 1
            if depth > 1:
                cur.append(ch)
        elif ch == ')':
            depth -= 1
            if depth == 0:
                args.append(''.join(cur).strip())
                return args
            cur.append(ch)
        elif ch == ',' and depth == 1:
            args.append(''.join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    return None


def blank_comments_and_strings(text, keep_strings=False):
    """text with every // and /* */ comment and every string / character literal (incl. raw R"d(...)d")
    blanked to spaces, same length and line breaks. Used to FIND test macros (TEST_CLASS, TEST_METHOD,
    BEGIN_TEST_METHOD_ATTRIBUTE, wrapper calls), so a comment such as "D8_ROW_METHOD(Foo, ...)" or a string
    holding "TEST_METHOD(X)" adds no phantom test; attribute values are still read from the unblanked text.
    keep_strings=True blanks comments only (literals are still parsed so // inside a string is not a comment):
    GPU patterns are read from that text so getenv("VP_TEST_GPU") counts while comments naming VP_TEST_GPU do not.
    A ' between digits (C++14 digit separator, 1'000) is not a literal."""
    out = list(text)
    n, i = len(text), 0

    def blank(a, b):
        for k in range(a, min(b, n)):
            if out[k] not in '\r\n':
                out[k] = ' '

    while i < n:
        ch = text[i]
        if ch == '/' and text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            blank(i, j)
            i = j
        elif ch == '/' and text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            blank(i, j)
            i = j
        elif ch == '"':
            raw = re.match(r'R"([^ ()\\\t\r\n]{0,16})\(', text[i - 1:i + 19]) if i > 0 and text[i - 1] == 'R' else None
            if raw:
                close = ')' + raw.group(1) + '"'
                j = text.find(close, i)
                j = n if j < 0 else j + len(close)
            else:
                j = i + 1
                while j < n and text[j] != '"' and text[j] != '\n':
                    j += 2 if text[j] == '\\' else 1
                j = min(j + 1, n)
            if not keep_strings:
                blank(i - 1 if raw else i, j)
            i = j
        elif ch == "'":
            k = i - 1
            while k >= 0 and (text[k].isalnum() or text[k] in "_.'"):
                k -= 1
            if k + 1 < i and text[k + 1].isdigit():   # digit separator inside a number
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != "'" and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            j = min(j + 1, n)
            if not keep_strings:
                blank(i, j)
            i = j
        else:
            i += 1
    return ''.join(out)


def strip_defines(text):
    """(text with every #define blanked, same length and line breaks; {macro: (param index, category, gpu)}).

    A macro whose body declares TEST_METHOD(<one of its parameters>) is a test-method wrapper: each of its
    invocations is a test named by that argument, with the body's Category attribute and GPU patterns."""
    wrappers = {}
    out = list(text)
    for m in DEFINE_RE.finditer(text):
        name, params, body = m.group(1), m.group(2), m.group(3)
        for k in range(m.start(), m.end()):
            if out[k] not in '\r\n':
                out[k] = ' '
        if not params:
            continue
        plist = [p.strip() for p in params[1:-1].split(',')]
        tm = METHOD_RE.search(body)
        if tm and tm.group(1) in plist:
            cats = CAT_RE.findall(body)
            blank_body = blank_comments_and_strings(body)
            req = sorted(set(REQUIRE_KIND_RE.findall(blank_body)))
            wrappers[name] = (
                plist.index(tm.group(1)),
                cats[0] if cats else None,
                bool(GPU_PATTERNS.search(body)),
                cats,
                req,
                blank_body,
            )
    return ''.join(out), wrappers


def _brace_block_end(code, open_brace):
    """Index just past the matching '}' for code[open_brace] == '{', or len(code)."""
    depth = 0
    for i in range(open_brace, len(code)):
        ch = code[i]
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
            if depth == 0:
                return i + 1
    return len(code)


def _helper_require_kinds(code):
    """Map file-local helper function names (non-TEST_METHOD) to RequireOrSkip(Footage|Corpus|Bench) kinds."""
    skip_names = {'TEST_CLASS', 'TEST_METHOD', 'if', 'for', 'while', 'switch', 'catch'}
    helpers = {}
    for m in HELPER_DEF_RE.finditer(code):
        fname = m.group(1)
        if fname in skip_names:
            continue
        brace = m.end() - 1
        end = _brace_block_end(code, brace)
        kinds = set(REQUIRE_KIND_RE.findall(code[brace:end]))
        if kinds:
            helpers.setdefault(fname, set()).update(kinds)
    return helpers


_METHOD_BODY_RE = re.compile(r'TEST_METHOD\s*\(\s*\w+\s*\)\s*\{')


def _method_end(code, pos, end):
    """End of a TEST_METHOD(Name) { ... } body: one past its matching '}', found in code (comments and literals blanked,
    so their braces do not count). Code after the body (a namespace-level helper, the next test's header comment) is not
    the method's. Falls back to end (the next test macro) when no body brace follows the macro or none closes."""
    m = _METHOD_BODY_RE.match(code, pos)
    if not m:
        return end
    depth = 0
    for k in range(m.end() - 1, len(code)):
        ch = code[k]
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
            if depth == 0:
                return k + 1
    return end


_CLASS_ALWAYS_MACROS = frozenset({
    'TEST_CLASS_INITIALIZE', 'TEST_CLASS_CLEANUP',
    'TEST_METHOD_INITIALIZE', 'TEST_METHOD_CLEANUP',
    'TEST_MODULE_INITIALIZE', 'TEST_MODULE_CLEANUP',
    'TEST_CLASS', 'TEST_METHOD',
    'if', 'for', 'while', 'switch', 'catch',
})


def _class_gpu_info(code, gtext, events, class_idx, cls_name):
    """Return (cls_gpu, gpu_helper_names) for the TEST_CLASS at events[class_idx].

    Scans the entire TEST_CLASS { ... } span (closing the _method_end intra-class dead zone, B3-H1):
    - Class-wide non-method code (member fixtures, structs, constructors/destructors, TEST_*_INITIALIZE/CLEANUP)
      sets cls_gpu=True for every method in the class.
    - Named helper member functions (including trailing private: helpers after TEST_METHODs) are tracked by name
      with transitive call propagation, so any TEST_METHOD calling a GPU helper is flagged gpu=True without false
      positives on pure-CPU sibling methods that never call that helper (e.g. GapSeedTests).
    - Comments and post-class namespace helpers stay excluded.
    """
    pos = events[class_idx][0]
    next_cls = len(code)
    for j in range(class_idx + 1, len(events)):
        if events[j][1] == 'class':
            next_cls = events[j][0]
            break
    cls_brace = code.find('{', pos, next_cls)
    cls_end = min(_brace_block_end(code, cls_brace), next_cls) if cls_brace >= 0 else next_cls

    # Collect non-TEST_METHOD gaps inside [pos, cls_end).
    gaps = []
    cursor = pos
    for j in range(class_idx + 1, len(events)):
        m_pos, m_kind, _m_name, m_spec = events[j]
        if m_pos >= cls_end:
            break
        if m_kind != 'method' or m_spec is not None:
            continue
        m_next = events[j + 1][0] if j + 1 < len(events) else len(code)
        m_end = min(_method_end(code, m_pos, m_next), cls_end)
        if m_pos > cursor:
            gaps.append((cursor, m_pos))
        cursor = max(cursor, m_end)
    if cursor < cls_end:
        gaps.append((cursor, cls_end))

    always_parts = []
    helper_code = {}
    gpu_helpers = set()
    for a, b in gaps:
        seg = code[a:b]
        # Only recognize top-level helper definitions within each gap (not nested lambdas/methods inside a struct).
        rel_cur = 0
        for m in HELPER_DEF_RE.finditer(seg):
            if m.start() < rel_cur:
                continue
            fname = m.group(1)
            abs_start = a + m.start()
            is_dtor = abs_start > 0 and code[abs_start - 1] == '~'
            if fname in _CLASS_ALWAYS_MACROS or fname == cls_name or is_dtor:
                continue
            # Require class-body top-level brace depth (no unclosed inner '{' before this match inside the gap).
            prefix = seg[rel_cur:m.start()]
            # First gap contains the class's own opening '{'; account for it so depth is relative to class body.
            in_first = (a == pos and cls_brace >= 0 and cls_brace < abs_start and cls_brace >= a + rel_cur)
            net_braces = prefix.count('{') - prefix.count('}') - (1 if in_first else 0)
            if net_braces != 0:
                continue
            abs_brace = a + m.end() - 1
            abs_end = min(_brace_block_end(code, abs_brace), b)
            always_parts.append(gtext[a + rel_cur:abs_start])
            h_code = code[abs_start:abs_end]
            h_gtext = gtext[abs_start:abs_end]
            helper_code.setdefault(fname, []).append(h_code)
            if GPU_PATTERNS.search(h_gtext):
                gpu_helpers.add(fname)
            rel_cur = abs_end - a
        always_parts.append(gtext[a + rel_cur:b])

    # Fixed-point transitive propagation across intra-class helpers (e.g. HelperA calls HelperB which uses GPU).
    changed = True
    while changed and gpu_helpers:
        changed = False
        for fname, bodies in helper_code.items():
            if fname in gpu_helpers:
                continue
            joined = '\n'.join(bodies)
            if any(re.search(r'\b' + re.escape(gh) + r'\s*\(', joined) for gh in gpu_helpers):
                gpu_helpers.add(fname)
                changed = True

    cls_gpu = name_says_gpu(cls_name) or bool(GPU_PATTERNS.search(''.join(always_parts)))
    return cls_gpu, gpu_helpers


def scan_text(text, path='<text>'):
    """scan_file on source text (see scan_file)."""
    text, wrappers = strip_defines(text)
    code = blank_comments_and_strings(text)   # macro search only: comments and literals add no test
    gtext = blank_comments_and_strings(text, keep_strings=True)   # GPU patterns: code and literals, never a comment
    events = []  # (pos, kind, name, wrapper spec or None)
    for m in CLASS_RE.finditer(code):
        events.append((m.start(), 'class', m.group(1), None))
    for m in BEGIN_RE.finditer(code):
        events.append((m.start(), 'begin', m.group(1), None))
    for m in METHOD_RE.finditer(code):
        events.append((m.start(), 'method', m.group(1), None))
    for macro, spec in wrappers.items():
        for m in re.finditer(r'\b' + re.escape(macro) + r'\s*\(', code):
            args = _split_args(code, m.end() - 1)
            if args is not None and spec[0] < len(args) and re.fullmatch(r'\w+', args[spec[0]]):
                events.append((m.start(), 'method', args[spec[0]], spec))
    events.sort(key=lambda e: e[0])
    cls = None
    cls_gpu = False
    cls_gpu_helpers = set()
    attrs = {}
    helper_kinds = _helper_require_kinds(code)
    out = []
    for i, (pos, kind, name, spec) in enumerate(events):
        end = events[i + 1][0] if i + 1 < len(events) else len(text)
        if kind == 'class':
            cls = name
            # Class name, class-wide GPU members/initializers, or intra-class GPU helpers called by a method
            # mark GPU usage (CT-H1 + B3-H1 dead-zone closure).
            cls_gpu, cls_gpu_helpers = _class_gpu_info(code, gtext, events, i, cls)
        elif kind == 'begin':
            cats = CAT_RE.findall(text, pos, end)
            if cats:
                attrs[name] = cats
        else:
            if PLACEHOLDER_RE.match(name):
                raise ScanError(f'{path}: test method name {name!r} is an ALL-CAPS placeholder (a macro parameter?): '
                                'a Name~ clause on it would match every test whose name contains it, in any case')
            body = gtext[pos:_method_end(code, pos, end) if spec is None else end]
            # Bound method body to its matching '}' when present so trailing helpers do not bleed in;
            # wrapper-macro invocations scan their blanked #define body instead of the call site.
            if spec is not None:
                body_code = spec[5]
            else:
                brace = code.find('{', pos, end)
                body_code = code[pos:_brace_block_end(code, brace)] if brace >= 0 else code[pos:end]
            categories = list(spec[3]) if (spec is not None and spec[3]) else list(attrs.get(name, []))
            category = categories[0] if categories else None
            calls_gpu_helper = any(re.search(r'\b' + re.escape(gh) + r'\s*\(', body_code) for gh in cls_gpu_helpers)
            gpu = (cls_gpu or bool(GPU_PATTERNS.search(body)) or calls_gpu_helper
                   or name_says_gpu(name) or bool(spec is not None and spec[2]))
            req_kinds = set(REQUIRE_KIND_RE.findall(body_code))
            if spec is not None:
                req_kinds.update(spec[4])
            for hname, hkinds in helper_kinds.items():
                if re.search(r'\b' + re.escape(hname) + r'\s*\(', body_code):
                    req_kinds.update(hkinds)
            out.append({
                'cls': cls, 'method': name, 'category': category,
                'categories': categories, 'gpu': gpu,
                'require_kinds': sorted(req_kinds), 'pos': pos,
            })
    return out


def scan_file(path):
    """Return a list of dicts: cls, method, category (attribute or None), gpu (bool), pos (character offset of the macro).

    A #define body is not scanned as code (its TEST_METHOD(NAME) names a parameter, not a test); each invocation of
    a test-method wrapper macro is a test named by its argument. Raises ScanError on an ALL-CAPS placeholder name."""
    st = os.stat(path)
    key = (os.path.abspath(path), st.st_mtime_ns, st.st_size)
    cached = _SCAN_CACHE.get(key)
    if cached is None:
        with open(path, encoding='utf-8', errors='replace') as f:
            cached = _SCAN_CACHE[key] = scan_text(f.read(), path)
    return [dict(t) for t in cached]   # a caller may edit its copy; a ScanError is never cached (it propagates first)


# One process scans the same ~500 test sources many times (the generator, the checkers, their tests): keyed by path,
# mtime and size, so a changed file is read again.
_SCAN_CACHE = {}


def entry_matches(entry, cls, method):
    kind, value = entry['kind'], entry['value']
    if kind == 'class':
        return cls == value
    if kind == 'classPrefix':
        return bool(cls) and cls.startswith(value)
    if kind == 'method':
        return f'{cls}::{method}' == value
    if kind == 'methodPrefix':
        return method.startswith(value)
    raise ValueError(f'unknown entry kind {kind}')


# How specific an entry kind is: a method entry beats a method prefix, which beats a class, which beats a class prefix
# (TQ-RG-C4: a Slow methodPrefix inside a GpuWarp class must win over the class entry, whatever the manifest order).
ENTRY_SPECIFICITY = {'method': 4, 'methodPrefix': 3, 'class': 2, 'classPrefix': 1}


def entry_rank(entry):
    """Sort key of an entry's specificity: its kind, then the length of its value (a longer prefix is more specific)."""
    return (ENTRY_SPECIFICITY[entry['kind']], len(entry['value']))


def best_entry(entries, cls, method):
    """The most specific manifest entry matching the test, or None. Ties keep the first entry in manifest order."""
    best = None
    for e in entries:
        if entry_matches(e, cls, method) and (best is None or entry_rank(e) > entry_rank(best)):
            best = e
    return best


TEST_CLASS_TEXT = re.compile(r'\bTEST_CLASS\s*\(')


TEST_EXTS = ('.cpp', '.inl', '.inc')


def test_sources(root):
    """Every .cpp/.inl/.inc under src that declares a TEST_CLASS: the *Tests.cpp files and the ones that do not follow
    the name (LongPairBenchDump.cpp, GrainSplitV3CostBench.cpp, GrainLevelShiftBench.cpp, ProducerThroughputBench.cpp,
    X5AbCaptureTests.inl: TQ-RG-C2 / MISS-1 / CT-H1). A file whose only TEST_CLASS is in a comment is read and yields no test."""
    for base, _dirs, files in os.walk(os.path.join(root, 'src')):
        for name in sorted(files):
            if not name.endswith(TEST_EXTS):
                continue
            path = os.path.join(base, name)
            if name.endswith('Tests.cpp'):
                yield path
                continue
            with open(path, encoding='utf-8', errors='replace') as f:
                if TEST_CLASS_TEXT.search(f.read()):
                    yield path
