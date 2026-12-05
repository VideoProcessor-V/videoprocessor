#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Merge-time drift guard: every Bill line must still be there, or be a registered edit.

Fails (exit 1) when a line of a Bill-owned file at the Bill base commit has been deleted or changed
in the working tree (or --rev), unless it is listed in docs/audit/bill-line-edits.json. Pure additions
always pass. Bill-owned = present at the base commit and not under src/VP-V/ (the same rule as
tools/check_bill_statements.py).

Register (docs/audit/bill-line-edits.json):
  {"schema": 1, "base_ref": "<hash>", "edits": [
     {"file": "<repo path>", "text": "<the base line, exact, without the line ending>",
      "reason": "<why this Bill line is edited in place>", "approval": "<owner or approval id>"}, ...]}
A row covers ONE occurrence of that exact line (repeat the row for repeated lines). A row whose text
no longer matches a deleted/changed base line is STALE and fails the gate, so rows cannot linger.
A deleted Bill file needs one row with "whole_file": true (text may be empty).
Accepted aliases: text = line | base_line | base_text; approval = owner | approval_id; the rows may be
under edits | entries | rows | lines | changes, or be a bare top-level list.

Usage:
  python -I -B tools/check_bill_lines_kept.py [--base REF] [--rev REF] [--root PATH] [--register FILE] [--json]
