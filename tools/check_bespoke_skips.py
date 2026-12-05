#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-RG-X3: a test must not skip by logging free text and returning.

A native test that logs "... skipped ...", "... not run" or "nothing run" through Logger::WriteMessage and then
`return;`s (or `continue;`s) reports Passed with no SKIP-* marker, so tools/check_trx_coverage.py counts it as an
EXECUTED pass. The house convention is HardwarePrerequisites::RequireOrSkip(Kind, ...), whose marker
(SKIP-NO-HARDWARE / -GPU / -FOOTAGE / -CORPUS / SKIP-OPT-IN) counts as not executed and fails under
VP_TEST_REQUIRE_<KIND>=1.

Usage: python -I tools/check_bespoke_skips.py [--root P] [--baseline F] [--write-baseline] [--selftest]

A hit is a Logger::WriteMessage call (found in code, never in a comment or string) whose text says skip / skipped /
not run / nothing run / cannot run, carries no SKIP-<KIND> marker, and is followed at once by return; or continue;.
Hits are counted per "<file>::<Class>::<Method>" (a hit outside any test method counts for the file's last
method, or "<file>::<file>") against tools/bespoke-skips-baseline.json: a key may not grow, an unlisted key has
ceiling 0, the baseline only shrinks (the area's WAIVER commit that converts a skip to RequireOrSkip lowers it with
--write-baseline). Not detected: a skip through a helper (Suite::Skip, SrcLatch::Skip), or a silent `return;` with no
log line; those are the test rows' own fixes. Exit 0 / 1 violation / 2 error.
"""
import importlib.util
import json
import os
import re
import sys

_here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, _here)
import categories_lib as lib  # noqa: E402


def _compliance():
    s = importlib.util.spec_from_file_location("compliance_lib", os.path.join(_here, "compliance_lib.py"))
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


C = _compliance()
BASELINE = "tools/bespoke-skips-baseline.json"
# B11 M3: catch Logger::WriteMessage as well as house log wrappers (Log, LogLine, Suite::Log).
CALL_RE = re.compile(r"\b(?:Logger::WriteMessage|Suite::Log|LogLine|Log)\s*\(")
SKIP_WORDS = re.compile(
    r"\bskip(?:s|ped|ping)?\b|not run\b|nothing run\b|cannot run\b|not available\b|\bPENDING\b",
    re.I,
)
# One list of known SKIP-<KIND> markers, shared with tools/run_chain_gate.ps1: tools/skip_markers.json
# ({"markers": [{"name": "SKIP-<KIND>", "meaning": "..."}]}). A missing or malformed file is an error, never an empty list.
SKIP_MARKERS_FILE = os.path.join(_here, "skip_markers.json")


def load_skip_markers(path=SKIP_MARKERS_FILE):
    try:
        with open(path, encoding="utf-8") as f:
            names = tuple(m["name"] for m in json.load(f)["markers"])
    except (OSError, ValueError, KeyError, TypeError) as e:
        raise lib.ScanError("cannot read the skip marker list %s: %s" % (path, e))
    if not names or not all(re.fullmatch(r"SKIP-[A-Z0-9]+(?:-[A-Z0-9]+)*", n) for n in names):
        raise lib.ScanError("the skip marker list %s is empty or has a name that is not SKIP-<KIND>" % path)
    return names


KNOWN_SKIP_MARKERS = load_skip_markers()
MARKER = re.compile(r"\b(?:" + "|".join(re.escape(m) for m in KNOWN_SKIP_MARKERS) + r")\b")
BAIL_RE = re.compile(r"\s*(?:return|continue)\s*;")
# Cleanup/logging statements allowed between a bespoke skip log and a bare return;/continue; within 5 lines (Blueprint 5a).
CLEANUP_STMT_RE = re.compile(
    r"^(?:(?:std::)?free|CloseHandle|DeleteFile[AW]?|DestroyWindow|Logger::WriteMessage|"
    r"pl_\w+_destroy|\w+(?:->|\.)(?:Release|Destroy|Close|Reset|Clear))\s*\([^;{}]*\)\s*$"
)
FORK_SKIP_RE = re.compile(r"\bVP_FORK_ONLY_[A-Z0-9_]+_OR_RETURN\s*\(")


def _bails_within_five_lines(after_semi):
    """True when after_semi reaches return;/continue; immediately or within 5 lines across cleanup/log lines only."""
    if BAIL_RE.match(after_semi):
        return True
    window = "\n".join(after_semi.splitlines()[:5])
    m = re.search(r"\b(?:return|continue)\s*;", window)
    if not m:
        return False
    between = window[:m.start()]
    if "{" in between or "}" in between or "Assert::" in between:
        return False
    for stmt in between.split(";"):
        s = stmt.strip()
        if not s:
            continue
        if not CLEANUP_STMT_RE.match(s):
            return False
    return True


def _call_end(code, open_paren):
    """Index just after the ')' that closes the '(' at open_paren, in comment/string-blanked code; None if it never closes."""
    depth = 0
    for i in range(open_paren, len(code)):
        if code[i] == "(":
            depth += 1
        elif code[i] == ")":
            depth -= 1
            if depth == 0:
                return i + 1
    return None


def scan_text(rel, text):
    """Hits [{file, line, text}] of one test source; file is the "<rel>::<Class>::<Method>" key."""
    tests = lib.scan_text(text, rel)
    code = lib.blank_comments_and_strings(lib.strip_defines(text)[0])
    hits = []
    for m in CALL_RE.finditer(code):
        end = _call_end(code, m.end() - 1)
        if end is None:
            continue
        message = text[m.start():end]
        if not SKIP_WORDS.search(message) or MARKER.search(message):
            continue
        after = code[end:]
        semi = re.match(r"\s*;", after)
        if not semi or not _bails_within_five_lines(after[semi.end():]):
            continue
        owner = None
        for t in tests:
            if t["pos"] <= m.start():
                owner = t
        key = "%s::%s::%s" % (rel, owner["cls"], owner["method"]) if owner else "%s::<file>" % rel
        hits.append({"file": key, "line": text.count("\n", 0, m.start()) + 1, "text": " ".join(message.split())[:140]})
    if not rel.startswith("src/VideoProcessor-BetaTests/"):
        for m in FORK_SKIP_RE.finditer(code):
            end = _call_end(code, m.end() - 1)
            snippet = text[m.start():end] if end is not None else text[m.start():m.end()]
            owner = None
            for t in tests:
                if t["pos"] <= m.start():
                    owner = t
            key = "%s::%s::%s" % (rel, owner["cls"], owner["method"]) if owner else "%s::<file>" % rel
            hits.append({"file": key, "line": text.count("\n", 0, m.start()) + 1, "text": " ".join(snippet.split())[:140]})
    return hits


def scan(root):
    hits = []
    for path in lib.test_sources(root):
        rel = os.path.relpath(path, root).replace("\\", "/")
        with open(path, encoding="utf-8", errors="replace") as f:
            hits.extend(scan_text(rel, f.read()))
    return hits


SELFTEST_BAD = (
    'TEST_CLASS(C)\n{\n'
    '\tTEST_METHOD(Skips)\n\t{\n\t\tif (!x) { Logger::WriteMessage("clip missing: skipped\\n"); return; }\n\t}\n'
    '\tTEST_METHOD(NotAvailableWindow)\n\t{\n\t\tif (!x) {\n\t\t\tLogger::WriteMessage("feature not available\\n");\n'
    '\t\t\tstd::free(p);\n\t\t\treturn;\n\t\t}\n\t}\n'
    '\tTEST_METHOD(InventedMarker)\n\t{\n\t\tif (!x) { Logger::WriteMessage("SKIP-INVENTED-TOKEN: skipped\\n"); return; }\n\t}\n'
    '\tTEST_METHOD(WrapperLogSkip)\n\t{\n\t\tif (!x) { Log("SKIPPED: corpus missing\\n"); return; }\n\t}\n};\n'
)
SELFTEST_FORK_BAD = 'TEST_CLASS(C)\n{\n\tTEST_METHOD(ForkSkip)\n\t{\n\t\tVP_FORK_ONLY_PL0004_OR_RETURN(L"C::ForkSkip");\n\t}\n};\n'
SELFTEST_GOOD = ('TEST_CLASS(C)\n{\n\tTEST_METHOD(Marked)\n\t{\n\t\tif (!x) { Logger::WriteMessage("SKIP-NO-FOOTAGE Marked: skipped\\n"); return; }\n\t}\n'
                 '\tTEST_METHOD(Reports)\n\t{\n\t\tLogger::WriteMessage("3 reels run, 1 skipped");\n\t\tAssert::IsTrue(ok);\n\t}\n'
                 '\t// Logger::WriteMessage("commented skipped"); return;\n'
                 '\t// VP_FORK_ONLY_PL0004_OR_RETURN(L"C::Commented");\n};\n')


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if "--selftest" in argv:
        bad_hits = scan_text("a.cpp", SELFTEST_BAD)
        fork_hits = scan_text("src/VP-V/a.cpp", SELFTEST_FORK_BAD)
        ok = (len(bad_hits) == 4
              and [h["file"] for h in bad_hits] == [
                  "a.cpp::C::Skips", "a.cpp::C::NotAvailableWindow",
                  "a.cpp::C::InventedMarker", "a.cpp::C::WrapperLogSkip",
              ]
              and len(fork_hits) == 1 and fork_hits[0]["file"] == "src/VP-V/a.cpp::C::ForkSkip"
              and not scan_text("src/VideoProcessor-BetaTests/a.cpp", SELFTEST_FORK_BAD)
              and not scan_text("a.cpp", SELFTEST_GOOD))
        return C.selftest_ok("bespoke-skips", ok)
    return C.run_ratchet("TQ-X3 bespoke-skips", scan, argv, BASELINE,
                         "a test logs a skip and returns with no SKIP-<KIND> marker; use HardwarePrerequisites::RequireOrSkip(Kind::...) "
                         "(it fails under VP_TEST_REQUIRE_<KIND>=1 and counts as not executed in check_trx_coverage), then lower the baseline.")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except lib.ScanError as e:
        print("FAIL %s" % e)
        sys.exit(2)
