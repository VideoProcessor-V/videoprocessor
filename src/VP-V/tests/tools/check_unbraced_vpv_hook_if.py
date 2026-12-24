#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""F64 Gate: Fail on any VPV-HOOK `if (...)` or `else` guarding an unmarked Bill line without `{`.

Background (F64 / Grant GRANT-F64):
  An unbraced `// VPV-HOOK` `if (...)` or `else` placed directly above an unmarked
  Bill line creates a silent merge hazard: if Bill inserts a line or rewrites the
  guard, the hook silently captures the wrong statement (or loses the guard).
  Claude Fix Answers 1 requires every such site to wrap Bill's statement with
  `{ // VPV-HOOK` and `} // VPV-HOOK` lines (leaving Bill's lines untouched).

Handles:
  - Single-line and multi-line `if (...)` conditions where `VPV-HOOK` appears on
    the opening, middle, or closing condition line.
  - `else` and `else if (...)` carrying `VPV-HOOK`.
  - Strips C++ comments and string/char literals for syntax parsing while reading
    raw lines for `VPV-HOOK` markers.
  - Pure stdlib, zero git CLI calls.

Usage:
  python -I -B check_unbraced_vpv_hook_if.py [--check] [--root PATH] [--json]
  python -I -B check_unbraced_vpv_hook_if.py --selftest
"""
import argparse
import json
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))

HOST_DIRS = (
    "src/VideoProcessor-Lib",
    "src/VideoProcessor-GUI",
    "src/VideoProcessor-Config",
    "src/VideoProcessor-VPRenderer",
    "src/VideoProcessor-VPRendererFilter",
)
SRC_EXTS = (".h", ".hpp", ".cpp", ".inl", ".c")
HOOK_TAG = "VPV-HOOK"


def strip_comments_and_strings_preserve_lines(text):
    """Replace comments and string/char literals with spaces, preserving all newlines."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        # Line comment
        if ch == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        # Block comment
        elif ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
        # Raw string literal R"delim(...)delim"
        elif ch == "R" and nxt == '"':
            # Find opening '('
            j = i + 2
            while j < n and text[j] not in "(\n":
                j += 1
            if j < n and text[j] == "(":
                delim = text[i + 2:j]
                end_tok = ")" + delim + '"'
                out.extend(" " * (j + 1 - i))
                i = j + 1
                end_idx = text.find(end_tok, i)
                if end_idx == -1:
                    end_idx = n
                else:
                    end_idx += len(end_tok)
                for k in range(i, end_idx):
                    out.append("\n" if text[k] == "\n" else " ")
                i = end_idx
            else:
                out.append(ch)
                i += 1
        # Double-quoted string literal
        elif ch == '"':
            out.append(" ")
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if text[i + 1] == "\n" else " ")
                    i += 2
                elif c == '"':
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if c == "\n" else " ")
                    i += 1
        # Char literal
        elif ch == "'":
            out.append(" ")
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append("\n" if text[i + 1] == "\n" else " ")
                    i += 2
                elif c == "'":
                    out.append(" ")
                    i += 1
                    break
                else:
                    out.append("\n" if c == "\n" else " ")
                    i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def _line_of(line_starts, pos):
    """Return 0-based line index for character offset pos."""
    lo, hi = 0, len(line_starts) - 1
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if line_starts[mid] <= pos:
            lo = mid
        else:
            hi = mid - 1
    return lo


def _build_line_starts(text):
    starts = [0]
    for i, ch in enumerate(text):
        if ch == "\n":
            starts.append(i + 1)
    return starts


def _is_preprocessor_line(raw_line):
    return raw_line.lstrip().startswith("#")


