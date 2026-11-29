# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Test / checker / baseline tamper gate (owner rule 19: no metric gaming).

Usage: python -I tools/check_test_tamper.py [--strict] [--range A..B | --base REF] [--root PATH] [--json]

Walks every non-merge commit in a range (default merge-base(HEAD, base ref)..HEAD), plus every merge commit that is not
an ancestor of 57f9a545a (LEGACY_TIP) judged by its `--remerge-diff` (only what the merge itself changed against git's
automatic re-merge counts; conflict markers are not content, a clean merge has no changes), and flags each commit that
touches a guarded file class WITHOUT a waiver (see WAIVER REGISTER below):

  test       src/**/tests/**, *Tests.cpp, *Test.cpp, tools/**/test_*.py
             (a test-ADDING-only change passes with a note: only added lines, no removed/edited line)
  checker    tools/check_*.py, tools/run_compliance.py, tools/vp_footprint.py,
             tools/vpv_tests/pairwise.py (any change needs a waiver)
  selftest   removed/edited assert or selftest lines in any other tools/**/*.py (needs a waiver)
  baseline   tools/*baseline*.json, docs/audit/*baseline*.json, *budget*.json (a change that only
                                                       REMOVES lines, i.e. a shrink, passes with a note)
  register_owner  an added/edited/removed ProductRows() row in src/VP-V/core/ProductCatalog.h (its folder is a register owner)
  allowlist  a changed line, in any other file, naming ALLOW_SITES, CoverageAllowList,
             known_false_positive or an ALLOW list/entry (removal-only passes with a note)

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
             - no revocation or refusal line for the id: REVOKED / REJECTED / NOT GRANTED / DENIED / REFUSED / DECLINED /
               WITHDRAWN, any case, at a line start after optional whitespace, "-", "*", "#", ">", "**", "__" markers and an
               optional "Status:" / "Verdict:" label (a mid-sentence mention never counts; a line naming only other WAIVER
               ids concerns those ids).
           Only the coordinator or the owner writes grant files; coders request a waiver (docs/audit/waiver-register.md).
  legacy   a pre-register W2-W6 entry ("legacy - ..." or "suspicious - fix in ..."), generated from git log by
           tools/gen_waiver_register_legacy.py; it waives only the W2-W6 commits it lists by sha, never a later commit that
           reuses the id. Every listed sha must lie inside fc757b1bc..57f9a545a, else rc 2.
A trailer with no entry, an entry with no valid grant file, a grant that does not list the commit, or a legacy id reused
outside its commits does not waive: the commit stays flagged as "unregistered". The summary prints register-waived,
legacy, late, pre-register and unregistered counts. A "Waives: <sha>" late waiver counts only when the waiving commit's own
trailers resolve, and, from a register-waived commit, only when the waived sha is also on its grant's Commits: line.
After the register's landing a ledger waiver also needs its waiver_id to resolve through the register for that commit
(TEAM-RULES:83); pre-register ledger entries keep the old rule. The first summary line splits waivers into register,
legacy, late, trailer (pre-register) and ledger.
"""
import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys

WAIVER_RX = re.compile(r"^WAIVER-[A-Za-z0-9_.\-]+(\s*:.*)?\s*$", re.M)
CHECKER_GLOBS = ["tools/check_*.py", "tools/run_compliance.py", "tools/compliance_lib.py", "tools/ctlscan.py",
                 "tools/test_ctlscan.py", "tools/test_check_test_tamper.py", "tools/test_check_test_tamper_*.py",
                 "tools/vp_footprint.py", "tools/vpv_tests/pairwise.py"]
PY_TEST_RX = re.compile(r"^tools/(?:.+/)?test_[^/]+\.py$")
PY_SELFTEST_RX = re.compile(r"\bassert\b|\bassert[A-Z]\w*\s*\(|\bselftest\b")
BASELINE_GLOBS = ["tools/*baseline*.json", "docs/audit/*baseline*.json", "docs/audit/*budget*.json",
                  "tools/*budget*.json", "docs/audit/waiver-ledger.json", "docs/audit/waiver-register.json",
                  # HOOKGATE-CHECKER-HOLES (4): the hook approvals and the hook-site manifest admit Bill-file sites
                  # exactly like a budget does, so adding to either needs a WAIVER trailer too
                  "docs/audit/hook-approvals.json", "docs/audit/hook-sites.json"]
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
ALLOW_RX = re.compile(r"ALLOW_SITES|CoverageAllowList|known_false_positive|\bALLOW\s*=|\"allow\w*\"\s*:")


# A ProductRows() row of src/VP-V/core/ProductCatalog.h: { kPn, "<owner folder>", ... }. The folder names the register owner
# (check_private_copies rule d derives its owner folders from it), so any added/edited/removed row moves who may register a
# product: a rule-19 change (S-CHK2, SCHK-REGOWNERS condition).
PRODUCT_ROW_RX = re.compile(r'^\s*\{\s*k[A-Za-z0-9_]+\s*,\s*"[^"]*"\s*,')
PRODUCT_CATALOG = "src/VP-V/core/ProductCatalog.h"


def classify(path):
    if any(fnmatch.fnmatch(path, g) for g in CHECKER_GLOBS):
        return "checker"
    if any(fnmatch.fnmatch(path, g) for g in BASELINE_GLOBS):
        return "baseline"
    if "/tests/" in path or path.endswith(("Tests.cpp", "Test.cpp", "Tests.inl", "Test.inl", "Tests.inc", "Test.inc")) or "/VideoProcessor-Test/" in path:
        return "test"
    if PY_TEST_RX.match(path):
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
            if rem and not add:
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


CONFLICT_MARKER_RX = re.compile(r"^(?:<{7}|={7}|>{7}|\|{7})(?:\s|$)")


def _parse_remerge_patch(text):
    """[{path, status, added, removed}] from a merge's `--remerge-diff` patch: the difference between git's automatic
    re-merge (with conflict markers) and the committed result, i.e. the merge's OWN changes. Conflict marker lines are not
    content and are dropped; a dropped side of a conflict shows as removed lines, an edit during resolution as both."""
    files, cur, in_hunk = [], None, False
    for line in text.splitlines():
        if line.startswith("diff --git "):
            m = re.match(r"^diff --git a/(.*) b/(.*)$", line)
            cur = {"path": m.group(2) if m else line[11:], "status": "M", "added": [], "removed": []}
            files.append(cur)
            in_hunk = False
            continue
        if cur is None:
            continue
        if not in_hunk:
            if line.startswith("new file mode"):
                cur["status"] = "A"
            elif line.startswith("deleted file mode"):
                cur["status"] = "D"
        if line.startswith("@@ "):
            in_hunk = True
            continue
        if not in_hunk:
            continue
        if line.startswith("+") and not line.startswith("+++"):
            if not CONFLICT_MARKER_RX.match(line[1:]):
                cur["added"].append(line[1:])
        elif line.startswith("-") and not line.startswith("---"):
            if not CONFLICT_MARKER_RX.match(line[1:]):
                cur["removed"].append(line[1:])
    return [f for f in files if f["added"] or f["removed"] or f["status"] in ("A", "D")]


def _merge_commits(root, rng):
    """[(sha, message, files)] for every merge commit in `rng` that is NOT an ancestor of LEGACY_TIP (merges are scanned
    from the register's landing onwards; W2-W6 and earlier merges were reviewed by the full waiver check), with files =
    the merge's own changes by `git log --remerge-diff`. A clean merge has none."""
    sep = "\x1e__VPV_TAMPER_COMMIT__\x1e"
    fsep = "\x1f__VPV_TAMPER_FIELD__\x1f"
    extra = []
    try:
        git(root, "cat-file", "-e", LEGACY_TIP + "^{commit}")
        extra = ["^" + LEGACY_TIP]
    except RuntimeError:
        pass
    raw = git(root, "-c", "core.quotepath=false", "log", "--merges", "--reverse", "--no-renames", "--no-ext-diff",
              "--remerge-diff", "-p", "-U0", "--format=%s%%H%s%%B%s" % (sep, fsep, fsep), rng, *extra)
    out = []
    for chunk in raw.split(sep):
        parts = chunk.split(fsep, 2) if chunk else []
        if len(parts) == 3:
            out.append((parts[0].strip(), parts[1], _parse_remerge_patch(parts[2])))
    return out


def _all_range_commits(root, rng):
    """Non-merge commits (full diff) and post-landing merges (remerge diff), in rev-list order."""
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
            text = fh.read(4 * 1024 * 1024).decode("utf-8", "replace")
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
# covers (full sha, or a unique prefix of at least 9 hex characters). A revocation or refusal line fails the grant closed:
# case-insensitive, at the start of a line after optional whitespace, list/heading/quote/bold markers and an optional
# "Status:" / "Verdict:" / "Decision:" label. A mention mid-sentence ("The revoked M1M2 grant has no entry") never counts,
# and a line that names only other WAIVER ids concerns those ids.
_MARK = r"(?:[-*#>+]+|__|\d+[.)])"
_LEAD = r"^[ \t]*(?:" + _MARK + r"[ \t]*)*(?:(?:Status|Verdict|Decision)[ \t]*:[ \t]*(?:" + _MARK + r"[ \t]*)*)?"
REVOKE_LINE_RX = re.compile(_LEAD + r"REVOKED(?![A-Za-z0-9])", re.I)
REFUSE_LINE_RX = re.compile(_LEAD + r"(?:REJECTED|NOT[ \t]+GRANTED|DENIED|REFUSED|DECLINED|WITHDRAWN)(?![A-Za-z0-9])", re.I)
GRANTOR_FIRST_RX = re.compile(r"^[ \t]*Grantor:[ \t]*(.*)$", re.I | re.M)
GRANTOR_VALUE_RX = re.compile(r"^(coordinator|owner)[ \t]*(?:$|[(,])", re.I)
COMMITS_LINE_RX = re.compile(r"^[ \t]*Commits:[ \t]*(.*)$", re.I | re.M)
COMMIT_TOKEN_RX = re.compile(r"^[0-9a-fA-F]{9,40}$")
COMMITS_FORMAT = "Commits: <sha>[, <sha>...] (full sha, or a unique prefix of at least 9 hex characters; one or more lines)"
WAIVER_TOKEN_RX = re.compile(r"WAIVER-[A-Za-z0-9_.\-]*[A-Za-z0-9_]")


def _concerns(line, wid):
    """True when a verdict line concerns wid: it names wid, or names no WAIVER id at all."""
    ids = WAIVER_TOKEN_RX.findall(line)
    return not ids or wid in ids


def grant_problem(text, entry):
    """'' when a grant file's text is a valid grant for entry (verdict line, first Grantor line, no revocation or refusal
    line concerning the id), else why not. The Commits line is checked by GrantCache."""
    wid = entry["id"]
    lines = text.splitlines()
    for l in lines:
        if REVOKE_LINE_RX.match(l) and _concerns(l, wid):
            return "grant file has a REVOKED line: %r" % l.strip()[:80]
        if REFUSE_LINE_RX.match(l) and _concerns(l, wid):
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
    if register is not None:
        check_legacy_shas_in_range(root, register)
    grants = GrantCache(gate_root, git_resolver(root))
    resolved = {sha: resolve_waivers(waiver_ids(msg), sha, register, gate_root, sha in pre, grants) for sha, msg, _ in commits}
    # B1: a "Waives:" line counts only from a commit whose own trailers resolve. From a register-waived commit, the waived
    # sha must ALSO be on the Commits: line of every granted id that commit carries (a grant covers only what it names).
    late = []  # (prefix, allowed full shas or None for any)
    for sha, msg, _ in commits:
        kind = resolved[sha][0]
        if not kind or not has_waiver(msg):
            continue
        allowed = None
        if kind == "register":
            allowed = None
            for wid in waiver_ids(msg):
                e = register.get(wid)
                if e is not None and e["status"] == "granted":
                    c = grants.commits(e)[0] or set()
                    allowed = c if allowed is None else (allowed & c)
            allowed = allowed or set()
        late.extend((p, allowed) for p in WAIVES_RX.findall(msg))
    for sha, msg, files in commits:
        kind, problems = resolved[sha]
        if kind is None and any(sha.startswith(p) and (allowed is None or sha in allowed) for p, allowed in late):
            kind = "late"
        elif kind is None and any(sha.startswith(p) for p, _ in late):
            problems = problems + ["a later Waives: line names %s, but the waiving commit's grant Commits: line does not" % sha[:9]]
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
                if ok and sha not in pre:
                    # B1 audit L-5: after the register landed, a ledger waiver also needs its waiver id to resolve through the
                    # register (a granted entry whose grant lists this commit, or a legacy entry listing it): TEAM-RULES:83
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
        "tools/check_x.py": "checker", "tools/run_compliance.py": "checker", "tools/compliance_lib.py": "checker",
        "tools/ctlscan.py": "checker", "tools/test_ctlscan.py": "checker", "tools/test_check_test_tamper.py": "checker",
        "tools/vp_footprint.py": "checker", "tools/vpv_tests/pairwise.py": "checker",
        "tools/x-baseline.json": "baseline", "docs/audit/a-baseline.json": "baseline", "docs/audit/b-budget.json": "baseline",
        "tools/timing-budget.json": "baseline", "docs/audit/waiver-ledger.json": "baseline",
        "docs/audit/waiver-register.json": "baseline", "tools/test_check_test_tamper_register.py": "checker",
        "src/VP-V/m/tests/FooTests.cpp": "test", "src/VideoProcessor-Test/Bar.cpp": "test", "src/x/BazTest.cpp": "test",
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
                     "Declined WAIVER-G", "Withdrawn"):
            put("waiver-grants/WAIVER-G.md", head + good + line + "\n")
            check("grant refused by line %r" % line, grant_check(root, reg["WAIVER-G"], other)[0] is False)
        for label, line in (("prose mentioning revoked", "Basis: The revoked M1M2 grant has no entry."),
                            ("REVOKED for another id", "REVOKED WAIVER-G-OLD"), ("refusal for another id", "- DENIED WAIVER-OTHER"),
                            ("REVOKED mid-line", "Note: an earlier REVOKED entry was replaced"),
                            ("prose word starting a line", "Revokedness is not a word we use")):
            put("waiver-grants/WAIVER-G.md", head + good + line + "\n")
            check("grant kept: " + label, grant_check(root, reg["WAIVER-G"], other) == (True, ""))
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
    except RuntimeError as e:
        print("check_test_tamper: error: %s" % e)
        return 2
    bad = [r for r in res if r["violations"]]
    bill_inventory = [{"sha": r["sha"], "status": bf["status"], "path": bf["path"]}
                      for r in res for bf in r.get("bill_files", [])]
    if a.json:
        print(json.dumps({"range": rng, "commits": len(res), "flagged": len(bad),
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
        if bad:
            print("FAIL: revert the change or request a waiver (owner rule 19). A WAIVER trailer alone waives NOTHING. Every new"
                  " waiver needs (1) an entry in %s (grantor coordinator or owner, date, reason, finding, status \"granted\")"
                  " AND (2) a grant file <gate root>/waiver-grants/<ID>.md (VP_GATE_ROOT, default %s) containing \"GRANT <ID>\", written only"
                  " by the coordinator or the owner, with a line \"%s\" that lists this commit."
                  " Coders request a waiver; they never grant one (docs/audit/waiver-register.md)."
                  % (REGISTER_PATH, DEFAULT_GATE_ROOT, COMMITS_FORMAT))
    return 1 if (bad and a.strict) else 0


if __name__ == "__main__":
    sys.exit(main())