Exit codes: 0 clean; 1 unregistered edit or stale row; 2 usage / git / register error.
"""
import argparse
import collections
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
VPV_PREFIX = "src/VP-V/"
DEFAULT_REGISTER = "docs/audit/bill-line-edits.json"
DEFAULT_BUDGET = "docs/audit/seam-statements-budget.json"
ROW_KEYS = ("edits", "entries", "rows", "lines", "changes")
TEXT_KEYS = ("text", "line", "base_line", "base_text")
APPROVAL_KEYS = ("approval", "owner", "approval_id")
HUNK_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+\d+(?:,\d+)? @@")


class UsageError(Exception):
    pass


def git(args, root):
    p = subprocess.run(["git", "-c", "core.quotepath=off"] + args, cwd=root,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise UsageError("git %s failed: %s" % (" ".join(args[:3]), p.stderr.decode("utf-8", "replace").strip()))
    return p.stdout


def decode(b):
    return b.decode("utf-8", "replace")


def default_base(root):
    path = os.path.join(root, DEFAULT_BUDGET)
    try:
        with open(path, encoding="utf-8") as fh:
            ref = json.load(fh).get("base_ref")
    except (OSError, ValueError):
        ref = None
    if not ref:
        raise UsageError("no --base given and %s has no base_ref" % DEFAULT_BUDGET)
    return str(ref)


def first(row, keys, default=""):
    for k in keys:
        if k in row and row[k] is not None:
            return str(row[k])
    return default


def load_register(path):
    if not os.path.isfile(path):
        raise UsageError("register not found: %s" % path)
    try:
        with open(path, encoding="utf-8") as fh:
            doc = json.load(fh)
    except ValueError as exc:
        raise UsageError("register is not valid JSON: %s (%s)" % (path, exc))
    rows = doc
    if isinstance(doc, dict):
        rows = None
        for k in ROW_KEYS:
            if isinstance(doc.get(k), list):
                rows = doc[k]
                break
        if rows is None:
            raise UsageError("register has no list under any of %s" % "/".join(ROW_KEYS))
    out = []
    for i, row in enumerate(rows):
        if not isinstance(row, dict) or "file" not in row:
            raise UsageError("register row %d has no 'file'" % i)
        whole = bool(row.get("whole_file"))
        text = first(row, TEXT_KEYS)
        if not whole and not text.strip():
            raise UsageError("register row %d (%s) has no base line text" % (i, row["file"]))
        out.append({"file": str(row["file"]).replace("\\", "/"), "text": text, "whole_file": whole,
                    "reason": first(row, ("reason",)), "approval": first(row, APPROVAL_KEYS), "index": i})
        if not out[-1]["reason"].strip() or not out[-1]["approval"].strip():
            raise UsageError("register row %d (%s) needs a reason and an owner/approval id" % (i, row["file"]))
    return out


def changed_bill_files(root, base, rev):
    """{path: 'M'|'D'} for Bill-owned files whose base content is not fully kept."""
    base_files = set(decode(git(["ls-tree", "-r", "--name-only", "-z", base], root)).split("\0")) - {""}
    args = ["diff", "--name-status", "--no-renames", "-z", base] + ([rev] if rev else [])
    parts = decode(git(args, root)).split("\0")
    out = {}
    for i in range(0, len(parts) - 1, 2):
        status, path = parts[i], parts[i + 1]
        if path in base_files and not path.startswith(VPV_PREFIX) and status[:1] in ("M", "D", "T"):
            out[path] = "D" if status[:1] == "D" else "M"
    return out


def removed_lines(root, base, rev, path):
    """[(base_line_number, text)] for every base line deleted or changed in path."""
    args = ["diff", "-U0", "--no-renames", "--no-color", base] + ([rev] if rev else []) + ["--", path]
    raw = git(args, root).split(b"\n")
    out, lineno, in_hunk = [], 0, False
    for b in raw:
        line = decode(b).rstrip("\r")
        m = HUNK_RE.match(line)
        if m:
            in_hunk, lineno = True, int(m.group(1))
            if m.group(2) == "0":
                lineno += 1
            continue
        if not in_hunk:
            if line.startswith("Binary files"):
                out.append((0, "<binary file changed>"))
            continue
        if line.startswith("-"):
            out.append((lineno, line[1:]))
            lineno += 1
    return out


def run(root, base, rev, register_path):
    rows = load_register(register_path)
    pool = collections.defaultdict(list)
    for r in rows:
        pool[(r["file"], "" if r["whole_file"] else r["text"], r["whole_file"])].append(r)
    changed = changed_bill_files(root, base, rev)
    violations, covered, total = [], 0, 0
    for path in sorted(changed):
        if changed[path] == "D":
            total += 1
            if pool.get((path, "", True)):
                pool[(path, "", True)].pop()
                covered += 1
            else:
                violations.append("DELETED Bill file not registered (needs a whole_file row): %s" % path)
            continue
        for lineno, text in removed_lines(root, base, rev, path):
            if not text.strip():
                continue          # a blank Bill line carries no behaviour
            total += 1
            bucket = pool.get((path, text, False))
            if bucket:
                bucket.pop()
                covered += 1
            else:
                violations.append("UNREGISTERED edit of Bill line %s:%d: %s" % (path, lineno, text.strip()[:140]))
    stale = []
    for key, left in pool.items():
        for r in left:
            stale.append("STALE register row %d (%s): %s" % (
                r["index"], r["file"], "whole file" if r["whole_file"] else r["text"].strip()[:140]))
    return {"base": base, "bill_files_changed": len(changed), "removed_lines": total, "registered": covered,
            "violations": violations, "stale": stale}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--base", help="Bill base commit (default: base_ref of %s)" % DEFAULT_BUDGET)
    ap.add_argument("--rev", help="compare this commit instead of the working tree")
    ap.add_argument("--root", default=os.path.abspath(os.path.join(HERE, "..")), help="repository root")
    ap.add_argument("--register", help="register file (default: %s under --root)" % DEFAULT_REGISTER)
    ap.add_argument("--json", action="store_true", help="print the result as JSON")
    args = ap.parse_args(argv)
    root = os.path.abspath(args.root)
    register = args.register or os.path.join(root, DEFAULT_REGISTER)
    try:
        base = args.base or default_base(root)
        res = run(root, base, args.rev, register)
    except UsageError as exc:
        print("check_bill_lines_kept: error: %s" % exc, file=sys.stderr)
        return 2
    bad = res["violations"] + res["stale"]
    if args.json:
        print(json.dumps(res, indent=1))
    else:
        for v in bad:
            print("  " + v)
        print("bill lines kept: base %s, %d Bill file(s) changed, %d deleted/changed line(s), %d registered, "
              "%d unregistered, %d stale row(s); %s" % (
                  base, res["bill_files_changed"], res["removed_lines"], res["registered"],
                  len(res["violations"]), len(res["stale"]), "FAIL" if bad else "OK"))
        if res["violations"]:
            print("FAIL: a Bill line was deleted or changed. Restore it verbatim and add the VP-V guard before it "
                  "(docs/design/upstream-divergence-register.md), or register the in-place edit in "
                  "%s with a reason and an owner/approval id." % DEFAULT_REGISTER)
        if res["stale"]:
            print("FAIL: a register row no longer matches a deleted/changed Bill line: delete the row.")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