def _find_matching_paren(code, open_idx):
    depth = 0
    i = open_idx
    n = len(code)
    while i < n:
        ch = code[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _next_nonspace(code, idx):
    n = len(code)
    while idx < n and code[idx].isspace():
        idx += 1
    return idx


KW_RE = re.compile(r"\b(if|else)\b")


def scan_text(rel_path, raw_text):
    """Return list of violation dicts for a single file."""
    raw_lines = raw_text.splitlines()
    code = strip_comments_and_strings_preserve_lines(raw_text)
    line_starts = _build_line_starts(code)
    code_lines = code.splitlines()
    violations = []
    seen_guard_lines = set()

    for m in KW_RE.finditer(code):
        kw = m.group(1)
        kw_pos = m.start()
        kw_line = _line_of(line_starts, kw_pos)
        if kw_line >= len(raw_lines) or _is_preprocessor_line(raw_lines[kw_line]):
            continue

        # Skip `::if` / `.if` / `->if` member tokens (defensive).
        prev_idx = kw_pos - 1
        while prev_idx >= 0 and code[prev_idx] in " \t":
            prev_idx -= 1
        if prev_idx >= 0 and code[prev_idx] in ".":
            continue

        if kw == "if":
            # Optional `constexpr` is already before `(` if present.
            after_kw = _next_nonspace(code, m.end())
            if after_kw < len(code) and code[after_kw:after_kw + 9] == "constexpr":
                if after_kw + 9 == len(code) or not (code[after_kw + 9].isalnum() or code[after_kw + 9] == "_"):
                    after_kw = _next_nonspace(code, after_kw + 9)
            if after_kw >= len(code) or code[after_kw] != "(":
                continue
            close_idx = _find_matching_paren(code, after_kw)
            if close_idx == -1:
                continue
            end_line = _line_of(line_starts, close_idx)
            # Check whether any line of the `if (...)` header carries VPV-HOOK.
            has_hook = any(
                HOOK_TAG in raw_lines[li]
                for li in range(kw_line, min(end_line + 1, len(raw_lines)))
            )
            if not has_hook:
                continue
            stmt_pos = _next_nonspace(code, close_idx + 1)
            header_end_line = end_line
            kind = "if"
        else:  # kw == "else"
            after_kw = _next_nonspace(code, m.end())
            # `else if (...)` is checked at its `if` token so we report it once.
            if after_kw < len(code) and code[after_kw:after_kw + 2] == "if":
                nxt_ch = code[after_kw + 2] if after_kw + 2 < len(code) else ""
                if not (nxt_ch.isalnum() or nxt_ch == "_"):
                    continue
            if HOOK_TAG not in raw_lines[kw_line]:
                continue
            stmt_pos = after_kw
            header_end_line = kw_line
            kind = "else"

        if stmt_pos >= len(code):
            continue
        if code[stmt_pos] == "{":
            continue

        stmt_line = _line_of(line_starts, stmt_pos)
        if stmt_line >= len(raw_lines):
            continue

        # If the controlled statement is on a header line that is already tagged VPV-HOOK
        # (e.g., `if (cond) return true; // VPV-HOOK`), or its own line carries VPV-HOOK,
        # it is a VP-V statement, not an unmarked Bill line.
        if HOOK_TAG in raw_lines[stmt_line]:
            continue

        # Deduplicate if somehow triggered twice on same guard line.
        key = (kw_line + 1, stmt_line + 1)
        if key in seen_guard_lines:
            continue
        seen_guard_lines.add(key)

        violations.append({
            "file": rel_path,
            "line": kw_line + 1,
            "header_end_line": header_end_line + 1,
            "stmt_line": stmt_line + 1,
            "kind": kind,
            "guard": raw_lines[kw_line].strip(),
            "statement": raw_lines[stmt_line].strip(),
        })

    return violations


def scan_repo(root):
    violations = []
    files_scanned = 0
    for hdir in HOST_DIRS:
        abs_dir = os.path.join(root, *hdir.split("/"))
        if not os.path.isdir(abs_dir):
            continue
        for dp, dn, fn in os.walk(abs_dir):
            dn.sort()
            for fname in sorted(fn):
                if not fname.endswith(SRC_EXTS):
                    continue
                full = os.path.join(dp, fname)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                with open(full, "r", encoding="utf-8", errors="replace") as fh:
                    raw = fh.read()
                files_scanned += 1
                violations.extend(scan_text(rel, raw))
    return {"ok": len(violations) == 0, "files_scanned": files_scanned, "violations": violations}


def run_selftest():
    """Rule 3 red-green self-test covering single/multi-line if, else, braces, comments, preprocessor."""
    cases = [
        # (name, code, expected_count)
        ("single_line_if_unmarked_bill",
         "void f() {\n  if (vpv) // VPV-HOOK\n    bill();\n}\n", 1),
        ("multiline_if_tag_on_close_unmarked_bill",
         "void f() {\n  if (vpv &&\n      other) // VPV-HOOK\n    bill(\n      arg);\n}\n", 1),
        ("multiline_if_tag_on_open_unmarked_bill",
         "void f() {\n  if (vpv && // VPV-HOOK\n      other)\n    bill();\n}\n", 1),
        ("multiline_if_tag_on_middle_unmarked_bill",
         "void f() {\n  if (vpv &&\n      mid && // VPV-HOOK\n      other)\n    bill();\n}\n", 1),
        ("else_unmarked_bill",
         "void f() {\n  if (a) { // VPV-HOOK\n    x();\n  } else // VPV-HOOK\n    bill();\n}\n", 1),
        ("else_if_unmarked_bill",
         "void f() {\n  if (a) {\n    x();\n  } else if (vpv) // VPV-HOOK\n    bill();\n}\n", 1),
        ("nested_if_debuglog_shape",
         "void f() {\n  if (!obs) // VPV-HOOK: reason\n  if (!sink && !enabled)\n    return;\n}\n", 1),
        ("if_blank_comment_then_unmarked_bill",
         "void f() {\n  if (vpv) // VPV-HOOK\n\n  // Bill comment\n  bill();\n}\n", 1),
        ("braced_next_line_ok",
         "void f() {\n  if (vpv) // VPV-HOOK\n  { // VPV-HOOK\n    bill();\n  } // VPV-HOOK\n}\n", 0),
        ("braced_same_line_ok",
         "void f() {\n  if (vpv) { // VPV-HOOK\n    bill();\n  } // VPV-HOOK\n}\n", 0),
        ("same_line_tagged_return_ok",
         "bool f() {\n  if (vpv) return true; // VPV-HOOK\n  return false;\n}\n", 0),
        ("next_line_tagged_stmt_ok",
         "bool f() {\n  if (vpv) // VPV-HOOK\n    return true; // VPV-HOOK\n  return false;\n}\n", 0),
        ("unmarked_bill_if_ok",
         "void f() {\n  if (billCond)\n    bill();\n}\n", 0),
        ("comment_or_string_ignored_ok",
         'void f() {\n  // if (vpv) // VPV-HOOK\n  const char* s = "if (vpv) // VPV-HOOK";\n  bill();\n}\n', 0),
        ("preprocessor_else_ignored_ok",
         "#if 1\nint x;\n#else // VPV-HOOK\nint y;\n#endif\n", 0),
        ("if_constexpr_unmarked_bill",
         "void f() {\n  if constexpr (vpv) // VPV-HOOK\n    bill();\n}\n", 1),
    ]
    failed = []
    for name, src, exp in cases:
        got = scan_text(name + ".cpp", src)
        if len(got) != exp:
            failed.append(f"{name}: expected {exp}, got {len(got)} ({got})")
    if failed:
        for line in failed:
            print("SELFTEST FAIL: " + line)
        return 1

    # Also test end-to-end repo scan (RED -> GREEN brace fix).
    tmp = tempfile.mkdtemp(prefix="vpv_f64_test_")
    try:
        fpath = os.path.join(tmp, "src", "VideoProcessor-Lib", "Sample.cpp")
        os.makedirs(os.path.dirname(fpath), exist_ok=True)
        bad = "void f() {\n  if (!VpvHostAccess::Begin()) // VPV-HOOK\n  billCall();\n}\n"
        good = "void f() {\n  if (!VpvHostAccess::Begin()) // VPV-HOOK\n  { // VPV-HOOK\n  billCall();\n  } // VPV-HOOK\n}\n"
        with open(fpath, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(bad)
        r_bad = scan_repo(tmp)
        assert not r_bad["ok"] and len(r_bad["violations"]) == 1, r_bad
        with open(fpath, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(good)
        r_good = scan_repo(tmp)
        assert r_good["ok"] and len(r_good["violations"]) == 0, r_good
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"SELFTEST OK: {len(cases)}/{len(cases)} unit cases + repo red-green passed")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="F64 gate: reject unbraced VPV-HOOK if/else guarding unmarked Bill lines.")
    ap.add_argument("--check", action="store_true", help="Scan host dirs (default mode).")
    ap.add_argument("--selftest", action="store_true", help="Run built-in red-green self-test.")
    ap.add_argument("--root", default=DEFAULT_ROOT, help="Repository root path.")
    ap.add_argument("--json", action="store_true", help="Emit JSON output.")
    args = ap.parse_args(argv)

    if args.selftest:
        return run_selftest()

    res = scan_repo(os.path.abspath(args.root))
    if args.json:
        print(json.dumps(res, indent=2))
    else:
        for v in res["violations"]:
            print(f"  FAIL {v['file']}:{v['line']} (unbraced VPV-HOOK {v['kind']} guards unmarked Bill line {v['stmt_line']}):")
            print(f"       guard: {v['guard']}")
            print(f"       stmt:  {v['statement']}")
        status = "OK" if res["ok"] else "FAIL"
        print(f"unbraced vpv-hook if/else: {len(res['violations'])} violations across {res['files_scanned']} host files; {status}")
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
