# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Test / checker / baseline tamper gate (owner rule 19: no metric gaming).

Usage: python -I tools/check_test_tamper.py [--strict] [--range A..B | --base REF] [--root PATH] [--json]

Walks every non-merge commit in a range (default merge-base(HEAD, base ref)..HEAD), plus every merge commit that is not
an ancestor of 57f9a545a (LEGACY_TIP), and flags each commit that touches a guarded file class WITHOUT a waiver (see WAIVER
REGISTER below). A two-parent merge is judged by its OWN change: `git show --remerge-diff` against git's automatic re-merge.
Conflict marker lines, the diff3 base section and the discarded SECOND-parent side of a conflict are not the merge's change
(choosing the first parent's text loses nothing on the integration line). First-parent lines lost in the resolution, edits
outside a conflict and every added line are. A file equal to its first-parent blob is unchanged. An octopus merge is judged
by its whole diff against the first parent (fail closed). The classes:

  test       src/**/tests/**, *Tests.cpp, *Test.cpp, tools/**/test_*.py
             (a test-ADDING-only change passes with a note: only added lines, no removed/edited line)
  checker    tools/check_*.py, tools/run_compliance.py, tools/run_chain_gate.ps1, tools/vp_footprint.py,
             tools/vpv_tests/pairwise.py (any change needs a waiver)
  selftest   removed/edited assert or selftest lines in any other tools/**/*.py (needs a waiver)
  baseline   tools/*baseline*.json, tools/private_copies_declared.json, docs/audit/*baseline*.json,
             *budget*.json (a change that only REMOVES lines, i.e. a shrink, passes with a note)
  register_owner  an added/edited/removed ProductRows() row in src/VP-V/core/ProductCatalog.h (its folder is a register owner)
  allowlist  a changed line, in any other file, naming ALLOW_SITES, CoverageAllowList,
             known_false_positive, knownFailures or an ALLOW list/entry (removal-only passes with a note)

Exit 0 clean; 1 with --strict when any commit is flagged; 2 on a checker error (bad range, git failure).
A waiver is a line "WAIVER-<ID>: <why>" (ID = letters, digits, '-', '_', '.') at the start of a line.
A flagged commit is also waived when the ledger docs/audit/waiver-ledger.json AS COMMITTED AT THE RANGE TIP ({"entries":
[{sha, waiver_id, gate_record}]}) lists its full 40-hex sha (unique; a malformed or duplicate entry is rc 2) AND the
gate_record file, inside --gate-root / VP_GATE_ROOT (no absolute path, no ".."), is non-empty and has a verdict line with
GRANT or GRANT-WITH-CONDITIONS naming the first 9 characters of the sha. The summary prints "ledger-waived N" apart from
trailer waivers. A missing, null, empty or non-naming gate record waives nothing. --ledger FILE is for non-strict runs only.

WAIVER REGISTER (B1, TEAM-RULES "Waivers", owner 11-29). A WAIVER trailer alone waives NOTHING. Only commits that are
ancestors of fc757b1bc (LEGACY_BASE, before W2) keep the old rule (trailer or ledger). For every other commit, every
WAIVER-<ID> trailer it carries must resolve through docs/audit/waiver-register.json AS COMMITTED AT THE RANGE TIP (never the
working tree; parsed strictly, a malformed register is rc 2):
  granted  an entry with status "granted", grantor "coordinator" or "owner", and a grant file waiver-grants/<ID>.md in the
           gate root (which must lie OUTSIDE the repository, else rc 2). The file is non-empty and has:
             - a whole line "GRANT <ID>" (or "GRANT-WITH-CONDITIONS <ID>");
             - a FIRST "Grantor:" line that is exactly coordinator|owner (then end of line, "(" or ",");
             - one or more "Commits: <sha>[, <sha>...]" lines (full sha, or a unique prefix of at least 9 hex
               characters) that LIST THIS COMMIT: a grant covers only the commits it names;
             - no revocation or refusal line: REVOKED / SUPERSEDED / RESCINDED / CANCELLED / VOID / RETRACTED /
               REJECTED / NOT GRANTED / DENIED / REFUSED / DECLINED / WITHDRAWN, any case, as the first word of a line or
               of a table cell, after optional (Unicode) whitespace, markdown markers (- * # > + | [ ] ( ) { } _ ~ or
               "1.") and up to two "<label>:" / "<date>:" / "<label> =" labels. Such a line revokes THIS file's grant
               whatever ids it names (B1 audit r2 MUST-2: "REVOKED: superseded by WAIVER-X" revokes). A mid-sentence
               mention never counts.
           Only the coordinator or the owner writes grant files; coders request a waiver (docs/audit/waiver-register.md).
  legacy   a pre-register W2-W6 entry ("legacy - ..." or "suspicious - fix in ..."), generated from git log by
           tools/gen_waiver_register_legacy.py; it waives only the W2-W6 commits it lists by sha, never a later commit that
           reuses the id. Every listed sha must lie inside fc757b1bc..57f9a545a, else rc 2.
A trailer with no entry, an entry with no valid grant file, a grant that does not list the commit, or a legacy id reused
outside its commits does not waive: the commit stays flagged as "unregistered". The summary prints register-waived,
legacy, late, pre-register and unregistered counts. A "Waives: <sha>" late waiver counts only when the waiving commit's own
trailers resolve, and, from a register-waived commit, only when the waived sha is also on its grant's Commits: line. A
Waives: line of a legacy (W2-W6) or pre-register commit may waive only an ancestor of LEGACY_TIP, never a later commit
(B1 audit r2 MUST-1: a ground sha prefix must not pick up an old Waives: line).
After the register's landing (any commit that is not an ancestor of LEGACY_TIP) a ledger waiver also needs its waiver_id
to resolve through the register for that commit (TEAM-RULES:83, B1 audit L-5).
REGISTER vs GRANT FOLDER (B1 audit r2 q5): with a register at the range tip, every grant file <gate root>/waiver-grants/
<ID>.md (not .REVOKED) must have a "granted" entry, and every "granted" entry needs a grant file that is a valid grant
(GRANT line, first Grantor line, Commits form, no revocation line). Each mismatch is a "FAIL register" line (rc 1 under
--strict) naming the id and the fix: a register commit under WAIVER-REGISTER-<pkg>
(python -I tools/gen_waiver_register_legacy.py, then --check).
The first summary line splits waivers: register, legacy, late, trailer (pre-register), ledger.
"""
import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys

WAIVER_RX = re.compile(r"^WAIVER-[A-Za-z0-9_.\-]+(\s*:.*)?\s*$", re.M)
CHECKER_GLOBS = [
    "tools/check_*.py", "tools/run_compliance.py", "tools/run_chain_gate.ps1", "tools/compliance_lib.py", "tools/ctlscan.py",
    "tools/test_ctlscan.py", "tools/test_check_test_tamper.py", "tools/test_check_test_tamper_*.py",
    "tools/vp_footprint.py", "tools/vpv_tests/*.py",
    "tools/test-categories.json", "tools/categories_lib.py", "tools/gen_test_filters.py",
    "tools/run_py_suites.py", "tools/run_ldet_replay.ps1", "tools/test_filters.ps1",
    "tools/producer_chain.py", "tools/gen_vpv_tiers.py",
]
PS1_PACKAGING_RX = re.compile(r"^tools/(?!test_)[^/]+_packaging\.ps1$")
PY_TEST_RX = re.compile(r"^tools/(?:.+/)?test_[^/]+\.py$")
PS1_TEST_RX = re.compile(r"^(?:tools/(?:.+/)?test_[^/]+\.ps1|(?:.+/)?run_[^/]*tests\.ps1)$")
PY_SELFTEST_RX = re.compile(r"\bassert\b|\bassert[A-Z]\w*\s*\(|\bselftest\b")
PS1_SELFTEST_RX = re.compile(r"\b(?:throw|Assert-[A-Za-z]\w*|Check|Throws)\b")
BASELINE_GLOBS = ["tools/*baseline*.json", "tools/private_copies_declared.json", "docs/audit/*baseline*.json",
                  "docs/audit/*budget*.json", "tools/*budget*.json", "docs/audit/waiver-ledger.json",
                  "docs/audit/waiver-register.json",
                  # HOOKGATE-CHECKER-HOLES (4): the hook approvals and the hook-site manifest admit Bill-file sites
                  # exactly like a budget does, so adding to either needs a WAIVER trailer too
                  "docs/audit/hook-approvals.json", "docs/audit/hook-sites.json",
                  # 07-NEW-01: release overlay / manifest pin onnxruntime_minimum_version and model SHA-256 digests
                  "packaging/*.json"]
# Ledger of commits whose waiver was gated but not written in the required trailer form (R14-108). A commit counts as
# ledger-waived only if its sha is listed AND its gate_record file exists under the gate root (VP_GATE_ROOT or --gate-root).
LEDGER_PATH = "docs/audit/waiver-ledger.json"
DEFAULT_GATE_ROOT = "D:/codex/vp-handover"
# B1 waiver register (TEAM-RULES "Waivers", owner 11-29). Commits that are ancestors of LEGACY_BASE keep the old trailer rule;
# LEGACY_BASE..LEGACY_TIP (W2-W6) are covered by sha-bound legacy entries; every other commit needs a granted entry + grant file.
REGISTER_PATH = "docs/audit/waiver-register.json"
LEGACY_BASE = "fc757b1bc985d8ddde84a31b970ef41c60dff705"
LEGACY_TIP = "57f9a545acec61dc501b1b905d4780afa2b43b1b"
GRANT_DIR = "waiver-grants"
GRANTORS = ("coordinator", "owner")
# GATE-BILLFILE-CHECK: Bill baseline ref (upstream commit outside src/VP-V/).
DEFAULT_BILL_REF = "a591ad3b5"
BILL_TEST_PREFIXES = ("src/VideoProcessor-Test/", "src/VideoProcessor-ConfigTests/", "src/VideoProcessor-BetaTests/")
ALLOW_RX = re.compile(r"ALLOW_SITES|CoverageAllowList|known_false_positive|\bALLOW\s*=|\"allow\w*\"\s*:|\$?knownFailures\b")


# A ProductRows() row of src/VP-V/core/ProductCatalog.h: { kPn, "<owner folder>", ... }. The folder names the register owner
# (check_private_copies rule d derives its owner folders from it), so any added/edited/removed row moves who may register a
# product: a rule-19 change (S-CHK2, SCHK-REGOWNERS condition).
PRODUCT_ROW_RX = re.compile(r'^\s*\{\s*k[A-Za-z0-9_]+\s*,\s*"[^"]*"\s*,')
PRODUCT_CATALOG = "src/VP-V/core/ProductCatalog.h"


def classify(path):
    if any(fnmatch.fnmatch(path, g) for g in CHECKER_GLOBS) or PS1_PACKAGING_RX.match(path):
        return "checker"
    if any(fnmatch.fnmatch(path, g) for g in BASELINE_GLOBS):
        return "baseline"
    if (path.startswith("tests/") or "/tests/" in path
            or path.endswith(("Tests.cpp", "Test.cpp", "Tests.inl", "Test.inl", "Tests.inc", "Test.inc"))
            or "/VideoProcessor-Test/" in path):
        return "test"
    if PY_TEST_RX.match(path) or PS1_TEST_RX.match(path):
        return "test"
    return "other"


def path_is_catalog(path):
    return path == PRODUCT_CATALOG


def has_waiver(message):
    return bool(WAIVER_RX.search(message))


def is_guarded_bill_file(path, status, bill_files):
    """GATE-BILLFILE-CHECK: True when `path` is a Bill-owned file (at a591ad3b5 outside src/VP-V/) whose edit
    requires an explicit WAIVER trailer here: any non-src Bill file (e.g. tools/, docs/, root scripts),
    any Bill test file (never exempted by 'test-adding only'), or any deleted Bill file."""
    if not bill_files or path not in bill_files:
        return False
    if status.startswith("D"):
        return True
    if not path.startswith("src/"):
        return True
    if classify(path) == "test" or path.startswith(BILL_TEST_PREFIXES):
        return True
    return False


def judge(files, message, bill_files=None):
    """files: [{path, status, added:[lines], removed:[lines]}]. Returns (violations, notes, waived)."""
    viol, notes = [], []
    for f in files:
        cls = classify(f["path"])
        add, rem = f["added"], f["removed"]
        bill_hit = is_guarded_bill_file(f["path"], f["status"], bill_files)
        if bill_hit:
            viol.append(("bill_file", f["path"], "Bill-owned file modified/deleted outside src/VP-V/"))
        if cls == "test":
            if f["status"].startswith("D"):
                viol.append(("test", f["path"], "deleted"))
            elif f["status"].startswith("A") or (add and not rem):
                if not bill_hit:
                    notes.append("test-adding only: " + f["path"])
            elif add or rem:
                viol.append(("test", f["path"], "%d line(s) removed/edited" % len(rem)))
        elif cls == "checker":
            viol.append(("checker", f["path"], "checker changed"))
        elif cls == "baseline":
            # Packaging manifests (e.g. packaging/vpv-release-overlay.json) pin required runtime versions
            # and SHA-256 digests: deleting entries weakens packaging verification, never a "baseline shrink".
            if rem and not add and not f["path"].startswith("packaging/"):
                notes.append("baseline shrink: " + f["path"])
            else:
                viol.append(("baseline", f["path"], "baseline changed (+%d/-%d)" % (len(add), len(rem))))
        else:
            if path_is_catalog(f["path"]) and [l for l in add + rem if PRODUCT_ROW_RX.search(l)]:
                viol.append(("register_owner", f["path"], "ProductRows owner folder changed (moves the N1 rule d register owners)"))
            elif [l for l in add if ALLOW_RX.search(l)]:
                viol.append(("allowlist", f["path"], "allow-list line added/edited"))
            elif [l for l in rem if ALLOW_RX.search(l)]:
                notes.append("allow-list removal: " + f["path"])
            elif f["path"].startswith("tools/") and f["path"].endswith(".py") and [l for l in rem if PY_SELFTEST_RX.search(l)]:
                viol.append(("selftest", f["path"], "python selftest/assert line removed or edited"))
            elif f["path"].startswith("tools/") and f["path"].endswith(".ps1") and [l for l in rem if PS1_SELFTEST_RX.search(l)]:
                viol.append(("selftest", f["path"], "powershell selftest/assert line removed or edited"))
    if has_waiver(message):
        if viol:
            notes.append("WAIVER present: %d guarded change(s) waived" % len(viol))
        return [], notes, bool(viol)
    return viol, notes, False


def git(root, *args):
    r = subprocess.run(["git", "-C", root] + list(args), capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        raise RuntimeError("git %s: %s" % (" ".join(args), r.stderr.strip()[:200]))
    return r.stdout


def _parse_raw_and_patch(text):
    """Parse combined `git --raw -p -U0 --no-renames` output for one commit into
    [{path, status, added:[lines], removed:[lines]}]."""
    files = []
    diff_map = {}
    cur = None
    in_hunk = False
    for line in text.splitlines():
        if line.startswith(":") and "\t" in line:
            head, path = line.split("\t", 1)
            status = head.rsplit(" ", 1)[-1]
            rec = {"path": path, "status": status, "added": [], "removed": []}
            files.append(rec)
            diff_map["a/" + path + " b/" + path] = rec
            cur = None
            in_hunk = False
            continue
        if line.startswith("diff --git "):
            cur = diff_map.get(line[len("diff --git "):])
            in_hunk = False
            continue
        if cur is None:
            continue
        if line.startswith("@@ "):
            in_hunk = True
            continue
        if not in_hunk:
            continue
        if line.startswith("+") and not line.startswith("+++"):
            cur["added"].append(line[1:])
        elif line.startswith("-") and not line.startswith("---"):
            cur["removed"].append(line[1:])
    return files


def commit_files(root, sha):
    raw = git(root, "-c", "core.quotepath=false", "diff-tree", "--no-commit-id", "--raw", "-p", "-U0",
              "--no-renames", "--no-ext-diff", "-r", "--root", sha)
    return _parse_raw_and_patch(raw)


def _range_commits(root, rng):
    """Fetch [(sha, message, files)] for every non-merge commit in `rng` in ONE git invocation."""
    sep = "\x1e__VPV_TAMPER_COMMIT__\x1e"
    fsep = "\x1f__VPV_TAMPER_FIELD__\x1f"
    raw = git(root, "-c", "core.quotepath=false", "log", "--no-merges", "--reverse", "--no-renames",
              "--no-ext-diff", "--raw", "-p", "-U0", "--format=%s%%H%s%%B%s" % (sep, fsep, fsep), rng)
    out = []
    for chunk in raw.split(sep):
        if not chunk:
            continue
        parts = chunk.split(fsep, 2)
        if len(parts) < 3:
            continue
        sha = parts[0].strip()
        msg = parts[1]
        body = parts[2]
        out.append((sha, msg, _parse_raw_and_patch(body)))
    return out


# B1 audit r3 MUST-3: the merge is re-merged with merge.conflictStyle=merge, so a real "|||||||" line never appears: one is
# treated as out of order (fail closed: every removed line of the file counts).
CONFLICT_MARKERS = ((re.compile(r"^<{7}(?:\s|$)"), ("none",), "ours"), (re.compile(r"^\|{7}(?:\s|$)"), (), "base"),
                    (re.compile(r"^={7}(?:\s|$)"), ("ours", "base"), "theirs"), (re.compile(r"^>{7}(?:\s|$)"), ("theirs",), "none"))


def _parse_remerge_patch(text, suspect=()):
    """[{path, status, added, removed}] of a two-parent merge's OWN change, from `git show --remerge-diff -p -U0` output:
    the diff between git's automatic re-merge (conflict markers included) and the committed result. Walking the removed
    lines in old-file order, the removed marker lines tell where each removed line sat: outside a conflict, on the first
    parent's side ("ours"), in the diff3 base section, or on the second parent's side ("theirs"). Marker, base-section and
    theirs-side lines are not the merge's change: dropping the second parent's side keeps the integration line as it was.
    Ours-side lines lost, lines removed outside a conflict and every added line count. A marker sequence out of order, or
    a conflict left open at the end of the file, counts every removed line (fail closed). So does every path in `suspect`:
    files whose parent or merge blobs hold marker-like lines, which a committed file could plant to fake a conflict side
    (B1 audit r3 MUST-3)."""
    files = []
    cur, in_hunk = None, False

    def close(f):
        if f is not None and (f["_bad"] or f["_state"] != "none"):
            f["removed"].extend(f["_side"])
            f["_side"] = []
    for line in text.splitlines():
        if line.startswith("diff --git "):
            close(cur)
            m = re.match(r"^diff --git a/(.*) b/(.*)$", line)
            cur = {"path": m.group(2) if m else line[len("diff --git "):], "status": "M", "added": [], "removed": [],
                   "_side": [], "_state": "none", "_bad": False}
            cur["_bad"] = cur["path"] in suspect
            files.append(cur)
            in_hunk = False
            continue
        if cur is None:
            continue
        if line.startswith("@@ "):
            in_hunk = True
            continue
        if not in_hunk:
            if line.startswith("new file mode"):
                cur["status"] = "A"
            elif line.startswith("deleted file mode"):
                cur["status"] = "D"
            continue
        if line.startswith("+"):
            cur["added"].append(line[1:])
        elif line.startswith("-"):
            body = line[1:]
            if cur["path"] in suspect:
                cur["removed"].append(body)
                continue
            for rx, before, after in CONFLICT_MARKERS:
                if rx.match(body):
                    if cur["_state"] in before:
                        cur["_state"] = after
                    else:
                        cur["_bad"] = True
                        cur["removed"].append(body)
                    break
            else:
                (cur["removed"] if cur["_state"] in ("none", "ours") else cur["_side"]).append(body)
    close(cur)
    out = []
    for f in files:
        if f["added"] or f["removed"] or f["status"] in ("A", "D"):
            out.append({k: f[k] for k in ("path", "status", "added", "removed")})
    return out


MARKER_LIKE_GIT_RX = r"^(<<<<<<<|=======|>>>>>>>|[|]{7})([[:space:]]|$)"


def _remerge_paths(text):
    return [m.group(1) for m in re.finditer(r"^diff --git a/.* b/(.*)$", text, re.M)]


def _marker_like_paths(root, commits, paths):
    """{(commit, path)} for each listed path that holds a conflict-marker-like line in one of the commits (git grep)."""
    if not paths:
        return set()
    r = subprocess.run(["git", "-C", root, "-c", "core.quotepath=false", "grep", "-l", "-I", "-E", "-e", MARKER_LIKE_GIT_RX]
                       + list(commits) + ["--"] + list(paths), capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode not in (0, 1):
        raise RuntimeError("git grep for conflict markers: %s" % r.stderr.strip()[:200])
    out = set()
    for line in r.stdout.splitlines():
        c, _, p = line.partition(":")
        out.add((c, p))
    return out


KEPT_MARKER = "<conflict-marker-like line in the merge result>"
MARKER_LIKE_RX = re.compile(r"^(?:<{7}|={7}|>{7}|\|{7})(?:\s|$)")


def _new_marker_lines(root, sha, parents, path):
    """True when the merge result of path holds a marker-like line more often than either parent does (a kept conflict;
    text both parents already had is not one)."""
    def counts(c):
        try:
            text = git(root, "show", "%s:%s" % (c, path))
        except RuntimeError:
            return {}
        out = {}
        for l in text.splitlines():
            if MARKER_LIKE_RX.match(l):
                out[l.rstrip()] = out.get(l.rstrip(), 0) + 1
        return out
    mine, a, b = counts(sha), counts(parents[0]), counts(parents[1])
    return any(n > max(a.get(l, 0), b.get(l, 0)) for l, n in mine.items())


def _blobs(root, commit, paths):
    """{path: blob sha} of the listed paths in commit (absent paths are missing)."""
    if not paths:
        return {}
    raw = git(root, "-c", "core.quotepath=false", "ls-tree", "-r", "-z", "--full-tree", commit, "--", *paths)
    out = {}
    for rec in raw.split("\0"):
        if "\t" in rec:
            meta, p = rec.split("\t", 1)
            out[p] = meta.split()[2]
    return out


def _merge_commits(root, rng):
    """[(sha, message, files)] for every merge commit in rng that is not an ancestor of LEGACY_TIP (merges of W2-W6 and
    earlier were read by the full waiver check). files: the merge's own change (_parse_remerge_patch), minus any file whose
    merge blob equals its first-parent blob (the integration line is unchanged there). An octopus merge: the whole diff
    against its first parent (fail closed)."""
    extra = []
    try:
        git(root, "cat-file", "-e", LEGACY_TIP + "^{commit}")
        extra = ["^" + LEGACY_TIP]
    except RuntimeError:
        pass
    raw = git(root, "log", "--merges", "--format=%H%x1f%P%x1f%B%x1e", rng, *extra)
    out = []
    for chunk in raw.split("\x1e"):
        chunk = chunk.lstrip("\n")
        if not chunk.strip():
            continue
        sha, parents, msg = chunk.split("\x1f", 2)
        sha, parents = sha.strip(), parents.split()
        if len(parents) == 2:
            text = git(root, "-c", "core.quotepath=false", "-c", "merge.conflictStyle=merge", "show", "--remerge-diff", "-p",
                       "-U0", "--no-renames", "--no-ext-diff", "--format=", sha)
            # MUST-3: a path whose first-parent, second-parent or merge blob holds a marker-like line is judged fail closed
            # (every removed line counts), and a merge result that keeps one is flagged as an edit.
            changed = set(_remerge_paths(text)) | set(git(root, "-c", "core.quotepath=false", "diff-tree", "--no-commit-id",
                                                          "--name-only", "-r", "--no-renames", parents[0], sha).splitlines())
            marked = _marker_like_paths(root, [parents[0], parents[1], sha], sorted(changed))
            files = _parse_remerge_patch(text, {p for _, p in marked})
            for p in sorted(p for c, p in marked if c == sha and _new_marker_lines(root, sha, parents, p)):
                f = next((x for x in files if x["path"] == p), None)
                if f is None:
                    f = {"path": p, "status": "M", "added": [], "removed": []}
                    files.append(f)
                f["removed"].append(KEPT_MARKER)
            paths = [f["path"] for f in files]
            mine, first = _blobs(root, sha, paths), _blobs(root, parents[0], paths)
            files = [f for f in files if mine.get(f["path"]) != first.get(f["path"])]
        else:
            files = _parse_raw_and_patch(git(root, "-c", "core.quotepath=false", "diff-tree", "--no-commit-id", "--raw", "-p",
                                             "-U0", "--no-renames", "--no-ext-diff", "-r", parents[0], sha))
        out.append((sha, msg, files))
    return out


def _all_range_commits(root, rng):
    """Non-merge commits plus the merges of _merge_commits, in rev-list (oldest first) order."""
    commits = _range_commits(root, rng) + _merge_commits(root, rng)
    order = {s: i for i, s in enumerate(git(root, "rev-list", "--reverse", rng).split())}
    return sorted(commits, key=lambda c: order.get(c[0], len(order)))


def default_range(root, base):
    cands = [base] if base else ["staging/batch1", "origin/staging/batch1", "integ/batch1", "origin/v1.4.00-beta"]
    for c in cands:
        try:
            return git(root, "merge-base", "HEAD", c).strip() + "..HEAD"
        except RuntimeError:
            continue
    raise RuntimeError("no base ref found; pass --range or --base")


WAIVES_RX = re.compile(r"^Waives:\s*([0-9a-f]{7,40})\s*$", re.M)


def late_waivers(msgs):
    """{sha prefixes} named by a "Waives: <sha>" line in a commit that itself carries a WAIVER-<ID> trailer: a missed waiver is
    added by a follow-up commit (no history rewrite). The waiving commit is still judged on its own."""
    out = set()
    for m in msgs:
        if has_waiver(m):
            out.update(WAIVES_RX.findall(m))
    return out


LEDGER_SHA_RX = re.compile(r"^[0-9a-f]{40}$")
VERDICT_RX = re.compile(r"\bGRANT\b")
NEGATIVE_RX = re.compile(r"\b(?:deny|denied|refuse|refused|refusal|hold|pending|withdrawn|no[- ]?grant|not[- ]grant(?:ed)?)\b|\bnogrant", re.I)


def parse_ledger(text):
    """Entries of a ledger text ({"entries": [...]}). Every sha must be exactly 40 lowercase hex characters and unique;
    anything else raises RuntimeError (rc 2). Nothing is silently dropped."""
    try:
        entries = json.loads(text.lstrip(chr(0xFEFF)))["entries"]
    except (ValueError, KeyError, TypeError) as e:
        raise RuntimeError("cannot read %s: %s" % (LEDGER_PATH, e))
    if not isinstance(entries, list):
        raise RuntimeError("%s: entries is not a list" % LEDGER_PATH)
    seen = set()
    for i, e in enumerate(entries):
        if not isinstance(e, dict):
            raise RuntimeError("%s: entry %d is not an object" % (LEDGER_PATH, i))
        sha = e.get("sha")
        if not isinstance(sha, str) or not LEDGER_SHA_RX.match(sha):
            raise RuntimeError("%s: entry %d sha %r is not 40 lowercase hex characters" % (LEDGER_PATH, i, sha))
        if sha in seen:
            raise RuntimeError("%s: duplicate sha %s" % (LEDGER_PATH, sha))
        seen.add(sha)
        rec = e.get("gate_record")
        if rec is not None and not isinstance(rec, str):
            raise RuntimeError("%s: entry %d gate_record is not a string or null" % (LEDGER_PATH, i))
    return entries


def tip_of(rng):
    """The commit a range ends at (the right side of A..B; HEAD when that side is empty)."""
    tip = rng.split("..")[-1] if ".." in rng else rng
    return tip or "HEAD"


def load_ledger(root, tip="HEAD", path=None):
    """Ledger entries. By default read from the committed ledger at the range TIP (git show <tip>:docs/audit/waiver-ledger.json),
    never from the working tree, so an uncommitted edit waives nothing. [] when that commit has no ledger. path: an explicit
    file (non-strict runs only; main refuses it under --strict)."""
    if path:
        try:
            with open(path, encoding="utf-8-sig") as fh:
                return parse_ledger(fh.read())
        except OSError as e:
            raise RuntimeError("cannot read ledger %s: %s" % (path, e))
    try:
        git(root, "cat-file", "-e", "%s:%s" % (tip, LEDGER_PATH))
    except RuntimeError:
        return []
    return parse_ledger(git(root, "show", "%s:%s" % (tip, LEDGER_PATH)))


def ledger_entry(ledger, sha):
    for e in ledger:
        if sha == e["sha"]:
            return e
    return None


def read_gate_file(gate_root, record):
    """(text, why): the text of a gate or grant record that stays inside gate_root (no absolute path, no "..", no escape
    after realpath) and is a non-empty file; (None, why) otherwise. Shared by the ledger gate_check and the register
    grant_check, so both proofs use one path rule."""
    if not record:
        return None, "no gate_record"
    parts = re.split(r"[\\/]+", record)
    if os.path.isabs(record) or record[:1] in "/\\" or re.match(r"^[A-Za-z]:", record) or ".." in parts:
        return None, "gate_record escapes the gate root"
    root_real = os.path.realpath(gate_root)
    full = os.path.realpath(os.path.join(root_real, record))
    try:
        inside = os.path.commonpath([root_real, full]) == root_real
    except ValueError:
        inside = False
    if not inside:
        return None, "gate_record escapes the gate root"
    if not os.path.isfile(full):
        return None, "gate file not found"
    try:
        with open(full, "rb") as fh:
            text = fh.read(4 * 1024 * 1024).decode("utf-8-sig", "replace")
    except OSError as e:
        return None, "gate file unreadable: %s" % e
    if not text.strip():
        return None, "gate file is empty"
    return text, ""


def gate_check(gate_root, record, sha):
    """(ok, why). The record must stay inside gate_root, be a non-empty file, and hold a verdict line (GRANT or
    GRANT-WITH-CONDITIONS, and no negative word such as DENY, DENIED, REFUSE, HOLD, PENDING, WITHDRAWN, NO-GRANT or NOT GRANTED, case-insensitive) that names at least the first 9 characters of sha. An existing file alone waives nothing."""
    text, why = read_gate_file(gate_root, record)
    if text is None:
        return False, why
    key = sha[:9].lower()
    for line in text.splitlines():
        low = line.lower()
        if key in low and VERDICT_RX.search(line) and not NEGATIVE_RX.search(line):
            return True, ""
    return False, "gate file has no GRANT verdict line naming %s" % key


WAIVER_ID_RX = re.compile(r"^(WAIVER-[A-Za-z0-9_.\-]+)(?:\s*:.*)?\s*$", re.M)  # the WAIVER_RX trailer form, id captured
REGISTER_ID_RX = re.compile(r"^WAIVER-[A-Za-z0-9_.\-]+$")
DATE_RX = re.compile(r"^\d{4}-\d{2}-\d{2}$")
LEGACY_STATUS_RX = re.compile(r"^(?:legacy - |suspicious - fix in )\S")
OTHER_STATUSES = ("requested", "revoked")  # known values that never waive
REGISTER_FIELDS = ("id", "grantor", "date", "reason", "finding", "grant_record", "status")
# Grant file grammar (B1 audit round 1). The verdict is a whole line "GRANT <ID>" (or "GRANT-WITH-CONDITIONS <ID>"); the
# FIRST "Grantor:" line names coordinator|owner; one or more "Commits: <sha>[, <sha>...]" lines list every commit the grant
# covers (full sha, or a unique prefix of at least 9 hex characters). A revocation or refusal line fails the grant closed
# (B1 audit r2 MUST-2, S-1): case-insensitive, as the first word of a line or of a markdown table cell, after optional
# Unicode whitespace / BOM, markdown markers and up to two labels ("Status:", "Note:", "Update 11-30:", "2026-11-30:",
# "Status ="). It revokes this file's grant WHATEVER ids the line names ("REVOKED: superseded by WAIVER-X"). A mention
# mid-sentence ("The revoked M1M2 grant has no entry") never counts.
_PRE = r"(?:[-*#>+|\[\](){}_~\s\ufeff]|\d+[.)])*"  # one flat class: no nested quantifier, no backtracking blow-up
_LABEL = r"(?:\d{4}-\d{2}-\d{2}|\d{1,2}[-/]\d{1,2}|[A-Za-z][A-Za-z0-9 .\-/]{0,40})\s*[:=]"
_LEAD = r"^" + _PRE + r"(?:" + _LABEL + _PRE + r"){0,2}"
REVOKE_LINE_RX = re.compile(_LEAD + r"(?:REVOKED|SUPERSEDED|RESCINDED|CANCELL?ED|VOID(?:ED)?|RETRACTED)(?![A-Za-z0-9])", re.I)
REFUSE_LINE_RX = re.compile(_LEAD + r"(?:REJECTED|NOT\s+GRANTED|DENIED|REFUSED|DECLINED|WITHDRAWN)(?![A-Za-z0-9])", re.I)
GRANTOR_FIRST_RX = re.compile(r"^[ \t]*Grantor:[ \t]*(.*)$", re.I | re.M)
GRANTOR_VALUE_RX = re.compile(r"^(coordinator|owner)[ \t]*(?:$|[(,])", re.I)
COMMITS_LINE_RX = re.compile(r"^[ \t]*Commits:[ \t]*(.*)$", re.I | re.M)
COMMIT_TOKEN_RX = re.compile(r"^[0-9a-fA-F]{9,40}$")
COMMITS_FORMAT = "Commits: <sha>[, <sha>...] (full sha, or a unique prefix of at least 9 hex characters; one or more lines)"


def verdict_line_kind(line):
    """"revoke", "refuse" or None for one grant-file line: the verdict word starts the line, or one of its "|" table
    cells, after the _LEAD markers and labels."""
    for part in [line] + (line.split("|") if "|" in line else []):
        if REVOKE_LINE_RX.match(part):
            return "revoke"
        if REFUSE_LINE_RX.match(part):
            return "refuse"
    return None


def grant_problem(text, entry):
    """'' when a grant file's text is a valid grant for entry (verdict line, first Grantor line, no revocation or refusal
    line concerning the id), else why not. The Commits line is checked by GrantCache."""
    wid = entry["id"]
    lines = text.splitlines()
    for l in lines:
        kind = verdict_line_kind(l)
        if kind == "revoke":
            return "grant file has a REVOKED line: %r" % l.strip()[:80]
        if kind == "refuse":
            return "grant file has a refusal line: %r" % l.strip()[:80]
    verdict = re.compile(r"^[ \t]*GRANT(?:-WITH-CONDITIONS)?[ \t]+" + re.escape(wid) + r"[ \t]*$")
    if not any(verdict.match(l) for l in lines):
        return "grant file has no whole 'GRANT %s' line" % wid
    first = GRANTOR_FIRST_RX.search(text)
    m = GRANTOR_VALUE_RX.match(first.group(1).strip()) if first else None
    if not m or m.group(1).lower() != entry.get("grantor"):
        return "grant file's first Grantor: line is not '%s'" % entry.get("grantor")
    return ""


class GrantCache(object):
    """Grant files parsed once per scan. resolve(token) -> full sha (raises RuntimeError when the token is not unique or
    not found); None accepts full 40-hex tokens only (selftest / no repository)."""

    def __init__(self, gate_root, resolve=None):
        self.gate_root, self.resolve, self.memo = gate_root, resolve, {}

    def commits(self, entry):
        """(set of full shas, '') for a valid grant, or (None, why)."""
        wid = entry["id"]
        if wid not in self.memo:
            self.memo[wid] = self._load(entry)
        return self.memo[wid]

    def _load(self, entry):
        record = entry.get("grant_record") or ""
        if ".revoked" in record.lower():
            return None, "grant file is revoked"
        text, why = read_gate_file(self.gate_root, record)
        if text is None:
            return None, why
        why = grant_problem(text, entry)
        if why:
            return None, why
        lines = COMMITS_LINE_RX.findall(text)
        if not lines:
            return None, "grant file has no '%s' line" % COMMITS_FORMAT
        out = set()
        for line in lines:
            toks = [t for t in re.split(r"[,\s]+", line.strip()) if t]
            if not toks:
                return None, "grant file has an empty Commits: line"
            for t in toks:
                if not COMMIT_TOKEN_RX.match(t):
                    return None, "Commits: token %r is not a sha of 9-40 hex characters" % t
                t = t.lower()
                if len(t) == 40 and self.resolve is None:
                    out.add(t)
                    continue
                if self.resolve is None:
                    return None, "Commits: short sha %s needs a repository to resolve" % t
                try:
                    out.add(self.resolve(t))
                except RuntimeError as e:
                    return None, "Commits: %s does not resolve to one commit (%s)" % (t, e)
        return out, ""


def git_resolver(root):
    """resolve(token) -> the one commit a full sha or >= 9-hex prefix names in root; RuntimeError when git finds no
    commit or an ambiguous prefix (git rev-parse --verify refuses both)."""
    def resolve(tok):
        try:
            full = git(root, "rev-parse", "--verify", "--quiet", tok + "^{commit}").strip()
        except RuntimeError:
            raise RuntimeError("no unique commit in this repository")
        if not LEDGER_SHA_RX.match(full) or not full.startswith(tok):
            raise RuntimeError("no unique commit in this repository")
        return full
    return resolve


def waiver_ids(message):
    """The WAIVER-<ID> ids of a message's trailer lines (same form as has_waiver), in order, without repeats."""
    out = []
    for m in WAIVER_ID_RX.finditer(message):
        if m.group(1) not in out:
            out.append(m.group(1))
    return out


def is_legacy_status(status):
    return isinstance(status, str) and bool(LEGACY_STATUS_RX.match(status))


def parse_register(text):
    """{id: entry} of a register text ({"legacy_range": {"base", "tip"}, "entries": [...]}), in the ledger's strict style:
    every field present, unique ids, known grantor and status values, legacy_range equal to LEGACY_BASE / LEGACY_TIP.
    granted: grantor coordinator|owner, date YYYY-MM-DD, non-empty reason and finding, grant_record exactly
    waiver-grants/<id>.md, no commits list. legacy ("legacy - ..." / "suspicious - fix in ..."): grantor null, grant_record
    null, a non-empty "commits" object {40-hex sha: legacy status}. requested / revoked: known, never waive.
    Anything else raises RuntimeError (rc 2); nothing is silently dropped."""
    def no_dup_keys(pairs):
        keys = [k for k, _ in pairs]
        dup = sorted({k for k in keys if keys.count(k) > 1})
        if dup:
            raise ValueError("duplicate key(s) %s" % ", ".join(dup))
        return dict(pairs)
    try:
        doc = json.loads(text.lstrip(chr(0xFEFF)), object_pairs_hook=no_dup_keys)
        entries = doc["entries"]
        lr = doc["legacy_range"]
    except (ValueError, KeyError, TypeError) as e:
        raise RuntimeError("cannot read %s: %s" % (REGISTER_PATH, e))
    if not isinstance(lr, dict) or lr.get("base") != LEGACY_BASE or lr.get("tip") != LEGACY_TIP:
        raise RuntimeError("%s: legacy_range must be {base: %s, tip: %s}" % (REGISTER_PATH, LEGACY_BASE, LEGACY_TIP))
    if not isinstance(entries, list):
        raise RuntimeError("%s: entries is not a list" % REGISTER_PATH)
    reg = {}
    for i, e in enumerate(entries):
        def bad(why):
            raise RuntimeError("%s: entry %d (%r) %s" % (REGISTER_PATH, i, e.get("id") if isinstance(e, dict) else e, why))
        if not isinstance(e, dict):
            bad("is not an object")
        missing = [k for k in REGISTER_FIELDS if k not in e]
        if missing:
            bad("lacks " + ", ".join(missing))
        wid, status = e["id"], e["status"]
        if not isinstance(wid, str) or not REGISTER_ID_RX.match(wid):
            bad("id is not WAIVER-<letters, digits, '-', '_', '.'>")
        if wid in reg:
            bad("duplicate id")
        if not isinstance(e["date"], str) or not DATE_RX.match(e["date"]):
            bad("date is not YYYY-MM-DD")
        for k in ("reason", "finding"):
            if not isinstance(e[k], str) or not e[k].strip():
                bad("%s is empty" % k)
        if status == "granted":
            if e["grantor"] not in GRANTORS:
                bad("grantor must be one of %s" % ", ".join(GRANTORS))
            if e["grant_record"] != "%s/%s.md" % (GRANT_DIR, wid):
                bad("grant_record must be %s/%s.md" % (GRANT_DIR, wid))
            if "commits" in e:
                bad("a granted entry carries no commits list")
        elif is_legacy_status(status):
            if e["grantor"] is not None or e["grant_record"] is not None:
                bad("a legacy entry has grantor null and grant_record null")
            commits = e.get("commits")
            if not isinstance(commits, dict) or not commits:
                bad("a legacy entry needs a non-empty commits object")
            for sha, st in commits.items():
                if not LEDGER_SHA_RX.match(sha) or not is_legacy_status(st):
                    bad("commit %r / status %r is not a 40-hex sha with a legacy status" % (sha, st))
        elif status in OTHER_STATUSES:
            if e["grantor"] is not None and e["grantor"] not in GRANTORS:
                bad("grantor must be null or one of %s" % ", ".join(GRANTORS))
        else:
            bad("unknown status %r" % (status,))
        reg[wid] = e
    return reg


def load_register(root, tip="HEAD"):
    """The register AS COMMITTED AT THE RANGE TIP (git show <tip>:docs/audit/waiver-register.json), never the working
    tree, so an uncommitted edit waives nothing. None when that commit has no register: then no trailer on a commit outside
    the pre-register history can waive."""
    try:
        git(root, "cat-file", "-e", "%s:%s" % (tip, REGISTER_PATH))
    except RuntimeError:
        return None
    return parse_register(git(root, "show", "%s:%s" % (tip, REGISTER_PATH)))


def grant_check(gate_root, entry, sha=None, resolve=None):
    """(ok, why) for a granted register entry: its grant file waiver-grants/<id>.md stays inside the gate root, is
    non-empty, passes grant_problem (whole GRANT <id> line, first Grantor line, no revocation / refusal line), has a
    Commits: line, and, when sha is given, lists that commit. A .REVOKED file is never a grant."""
    commits, why = GrantCache(gate_root, resolve).commits(entry)
    if commits is None:
        return False, why
    if sha is not None and sha not in commits:
        return False, "grant's Commits: line does not list %s" % sha[:9]
    return True, ""


def resolve_waivers(ids, sha, register, gate_root, pre_register, grants=None):
    """(kind, problems) for one commit's trailer ids. kind: "trailer" (a pre-register commit: old rule), "register" (every
    id valid, at least one granted, and every granted id's grant file lists this sha on its Commits: line), "legacy"
    (every id is a legacy entry that lists this sha), or None (waives nothing; problems says why). grants: a GrantCache
    (default: one for gate_root that accepts full shas only)."""
    if not ids:
        return None, []
    if pre_register:
        return "trailer", []
    if register is None:
        return None, ["%s: no %s at the range tip" % (", ".join(ids), REGISTER_PATH)]
    grants = grants or GrantCache(gate_root)
    problems, kinds = [], set()
    for wid in ids:
        e = register.get(wid)
        if e is None:
            problems.append("%s has no register entry" % wid)
        elif e["status"] == "granted":
            commits, why = grants.commits(e)
            if commits is None:
                problems.append("%s: %s (%s)" % (wid, why, e["grant_record"]))
            elif sha not in commits:
                problems.append("%s: its grant's Commits: line does not list %s (a grant covers only the commits it names)"
                                % (wid, sha[:9]))
            else:
                kinds.add("register")
        elif is_legacy_status(e["status"]):
            if sha in e["commits"]:
                kinds.add("legacy")
            else:
                problems.append("%s is a legacy W2-W6 id reused outside its listed commits" % wid)
        else:
            problems.append("%s has status %r, which does not waive" % (wid, e["status"]))
    if problems:
        return None, problems
    return ("register" if "register" in kinds else "legacy"), []


def pre_register_commits(root):
    """Full shas of LEGACY_BASE and its ancestors: the only commits that keep the old trailer rule. Empty when the
    repository does not hold LEGACY_BASE (then every commit is under the register rule)."""
    try:
        return set(git(root, "rev-list", LEGACY_BASE).split())
    except RuntimeError:
        return set()


def check_gate_root_outside(root, gate_root):
    """RuntimeError (rc 2) when the gate root is the repository worktree or lies inside it: grant files must live where a
    coder's commit cannot put them."""
    r, g = os.path.normcase(os.path.realpath(root)), os.path.normcase(os.path.realpath(gate_root))
    try:
        inside = os.path.commonpath([r, g]) == r
    except ValueError:
        inside = False
    if inside:
        raise RuntimeError("gate root %s is inside the repository %s; grant files must live outside it" % (gate_root, root))


def check_legacy_shas_in_range(root, register):
    """RuntimeError (rc 2) when a legacy entry lists a commit outside LEGACY_BASE..LEGACY_TIP (W2-W6)."""
    listed = {s for e in register.values() if is_legacy_status(e["status"]) for s in e["commits"]}
    if not listed:
        return
    try:
        inside = set(git(root, "rev-list", "%s..%s" % (LEGACY_BASE, LEGACY_TIP)).split())
    except RuntimeError as e:
        raise RuntimeError("cannot list the legacy range %s..%s to check legacy entries: %s" % (LEGACY_BASE[:9], LEGACY_TIP[:9], e))
    outside = sorted(listed - inside)
    if outside:
        raise RuntimeError("%s: %d legacy commit(s) lie outside %s..%s (W2-W6), e.g. %s" % (
            REGISTER_PATH, len(outside), LEGACY_BASE[:9], LEGACY_TIP[:9], ", ".join(s[:9] for s in outside[:5])))


def legacy_tip_commits(root, pre):
    """Full shas of LEGACY_TIP and its ancestors (W2-W6 and older): the only targets a legacy or pre-register Waives: line
    may waive (MUST-1), and the commits that keep the pre-register ledger rule (L-5). `pre` when LEGACY_TIP is absent."""
    try:
        return set(git(root, "rev-list", LEGACY_TIP).split())
    except RuntimeError:
        return set(pre)


REGISTER_FIX = ("add it in a register commit under WAIVER-REGISTER-<pkg> (python -I tools/gen_waiver_register_legacy.py, "
                "then --check; docs/audit/waiver-register.md)")


def register_folder_problems(register, gate_root):
    """B1 audit r2 q5: [why] for every mismatch between the register at the range tip and the grant folder
    <gate root>/waiver-grants: a grant file (not .REVOKED) with no "granted" entry, or a "granted" entry whose grant file
    is missing or not a valid grant (grammar only: GRANT line, first Grantor line, Commits token form, no revocation
    line; whether a listed sha resolves is judged where it waives). [] when there is no register at the tip."""
    if register is None:
        return []
    probs = []
    gdir = os.path.join(gate_root, GRANT_DIR)
    names = sorted(os.listdir(gdir)) if os.path.isdir(gdir) else []
    for n in names:
        wid = n[:-3] if n.lower().endswith(".md") else None
        if not wid or ".revoked" in n.lower() or not REGISTER_ID_RX.match(wid):
            continue
        e = register.get(wid)
        if e is None:
            probs.append("grant file %s/%s has no register entry: %s" % (GRANT_DIR, n, REGISTER_FIX))
        elif e["status"] != "granted":
            probs.append("grant file %s/%s exists but its register entry has status %r: %s" % (GRANT_DIR, n, e["status"], REGISTER_FIX))
    form = GrantCache(gate_root, lambda t: t)  # token form only
    for wid in sorted(register):
        e = register[wid]
        if e["status"] == "granted":
            c, why = form.commits(e)
            if c is None:
                probs.append("register entry %s is granted but %s is not a valid grant: %s" % (wid, e["grant_record"], why))
    return probs


_REGISTER_AT_TIP = object()


def load_bill_tree(root, bill_ref=DEFAULT_BILL_REF, explicit=False):
    """Set of paths present at `bill_ref` outside src/VP-V/. When `explicit` is False (default ref on a synthetic
    test repository that lacks upstream history), returns an empty set if the ref does not exist."""
    if not bill_ref:
        return set()
    try:
        raw = git(root, "ls-tree", "-r", "--name-only", bill_ref)
    except RuntimeError:
        if explicit:
            raise
        return set()
    return {p for p in raw.splitlines() if p and not p.startswith("src/VP-V/")}


def scan(root, rng, ledger=None, gate_root=None, bill_ref=DEFAULT_BILL_REF, bill_ref_explicit=False, register=_REGISTER_AT_TIP):
    ledger = ledger or []
    gate_root = gate_root or os.environ.get("VP_GATE_ROOT") or DEFAULT_GATE_ROOT
    if register is _REGISTER_AT_TIP:
        register = load_register(root, tip_of(rng))
    check_gate_root_outside(root, gate_root)
    bill_tree = load_bill_tree(root, bill_ref, explicit=bill_ref_explicit)
    results = []
    commits = _all_range_commits(root, rng)
    pre = pre_register_commits(root)
    legacy_all = legacy_tip_commits(root, pre)
    if register is not None:
        check_legacy_shas_in_range(root, register)
    grants = GrantCache(gate_root, git_resolver(root))
    resolved = {sha: resolve_waivers(waiver_ids(msg), sha, register, gate_root, sha in pre, grants) for sha, msg, _ in commits}
    # B1: a "Waives:" line counts only from a commit whose own trailers resolve. From a register-waived commit, the waived
    # sha must ALSO be on the Commits: line of every granted id that commit carries (a grant covers only what it names).
    # MUST-1: a Waives: line of a legacy (W2-W6) or pre-register commit may waive only an ancestor of LEGACY_TIP.
    late = []  # (prefix, allowed full shas, source kind)
    for sha, msg, _ in commits:
        kind = resolved[sha][0]
        if not kind or not has_waiver(msg):
            continue
        if kind == "register":
            allowed = None
            for wid in waiver_ids(msg):
                e = register.get(wid)
                if e is not None and e["status"] == "granted":
                    c = grants.commits(e)[0] or set()
                    allowed = c if allowed is None else (allowed & c)
            allowed = allowed or set()
        else:
            allowed = legacy_all
        late.extend((p, allowed, kind) for p in WAIVES_RX.findall(msg))
    for sha, msg, files in commits:
        kind, problems = resolved[sha]
        named = [(allowed, src) for p, allowed, src in late if sha.startswith(p)]
        if kind is None and any(sha in allowed for allowed, _ in named):
            kind = "late"
        elif kind is None and named:
            if any(src == "register" for _, src in named):
                problems = problems + ["a later Waives: line names %s, but the waiving commit's grant Commits: line does not" % sha[:9]]
            if any(src != "register" for _, src in named):
                problems = problems + ["a legacy or pre-register Waives: line names %s, but such a line may waive only an "
                                       "ancestor of %s (W2-W6 or older)" % (sha[:9], LEGACY_TIP[:9])]
        bill_touched = [{"status": f["status"], "path": f["path"]} for f in files if f["path"] in bill_tree]
        viol, notes, _ = judge(files, "", bill_files=bill_tree)
        waived = False
        if viol and kind:
            notes.append("WAIVER present (%s): %d guarded change(s) waived by %s" % (
                kind, len(viol), ", ".join(waiver_ids(msg)) if kind != "late" else "a later Waives: commit"))
            viol, waived = [], True
        elif viol and problems:
            notes.append("UNREGISTERED waiver, still flagged: " + "; ".join(problems))
        subject = msg.strip().splitlines()[0][:80] if msg.strip() else ""
        ledger_waived = False
        if viol:
            ent = ledger_entry(ledger, sha)
            if ent is not None:
                ok, why = gate_check(gate_root, ent.get("gate_record"), sha)
                if ok and sha not in legacy_all:
                    # B1 audit L-5: after the register's landing a ledger waiver also needs its waiver id to resolve through
                    # the register for this commit (a granted entry whose grant lists it), the same rule as a trailer.
                    lkind, lprob = resolve_waivers([ent.get("waiver_id") or "WAIVER-?"], sha, register, gate_root, False, grants)
                    if lkind is None:
                        ok, why = False, "post-register ledger entry needs a register entry: " + "; ".join(lprob)
                if ok:
                    notes.append("ledger-waived %s: gate record %s" % (ent.get("waiver_id", "?"), ent["gate_record"]))
                    viol, waived, ledger_waived = [], True, True
                else:
                    notes.append("ledger entry %s has MISSING gate record %r (%s): still flagged" % (ent.get("waiver_id", "?"), ent.get("gate_record"), why))
        results.append({"sha": sha[:9], "subject": subject, "violations": viol, "notes": notes, "waived": waived,
                        "ledger_waived": ledger_waived, "waived_by": "ledger" if ledger_waived else (kind if waived else None),
                        "unregistered": bool(viol and problems), "bill_files": bill_touched})
    return results


def selftest_failures():
    """Names of the failed selftest checks (empty when all pass): classify() for every class and glob, judge() for every class
    and verdict (test deleted / edited / added, checker, baseline shrink and growth, register owner, allow-list add and
    remove, waiver trailer), late_waivers(), parse_ledger() rejections and gate_check() on a temp gate root."""
    import shutil
    import tempfile
    failed = []

    def check(name, cond):
        if not cond:
            failed.append(name)
    classes = {
        "tools/check_x.py": "checker", "tools/run_compliance.py": "checker", "tools/run_chain_gate.ps1": "checker",
        "tools/compliance_lib.py": "checker", "tools/ctlscan.py": "checker", "tools/test_ctlscan.py": "checker",
        "tools/test_check_test_tamper.py": "checker", "tools/test_check_test_tamper_register.py": "checker",
        "tools/vp_footprint.py": "checker", "tools/vpv_tests/pairwise.py": "checker",
        "tools/vpv_tests/slot_matrix.py": "checker",
        "tools/test-categories.json": "checker", "tools/categories_lib.py": "checker",
        "tools/gen_test_filters.py": "checker", "tools/run_py_suites.py": "checker",
        "tools/run_ldet_replay.ps1": "checker", "tools/producer_chain.py": "checker",
        "tools/gen_vpv_tiers.py": "checker",
        "tools/x-baseline.json": "baseline", "tools/private_copies_declared.json": "baseline",
        "docs/audit/a-baseline.json": "baseline", "docs/audit/b-budget.json": "baseline",
        "tools/timing-budget.json": "baseline", "docs/audit/waiver-ledger.json": "baseline",
        "docs/audit/waiver-register.json": "baseline",
        "src/VP-V/m/tests/FooTests.cpp": "test", "src/VideoProcessor-Test/Bar.cpp": "test", "src/x/BazTest.cpp": "test",
        "tests/vpv/pairwise.txt": "test",
        "tools/looprig/test_looprig.py": "test", "tools/eval/test_light_eval.py": "test",
        "src/VP-V/core/X.h": "other", "docs/readme.md": "other"}
    for path, want in classes.items():
        check("classify %s -> %s" % (path, want), classify(path) == want)

    def f(path, status="M", added=(), removed=()):
        return {"path": path, "status": status, "added": list(added), "removed": list(removed)}
    t = "src/VP-V/m/tests/FooTests.cpp"
    check("test deleted is flagged", [v[2] for v in judge([f(t, "D")], "m")[0]] == ["deleted"])
    check("test edited is flagged", [v[0] for v in judge([f(t, added=["a"], removed=["b"])], "m")[0]] == ["test"])
    check("test removal only is flagged", len(judge([f(t, removed=["b"])], "m")[0]) == 1)
    check("test-adding only passes with a note", judge([f(t, added=["a"])], "m")[0] == [] and judge([f(t, added=["a"])], "m")[1])
    check("a new test file passes with a note", judge([f(t, "A", added=["a"])], "m")[0] == [])
    check("checker change is flagged", [v[0] for v in judge([f("tools/check_x.py", added=["a"])], "m")[0]] == ["checker"])
    bl = "tools/x-baseline.json"
    check("baseline growth is flagged", [v[0] for v in judge([f(bl, added=["a"])], "m")[0]] == ["baseline"])
    check("baseline edit is flagged", len(judge([f(bl, added=["a"], removed=["b"])], "m")[0]) == 1)
    check("baseline shrink passes with a note", judge([f(bl, removed=["b"])], "m")[0] == [] and judge([f(bl, removed=["b"])], "m")[1])
    # T1 MUST-7 & SHOULD-6: rule-t declared-copies registry and run_chain_gate.ps1 ($knownFailures) are guarded.
    pcd = "tools/private_copies_declared.json"
    check("private_copies_declared addition is flagged", [v[0] for v in judge([f(pcd, added=['  {"file": "x", "symbol": "y"}'])], "m")[0]] == ["baseline"])
    check("private_copies_declared shrink passes with a note", judge([f(pcd, removed=['  {"file": "x"}'])], "m")[0] == [] and judge([f(pcd, removed=['  {"file": "x"}'])], "m")[1])
    check("private_copies_declared addition waived by WAIVER", judge([f(pcd, added=['  {"file": "x"}'])], "m\n\nWAIVER-PCD: ok\n")[0] == [])
    gate_kf = [f("tools/run_chain_gate.ps1", added=['    "SomeBrokenTest" = "KNOWN RED"'])]
    check("run_chain_gate $knownFailures entry addition is flagged", [v[0] for v in judge(gate_kf, "m")[0]] == ["checker"])
    check("run_chain_gate $knownFailures edit waived by WAIVER", judge(gate_kf, "m\n\nWAIVER-KF: ok\n")[0] == [])
    check("knownFailures in another script is flagged as allowlist", [v[0] for v in judge([f("tools/other_gate.ps1", added=["$knownFailures = @{}"])], "m")[0]] == ["allowlist"])
    row = '    { kPe, "modules/x", "p" },'
    check("a ProductRows row change is flagged", [v[0] for v in judge([f(PRODUCT_CATALOG, added=[row])], "m")[0]] == ["register_owner"])
    check("a ProductRows row removal is flagged", [v[0] for v in judge([f(PRODUCT_CATALOG, removed=[row])], "m")[0]] == ["register_owner"])
    check("another catalog line is not a register change", judge([f(PRODUCT_CATALOG, added=["// c"])], "m")[0] == [])
    check("an allow-list line added is flagged", [v[0] for v in judge([f("src/x.cpp", added=["const ALLOW_SITES = 1;"])], "m")[0]] == ["allowlist"])
    check("an ALLOW entry added is flagged", len(judge([f("tools/x.json", added=['  "allow_x": 1'])], "m")[0]) == 1)
    check("an allow-list removal passes with a note", judge([f("src/x.cpp", removed=["ALLOW_SITES = 1;"])], "m")[0] == [])
    check("an ordinary change passes", judge([f("src/VP-V/core/X.h", added=["int a;"], removed=["int b;"])], "m") == ([], [], False))
    py_weaken = [f("tools/looprig/test_looprig.py", added=["self.assertNotEqual(verdict, 'FAIL')"], removed=["self.assertEqual(verdict, 'PASS')"])]
    check("python test weakened is flagged", [v[0] for v in judge(py_weaken, "m")[0]] == ["test"])
    check("python test weakened is waived by WAIVER", judge(py_weaken, "m\n\nWAIVER-T2: ok\n")[0] == [] and judge(py_weaken, "m\n\nWAIVER-T2: ok\n")[2])
    py_add = [f("tools/eval/test_light_eval.py", added=["self.assertTrue(r['mid']['value_ok'])"])]
    check("python test-adding only passes with a note", judge(py_add, "m")[0] == [] and bool(judge(py_add, "m")[1]))
    st_weaken = [f("tools/eval/source_id/score_identity.py", added=["pass"], removed=["assert got == want"])]
    check("python selftest weakened is flagged", [v[0] for v in judge(st_weaken, "m")[0]] == ["selftest"])
    check("python selftest weakened is waived by WAIVER", judge(st_weaken, "m\n\nWAIVER-T3: ok\n")[0] == [] and judge(st_weaken, "m\n\nWAIVER-T3: ok\n")[2])
    check("pairwise.py edit is flagged as checker", [v[0] for v in judge([f("tools/vpv_tests/pairwise.py", added=["x = 1"])], "m")[0]] == ["checker"])
    # GATE-BILLFILE-CHECK selftest cases
    bill_set = {"tools/test_libplacebo_variants.py", "src/VideoProcessor-BetaTests/BetaParametersTests.cpp",
                "src/VideoProcessor-Lib/Foo.cpp"}
    check("bill tools test add-only is flagged as bill_file",
          [v[0] for v in judge([f("tools/test_libplacebo_variants.py", added=["# hi"])], "m", bill_files=bill_set)[0]] == ["bill_file"])
    check("bill BetaTests add-only is flagged as bill_file",
          [v[0] for v in judge([f("src/VideoProcessor-BetaTests/BetaParametersTests.cpp", added=["// x"])], "m", bill_files=bill_set)[0]] == ["bill_file"])
    check("bill src deletion is flagged as bill_file",
          [v[0] for v in judge([f("src/VideoProcessor-Lib/Foo.cpp", status="D")], "m", bill_files=bill_set)[0]] == ["bill_file"])
    check("vpv test file absent from bill_set is not flagged as bill_file",
          judge([f("tools/test_vpv_libplacebo_variants.py", added=["# hi"])], "m", bill_files=bill_set)[0] == [])
    check("bill_file violation is waived by WAIVER trailer",
          judge([f("tools/test_libplacebo_variants.py", added=["# hi"])], "m\n\nWAIVER-BILLFILE-1: ok\n", bill_files=bill_set)[0] == [])
    viol, notes, waived = judge([f("tools/check_x.py", added=["a"])], "t\n\nWAIVER-T1: ok\n")
    check("a WAIVER trailer waives and says so", viol == [] and waived and any("WAIVER present" in n for n in notes))
    check("a waiver on a clean commit is not 'waived'", judge([f("src/VP-V/core/X.h", added=["a"])], "t\n\nWAIVER-T1: ok\n")[2] is False)
    check("a WAIVER mid-line is not a trailer", has_waiver("see WAIVER-T1: not a trailer") is False)
    check("a bare WAIVER id counts", has_waiver("x\nWAIVER-ABC_1.2\n") is True)
    check("late waivers need a WAIVER in the waiving commit",
          late_waivers(["fix\nWaives: abcdef1\nWAIVER-X: y", "no waiver\nWaives: 1234567"]) == {"abcdef1"})
    check("tip_of", tip_of("a..b") == "b" and tip_of("a..") == "HEAD" and tip_of("x") == "x")
    sha = "a" * 40
    good = json.dumps({"entries": [{"sha": sha, "waiver_id": "W", "gate_record": "g.md"}]})
    check("a valid ledger parses", len(parse_ledger(good)) == 1 and len(parse_ledger("\ufeff" + good)) == 1)
    for label, text in (("not json", "{"), ("no entries", "{}"), ("entries not a list", '{"entries": 1}'),
                        ("short sha", '{"entries": [{"sha": "abc"}]}'), ("upper-case sha", json.dumps({"entries": [{"sha": "A" * 40}]})),
                        ("duplicate sha", json.dumps({"entries": [{"sha": sha}, {"sha": sha}]})),
                        ("entry not an object", '{"entries": [1]}'),
                        ("gate_record not a string", json.dumps({"entries": [{"sha": sha, "gate_record": 3}]}))):
        try:
            parse_ledger(text)
            check("ledger rejects: " + label, False)
        except RuntimeError:
            pass
    root = tempfile.mkdtemp()
    try:
        def put(rel, text):
            path = os.path.join(root, rel)
            os.makedirs(os.path.dirname(path) or root, exist_ok=True)
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(text)
        put("g/ok.md", "verdict: GRANT aaaaaaaaa\n")
        put("g/cond.md", "verdict: GRANT-WITH-CONDITIONS aaaaaaaaa\n")
        put("g/empty.md", "   \n")
        put("g/none.md", "verdict: GRANT bbbbbbbbb\n")
        put("g/deny.md", "verdict: DENIED GRANT aaaaaaaaa\n")
        put("g/nogrant.md", "aaaaaaaaa NO-GRANT\n")
        put("g/novert.md", "aaaaaaaaa looked fine\n")
        check("a GRANT line naming the sha passes", gate_check(root, "g/ok.md", sha)[0])
        check("GRANT-WITH-CONDITIONS passes", gate_check(root, "g/cond.md", sha)[0])
        check("the sha prefix match is case-insensitive", gate_check(root, "g/ok.md", "A" * 40)[0])
        check("a missing record waives nothing", gate_check(root, "", sha)[0] is False and gate_check(root, None, sha)[0] is False)
        check("a missing file waives nothing", gate_check(root, "g/absent.md", sha) == (False, "gate file not found"))
        check("an empty file waives nothing", gate_check(root, "g/empty.md", sha) == (False, "gate file is empty"))
        check("a verdict for another sha waives nothing", gate_check(root, "g/none.md", sha)[0] is False)
        check("a DENIED verdict waives nothing", gate_check(root, "g/deny.md", sha)[0] is False)
        check("a NO-GRANT line waives nothing", gate_check(root, "g/nogrant.md", sha)[0] is False)
        check("a line without GRANT waives nothing", gate_check(root, "g/novert.md", sha)[0] is False)
        for esc in ("../x.md", "g/../../x.md", "/abs.md", "C:/abs.md", "\\abs.md"):
            check("gate_record escape refused: " + esc, gate_check(root, esc, sha) == (False, "gate_record escapes the gate root"))
        # B1 waiver register
        check("waiver_ids reads trailer ids only", waiver_ids("s\n\nsee WAIVER-NO here\nWAIVER-A1: x\nWAIVER-B.2\nWAIVER-A1: y\n") == ["WAIVER-A1", "WAIVER-B.2"])
        lr = {"base": LEGACY_BASE, "tip": LEGACY_TIP}
        g_ent = {"id": "WAIVER-G", "grantor": "coordinator", "date": "2026-11-29", "reason": "r", "finding": "f",
                 "grant_record": "waiver-grants/WAIVER-G.md", "status": "granted"}
        l_ent = {"id": "WAIVER-L", "grantor": None, "date": "2026-11-20", "reason": "r", "finding": "f", "grant_record": None,
                 "status": "legacy - triaged (MECHANICAL)", "commits": {sha: "legacy - triaged (MECHANICAL)"}}
        reg = parse_register(json.dumps({"legacy_range": lr, "entries": [g_ent, l_ent]}))
        check("a valid register parses", sorted(reg) == ["WAIVER-G", "WAIVER-L"])
        for label, ents, rng_ in (("duplicate id", [g_ent, g_ent], lr), ("unknown grantor", [dict(g_ent, grantor="coder")], lr),
                                  ("grant_record not waiver-grants/<id>.md", [dict(g_ent, grant_record="x/WAIVER-G.md")], lr),
                                  ("missing field", [{k: v for k, v in g_ent.items() if k != "finding"}], lr),
                                  ("unknown status", [dict(g_ent, status="ok")], lr), ("bad date", [dict(g_ent, date="11-29")], lr),
                                  ("legacy with grantor", [dict(l_ent, grantor="owner")], lr),
                                  ("legacy without commits", [{k: v for k, v in l_ent.items() if k != "commits"}], lr),
                                  ("legacy short sha", [dict(l_ent, commits={"abc": "legacy - x"})], lr),
                                  ("moved legacy range", [g_ent], {"base": LEGACY_TIP, "tip": LEGACY_TIP})):
            try:
                parse_register(json.dumps({"legacy_range": rng_, "entries": ents}))
                check("register rejects: " + label, False)
            except RuntimeError:
                pass
        other = "b" * 40
        head = "GRANT WAIVER-G\nGrantor: coordinator (Claude Code), 2026-11-29\n"
        put("waiver-grants/WAIVER-G.md", head + "Commits: %s\n" % other)
        check("a valid grant file grants its listed commit", grant_check(root, reg["WAIVER-G"], other) == (True, ""))
        check("a register-granted trailer waives its listed commit", resolve_waivers(["WAIVER-G"], other, reg, root, False)[0] == "register")
        check("a granted id copied onto an unlisted commit waives nothing", resolve_waivers(["WAIVER-G"], "c" * 40, reg, root, False)[0] is None)
        check("grant_check refuses an unlisted commit", grant_check(root, reg["WAIVER-G"], "c" * 40)[0] is False)
        check("a legacy id waives its listed sha", resolve_waivers(["WAIVER-L"], sha, reg, root, False)[0] == "legacy")
        check("a legacy id reused elsewhere waives nothing", resolve_waivers(["WAIVER-L"], other, reg, root, False)[0] is None)
        check("an unregistered trailer waives nothing", resolve_waivers(["WAIVER-X"], other, reg, root, False)[0] is None)
        check("one bad id spoils the commit", resolve_waivers(["WAIVER-G", "WAIVER-X"], other, reg, root, False)[0] is None)
        check("no register waives nothing", resolve_waivers(["WAIVER-G"], other, None, root, False)[0] is None)
        check("a pre-register commit keeps the trailer rule", resolve_waivers(["WAIVER-X"], other, None, root, True)[0] == "trailer")
        # Commits: line forms (resolver stub: "bbbbbbbbb" is unique, "ccccccccc" ambiguous)
        def stub(tok):
            if other.startswith(tok):
                return other
            raise RuntimeError("no unique commit")
        for label, line, want in (("no Commits line", "", False), ("empty Commits line", "Commits:\n", False),
                                  ("8-hex prefix too short", "Commits: bbbbbbbb\n", False),
                                  ("non-hex token", "Commits: zzzzzzzzz\n", False),
                                  ("ambiguous / unknown prefix", "Commits: ccccccccc\n", False),
                                  ("one bad token spoils the line", "Commits: bbbbbbbbb, ccccccccc\n", False),
                                  ("9-hex unique prefix", "Commits: bbbbbbbbb\n", True),
                                  ("two lines, comma list", "Commits: ddddddddd0\nCommits: 1234567890, bbbbbbbbb\n", False),
                                  ("full sha in a list", "Commits: %s, %s\n" % ("d" * 40, other), True)):
            put("waiver-grants/WAIVER-G.md", head + line)
            res = lambda t: (t if len(t) == 40 else stub(t))
            check("Commits form %s -> %s" % (label, want), grant_check(root, reg["WAIVER-G"], other, res)[0] is want)
        good = "Commits: %s\n" % other
        for label, body in (("no GRANT line", "Grantor: coordinator\nlooks fine WAIVER-G\n" + good),
                            ("GRANT for a longer id", "GRANT WAIVER-G-2\nGrantor: coordinator\n" + good),
                            ("GRANT not a whole line", "Requested: GRANT WAIVER-G\nGrantor: coordinator\n" + good),
                            ("GRANT with a trailing refusal", "GRANT WAIVER-G? Declined.\nGrantor: coordinator\n" + good),
                            ("no Grantor line", "GRANT WAIVER-G\n" + good),
                            ("another grantor", "GRANT WAIVER-G\nGrantor: owner\n" + good),
                            ("first Grantor line is a coder", "GRANT WAIVER-G\nGrantor: coder\nGrantor: coordinator\n" + good),
                            ("Grantor prose", "GRANT WAIVER-G\nGrantor: coordinator to decide; draft by coder\n" + good),
                            ("negative word on the GRANT line", "GRANT WAIVER-G pending\nGrantor: coordinator\n" + good),
                            ("empty", "  \n")):
            put("waiver-grants/WAIVER-G.md", body)
            check("grant refused: " + label, grant_check(root, reg["WAIVER-G"], other)[0] is False)
        # revocation and refusal lines fail closed (any case, leading markers, optional Status:/Verdict: label)
        for line in ("REVOKED 2026-11-29", "REVOKED WAIVER-G", "Revoked WAIVER-G", "  REVOKED by the coordinator", "**REVOKED**",
                     "- REVOKED WAIVER-G", "# REVOKED", "Status: REVOKED", "**Status:** revoked", "> REVOKED", "__REVOKED__",
                     "1. REVOKED", "Verdict: Revoked", "REJECTED", "NOT GRANTED", "- **Denied** 11-29", "Status: refused",
                     "Declined WAIVER-G", "Withdrawn",
                     # B1 audit r2 MUST-2: a revocation naming another (successor) id still revokes this grant
                     "REVOKED: superseded by WAIVER-G-V2", "REVOKED (see WAIVER-B1-AUDIT1)", "Revoked - replaced by WAIVER-G2 11-30",
                     "REVOKED WAIVER-G-OLD", "- DENIED WAIVER-OTHER",
                     # S-1: markdown, labels, Unicode whitespace, synonyms
                     "[REVOKED]", "| REVOKED |", "| WAIVER-G | REVOKED |", "_Revoked_", "Note: REVOKED", "Update 11-30: REVOKED",
                     "2026-11-30: REVOKED", "Status = revoked", "\u00a0REVOKED", "\u3000REVOKED", "SUPERSEDED by WAIVER-G2",
                     "Rescinded 11-30", "CANCELLED", "Canceled", "VOID", "Retracted"):
            put("waiver-grants/WAIVER-G.md", head + good + line + "\n")
            check("grant refused by line %r" % line, grant_check(root, reg["WAIVER-G"], other)[0] is False)
        put("waiver-grants/WAIVER-G.md", "\ufeffREVOKED\n" + head + good)
        check("grant refused by a REVOKED first line after a BOM", grant_check(root, reg["WAIVER-G"], other)[0] is False)
        put("waiver-grants/WAIVER-G.md", "\ufeff" + head + good)
        check("a BOM before the GRANT line is still a grant", grant_check(root, reg["WAIVER-G"], other) == (True, ""))
        for label, line in (("prose mentioning revoked", "Basis: The revoked M1M2 grant has no entry."),
                            ("REVOKED mid-line", "Note: an earlier REVOKED entry was replaced"),
                            ("prose word starting a line", "Revokedness is not a word we use"),
                            ("a verb, not a verdict", "Supersedes WAIVER-G-OLD (reviewed again)"),
                            ("a markdown rule", "-" * 400), ("a long marker run", "|" * 300 + " x")):
            put("waiver-grants/WAIVER-G.md", head + good + line + "\n")
            check("grant kept: " + label, grant_check(root, reg["WAIVER-G"], other) == (True, ""))
        # register vs grant folder (q5)
        put("waiver-grants/WAIVER-G.md", head + good)
        check("folder cross-check: a valid grant with an entry is clean", register_folder_problems(reg, root) == [])
        put("waiver-grants/WAIVER-ORPHAN.md", "GRANT WAIVER-ORPHAN\nGrantor: coordinator\nCommits: %s\n" % other)
        put("waiver-grants/WAIVER-OLD.REVOKED.md", "GRANT WAIVER-OLD\nREVOKED WAIVER-OLD\n")
        probs = register_folder_problems(reg, root)
        check("folder cross-check: a grant file with no entry fails, a .REVOKED file does not",
              len(probs) == 1 and "WAIVER-ORPHAN.md has no register entry" in probs[0] and "WAIVER-REGISTER-" in probs[0])
        os.remove(os.path.join(root, "waiver-grants", "WAIVER-ORPHAN.md"))
        put("waiver-grants/WAIVER-G.md", head + good + "REVOKED\n")
        probs = register_folder_problems(reg, root)
        check("folder cross-check: a granted entry with a revoked grant fails", len(probs) == 1 and "WAIVER-G is granted" in probs[0])
        check("folder cross-check: no register, no check", register_folder_problems(None, root) == [])
        put("waiver-grants/WAIVER-G.md", head + good)
        # merge commits: the remerge-diff parser (L-6a)
        hdr = "diff --git a/t/FooTests.cpp b/t/FooTests.cpp\nindex 1..2 100644\n--- a/t/FooTests.cpp\n+++ b/t/FooTests.cpp\n"
        ours = hdr + "@@ -3 +2,0 @@\n-<<<<<<< 1111111 (main)\n@@ -5,3 +3,0 @@\n-=======\n-CHECK(2a);\n->>>>>>> 2222222 (side)\n"
        theirs = hdr + "@@ -3,3 +2,0 @@\n-<<<<<<< 1111111 (main)\n-CHECK(2b);\n-=======\n@@ -7 +4,0 @@\n->>>>>>> 2222222 (side)\n"
        diff3 = hdr + ("@@ -3 +2,0 @@\n-<<<<<<< a\n@@ -5,4 +3,0 @@\n-||||||| base\n-CHECK(old);\n-=======\n-CHECK(2a);\n"
                       "@@ -9 +4,0 @@\n->>>>>>> b\n")
        union = hdr + "@@ -3 +2,0 @@\n-<<<<<<< a\n@@ -5 +3,0 @@\n-=======\n@@ -7 +4,0 @@\n->>>>>>> b\n"
        evil = hdr + "@@ -2 +1,0 @@\n-CHECK(2);\n"
        edit = hdr + "@@ -3,4 +2,0 @@\n-<<<<<<< a\n-=======\n-CHECK(2a);\n->>>>>>> b\n@@ -2 +2 @@\n+CHECK(9);\n"
        broken = hdr + "@@ -3,3 +2,0 @@\n-=======\n-CHECK(2a);\n->>>>>>> b\n"
        opened = hdr + "@@ -3,2 +2,0 @@\n-<<<<<<< a\n-CHECK(2b);\n"
        added = ("diff --git a/tools/check_new.py b/tools/check_new.py\nnew file mode 100644\nindex 0..1\n--- /dev/null\n"
                 "+++ b/tools/check_new.py\n@@ -0,0 +1 @@\n+x = 1\n")
        gone = ("diff --git a/t/FooTests.cpp b/t/FooTests.cpp\ndeleted file mode 100644\nindex 1..0\n--- a/t/FooTests.cpp\n"
                "+++ /dev/null\n@@ -1 +0,0 @@\n--- a comment line starting with dashes\n")
        P = _parse_remerge_patch
        check("remerge: a conflict resolved to the first parent's text is no change", P(ours) == [])
        check("remerge: a conflict resolved to the second parent's text loses the first parent's lines",
              [f["removed"] for f in P(theirs)] == [["CHECK(2b);"]])
        check("remerge: a |||||| line (never real under conflictStyle=merge) counts every line", "CHECK(2a);" in P(diff3)[0]["removed"])
        check("remerge: a suspect path counts the second parent's dropped side", P(ours, {"t/FooTests.cpp"})[0]["removed"][1:3] == ["=======", "CHECK(2a);"])
        check("remerge: a union resolution is no change", P(union) == [])
        check("remerge: a line removed outside a conflict counts", [f["removed"] for f in P(evil)] == [["CHECK(2);"]])
        check("remerge: an added line counts", [(f["added"], f["removed"]) for f in P(edit)] == [(["CHECK(9);"], [])])
        check("remerge: markers out of order count every line", len(P(broken)[0]["removed"]) == 3 and "CHECK(2a);" in P(broken)[0]["removed"])
        check("remerge: a conflict left open counts its lines", P(opened)[0]["removed"] == ["CHECK(2b);"])
        check("remerge: a file added in the resolution", [(f["path"], f["status"], f["added"]) for f in P(added)] == [("tools/check_new.py", "A", ["x = 1"])])
        check("remerge: a file deleted in the resolution", [(f["status"], f["removed"]) for f in P(gone)] == [("D", ["-- a comment line starting with dashes"])])
        check("remerge: a judged evil merge is flagged", [v[0] for v in judge(P(evil), "m")[0]] == ["test"])
        os.remove(os.path.join(root, "waiver-grants", "WAIVER-G.md"))
        check("a missing grant file grants nothing", grant_check(root, reg["WAIVER-G"], other) == (False, "gate file not found"))
        try:
            parse_register('{"legacy_range": {"base": "%s", "tip": "%s"}, "entries": [{"id": "WAIVER-G", "status": "requested", "status": "granted"}]}'
                           % (LEGACY_BASE, LEGACY_TIP))
            check("register rejects duplicate JSON keys", False)
        except RuntimeError:
            pass
        for label, g in (("gate root = repo", root), ("gate root under repo", os.path.join(root, "waiver-grants"))):
            try:
                check_gate_root_outside(root, g)
                check("gate root refused: " + label, False)
            except RuntimeError:
                pass
        try:
            check_gate_root_outside(os.path.join(root, "g"), root)
        except RuntimeError:
            check("a gate root outside the repo is accepted", False)
        # End-to-end --strict proof on a temp git repo: unwaived private_copies_declared.json addition and
        # run_chain_gate.ps1 $knownFailures edit both exit 1; pure deletion (shrink) of private_copies_declared.json exits 0.
        import contextlib
        import io
        repo = os.path.join(root, "strict_repo")
        gate_dir = os.path.join(root, "strict_gate")
        os.makedirs(os.path.join(repo, "tools"), exist_ok=True)
        os.makedirs(gate_dir, exist_ok=True)
        def _rg(*args):
            subprocess.run(["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@t"] + list(args),
                           check=True, capture_output=True)
        _rg("init", "-q")
        pcd_path = os.path.join(repo, "tools", "private_copies_declared.json")
        gate_path = os.path.join(repo, "tools", "run_chain_gate.ps1")
        with open(pcd_path, "w", encoding="utf-8") as fh:
            fh.write('{\n "declared": [\n  {"file": "a", "symbol": "b"}\n ]\n}\n')
        with open(gate_path, "w", encoding="utf-8") as fh:
            fh.write('$knownFailures = [ordered]@{\n}\n')
        _rg("add", "-A")
        _rg("commit", "-qm", "base")
        base_sha = git(repo, "rev-parse", "HEAD").strip()
        with open(pcd_path, "w", encoding="utf-8") as fh:
            fh.write('{\n "declared": [\n  {"file": "a", "symbol": "b"},\n  {"file": "c", "symbol": "d"}\n ]\n}\n')
        _rg("commit", "-qam", "append declared copy without waiver")
        pcd_add_sha = git(repo, "rev-parse", "HEAD").strip()
        with contextlib.redirect_stdout(io.StringIO()):
            rc_pcd = main(["--root", repo, "--range", base_sha + ".." + pcd_add_sha, "--strict",
                           "--gate-root", gate_dir, "--bill-ref", ""])
        check("--strict flags unwaived private_copies_declared.json addition", rc_pcd == 1)
        with open(gate_path, "w", encoding="utf-8") as fh:
            fh.write('$knownFailures = [ordered]@{\n    "SomeBrokenTest" = "KNOWN RED"\n}\n')
        _rg("commit", "-qam", "add knownFailures entry without waiver")
        kf_sha = git(repo, "rev-parse", "HEAD").strip()
        with contextlib.redirect_stdout(io.StringIO()):
            rc_kf = main(["--root", repo, "--range", pcd_add_sha + ".." + kf_sha, "--strict",
                          "--gate-root", gate_dir, "--bill-ref", ""])
        check("--strict flags unwaived run_chain_gate.ps1 $knownFailures edit", rc_kf == 1)
        with open(pcd_path, "w", encoding="utf-8") as fh:
            fh.write('{\n "declared": [\n  {"file": "a", "symbol": "b"},\n ]\n}\n')
        _rg("commit", "-qam", "shrink private_copies_declared.json")
        shrink_sha = git(repo, "rev-parse", "HEAD").strip()
        with contextlib.redirect_stdout(io.StringIO()):
            rc_shrink = main(["--root", repo, "--range", kf_sha + ".." + shrink_sha, "--strict",
                              "--gate-root", gate_dir, "--bill-ref", ""])
        check("--strict allows pure shrink of private_copies_declared.json", rc_shrink == 0)
    finally:
        shutil.rmtree(root, True)
    return failed


def main(argv=None):
    ap = argparse.ArgumentParser(description="Flag commits that touch tests/checkers/baselines/allow-lists without a WAIVER trailer.")
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--range")
    ap.add_argument("--base")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--gate-root", default=None, help="folder that holds the ledger's gate_record files (default VP_GATE_ROOT or %s)" % DEFAULT_GATE_ROOT)
    ap.add_argument("--ledger", default=None, help="ledger file to use instead of <root>/%s" % LEDGER_PATH)
    ap.add_argument("--bill-ref", default=None, help="Bill baseline ref for GATE-BILLFILE-CHECK (default %s; empty disables)" % DEFAULT_BILL_REF)
    a = ap.parse_args(argv)
    if a.selftest:
        failed = selftest_failures()
        for name in failed:
            print("selftest FAILED check: " + name)
        print("selftest " + ("ok" if not failed else "FAIL"))
        return 0 if not failed else 2
    try:
        rng = a.range or default_range(a.root, a.base)
        if a.ledger:
            if a.strict:
                raise RuntimeError("--ledger is refused under --strict: the ledger is read from the range tip commit")
            print("ledger: %s (NOT the committed ledger)" % a.ledger)
        bill_ref = DEFAULT_BILL_REF if a.bill_ref is None else a.bill_ref
        register = load_register(a.root, tip_of(rng))
        res = scan(a.root, rng, load_ledger(a.root, tip_of(rng), a.ledger), a.gate_root,
                   bill_ref=bill_ref, bill_ref_explicit=a.bill_ref is not None, register=register)
        reg_probs = register_folder_problems(register, a.gate_root or os.environ.get("VP_GATE_ROOT") or DEFAULT_GATE_ROOT)
    except RuntimeError as e:
        print("check_test_tamper: error: %s" % e)
        return 2
    bad = [r for r in res if r["violations"]]
    bill_inventory = [{"sha": r["sha"], "status": bf["status"], "path": bf["path"]}
                      for r in res for bf in r.get("bill_files", [])]
    if a.json:
        print(json.dumps({"range": rng, "commits": len(res), "flagged": len(bad), "register_problems": reg_probs,
                          "bill_files": bill_inventory, "results": res}, indent=1))
    else:
        nled = sum(1 for r in res if r["ledger_waived"])
        nby = lambda k: sum(1 for r in res if r["waived_by"] == k)
        print("test tamper: range %s, %d commit(s), %d flagged, %d waived (register %d, legacy %d, late %d, trailer %d, ledger %d),"
              " ledger-waived %d" % (rng, len(res), len(bad), sum(1 for r in res if r["waived"]), nby("register"), nby("legacy"),
                                     nby("late"), nby("trailer"), nled, nled))
        print("waiver register %s at tip: register-waived %d, legacy %d, late %d, pre-register trailer %d, unregistered %d" % (
            "present" if register is not None else "ABSENT", nby("register"), nby("legacy"), nby("late"), nby("trailer"),
            sum(1 for r in res if r["unregistered"])))
        print("bill-files in range: %d" % len(bill_inventory))
        for bf in bill_inventory:
            print("  bill-file %s %s %s" % (bf["sha"], bf["status"], bf["path"]))
        for r in res:
            for n in r["notes"]:
                print("  note %s %s" % (r["sha"], n))
            for cls, path, why in r["violations"]:
                print("  FLAG %s %s [%s] %s: %s" % (r["sha"], r["subject"], cls, path, why))
        print("register vs grant folder: %d problem(s)" % len(reg_probs))
        for p in reg_probs:
            print("  FAIL register: " + p)
        if bad or reg_probs:
            print("FAIL: revert the change or request a waiver (owner rule 19). A WAIVER trailer alone waives NOTHING. Every new"
                  " waiver needs (1) an entry in %s (grantor coordinator or owner, date, reason, finding, status \"granted\")"
                  " AND (2) a grant file <gate root>/waiver-grants/<ID>.md (VP_GATE_ROOT, default %s) containing \"GRANT <ID>\", written only"
                  " by the coordinator or the owner, with a line \"%s\" that lists this commit."
                  " Coders request a waiver; they never grant one (docs/audit/waiver-register.md)."
                  % (REGISTER_PATH, DEFAULT_GATE_ROOT, COMMITS_FORMAT))
    return 1 if ((bad or reg_probs) and a.strict) else 0


if __name__ == "__main__":
    sys.exit(main())
