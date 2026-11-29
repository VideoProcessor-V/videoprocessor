# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Generate docs/audit/waiver-register.json (B1, TEAM-RULES "Waivers", owner 11-29).

Usage: python -I tools/gen_waiver_register_legacy.py [--root PATH] [--out FILE] [--check] [--table]

Legacy entries (grandfathering): every WAIVER-<ID> trailer (the check_test_tamper trailer form) on a commit in
fc757b1bc..57f9a545a (W2-W6), read from git log, never typed by hand. One entry per id; "commits" maps each full sha that
carries the id to that commit's status, taken from the full waiver check (w6-review\\waiver-full-part-00..03.md, every
commit read) and the triage heuristic classes (<work root>/reviews-scratch/waiver-triage/classes.json):
  "suspicious - fix in <package>"   SUSPICIOUS commits, package from the B1 brief / fix lead (SUSPICIOUS_FIX below)
  "legacy - triaged (<class>; heuristic <class>)"  every other commit
  "legacy - under triage"           a commit neither source classifies (none at generation time)
Granted entries: one per grant file <gate root>/waiver-grants/<ID>.md (never a .REVOKED file), id, grantor and
date read from its "GRANT <ID>" and "Grantor:" lines; plus the BOOTSTRAP ids, whose grant files the coordinator writes after
reviewing the commits that carry them. The output is validated with check_test_tamper.parse_register (one parser).
--check exits 1 when the committed file differs from a fresh generation. --table prints the SUSPICIOUS table.
"""
import argparse
import importlib.util
import json
import os
import re
import subprocess
import sys

_p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_test_tamper.py")
_s = importlib.util.spec_from_file_location("check_test_tamper", _p)
T = importlib.util.module_from_spec(_s)
_s.loader.exec_module(T)

GATE_ROOT = os.environ.get("VP_GATE_ROOT") or T.DEFAULT_GATE_ROOT  # the handover folder (gate root)
DEFAULT_PARTS = [os.path.join(GATE_ROOT, "w6-review", "waiver-full-part-%02d.md" % n) for n in range(4)]
DEFAULT_CLASSES = os.path.join(os.path.dirname(GATE_ROOT), "reviews-scratch", "waiver-triage", "classes.json")
DEFAULT_GRANTS = os.path.join(GATE_ROOT, T.GRANT_DIR)
LEGACY_REASON = "pre-register W2-W6; triage w6-review\\waiver-triage.md"

# SUSPICIOUS commits of the triage and the full check -> the fix package (B1 brief "Triage statuses" and "Full waiver check
# complete", fix lead 11-29). Every SUSPICIOUS row of the part files must appear here or in SPECIAL, else generation fails.
SUSPICIOUS_FIX = {
    "e52e607db": "A4 (S1), B2 (S3b), C2 (S7)", "198d16625": "A4 (S4)", "d479cf77b": "B2 (S3a)", "eab9e033b": "B2 (S5)",
    "0b52acb73": "B2 (S6)", "a3334e50d": "B2 (S2)", "c16bab58a": "A4", "4418e5201": "A4", "91c2478b4": "A4",
    "34237c285": "B2", "ebdf01ea0": "B2", "e69297000": "B2", "36b519dcf": "B2", "ce118a926": "B2", "cddc39314": "B2",
    "85ef8450e": "B2", "85a52da63": "B2", "988e6e6ea": "B4", "f559c4dbf": "B3",
}
SPECIAL = {
    "13ab2c4a3": "legacy - triaged; exemptions removed in B3",
    "ef14c46fe": "legacy - triaged (restored at the tip)",
    "f9c64b3be": "legacy - triaged (suspicious, resolved: reverted by 1ebc08d0a)",
    "3a6de8e3b": "legacy - triaged (suspicious, info: Cpu attribute dropped, class now GpuWarp)",
}
# Waivers of this package; the coordinator writes their grant files after reviewing the commits (B1 "Bootstrapping").
BOOTSTRAP = [
    {"id": "WAIVER-B1-REGISTER", "date": "2026-11-29", "finding": "grant-audit.md (register missing); tests-tools H3",
     "reason": "B1: adds the waiver register, its generator and docs, and makes check_test_tamper require a register entry plus a grant file"},
    {"id": "WAIVER-B1-TESTS", "date": "2026-11-29", "finding": "grant-audit.md (register missing); tests-tools H3",
     "reason": "B1: register red/green tests; existing trailer-waives tests moved to the pre-register rule they still cover"},
    {"id": "WAIVER-B1-REVOKE-ANCHOR", "date": "2026-11-29", "finding": "fix lead 11-29: prose 'revoked' in a grant Basis revoked the grant",
     "reason": "B1: a revocation counts only as an anchored REVOKED verdict line (this id or no id), never prose; generator reads a Date: line"},
    {"id": "WAIVER-B1-AUDIT1", "date": "2026-11-29", "finding": "B1 audit round 1: B-1, H-1, M-1, M-2, M-3, L-1, L-4",
     "reason": "B1: grants bound to their Commits: line (incl. Waives:); revocation/refusal lines fail closed; whole GRANT line and first "
               "Grantor line; gate root outside the repo; legacy shas inside W2-W6; duplicate JSON keys refused"},
    {"id": "WAIVER-B1-AUDIT1-TESTS", "date": "2026-11-29", "finding": "B1 audit round 1: B-1, H-1, M-1, M-2, M-3, L-4",
     "reason": "B1: audit round 1 red/green tests; test grant files carry Commits: lines"},
    {"id": "WAIVER-B1-AUDIT2", "date": "2026-11-29",
     "finding": "B1 audit round 2: MUST-1, MUST-2, S-1, q5 (S-3); round 1 L-2, L-5, L-6a",
     "reason": "B1: legacy Waives: lines waive only W2-W6 or older; any revocation line revokes; register vs grant folder "
               "cross-check; merges judged by their remerge diff; ledger waivers need the register; summary split"},
    {"id": "WAIVER-B1-AUDIT2-TESTS", "date": "2026-11-29",
     "finding": "B1 audit round 2: MUST-1, MUST-2, S-1, q5 (S-3); round 1 L-2, L-5, L-6a",
     "reason": "B1: audit round 2 red/green tests; other-id and labelled revocations now revoke; summary split"},
    {"id": "WAIVER-B1-AUDIT3", "date": "2026-11-29", "finding": "B1 audit round 3: MUST-3 (planted conflict markers)",
     "reason": "B1: merged paths holding marker-like lines are judged fail closed; a kept conflict is flagged"},
    {"id": "WAIVER-B1-AUDIT3-TESTS", "date": "2026-11-29", "finding": "B1 audit round 3: MUST-3 (planted conflict markers)",
     "reason": "B1: audit round 3 red/green tests (planted markers, kept conflict, clean-merge control)"},
]
PART_ROW_RX = re.compile(r"^\|\s*(\d+)\s*\|\s*([0-9a-f]{7,12})(?:\s*\(merge\))?\s*\|\s*([^|]+?)\s*\|")


def git(root, *args):
    r = subprocess.run(["git", "-C", root] + list(args), capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        raise SystemExit("git %s: %s" % (" ".join(args), r.stderr.strip()[:200]))
    return r.stdout


def range_waivers(root):
    """([(sha, date, [ids])], prose, merges) for every commit (merges included) in LEGACY_BASE..LEGACY_TIP: the trailer
    commits, the count of commits whose message names WAIVER only in prose (no trailer: never waived, no entry), and the
    count of merges among the trailer commits."""
    raw = git(root, "log", "--reverse", "--format=%H%x1f%P%x1f%cs%x1f%B%x1e", "%s..%s" % (T.LEGACY_BASE, T.LEGACY_TIP))
    out, prose, merges = [], 0, 0
    for chunk in raw.split("\x1e"):
        chunk = chunk.strip("\n")
        if not chunk:
            continue
        sha, parents, date, body = chunk.split("\x1f", 3)
        ids = T.waiver_ids(body)
        if ids:
            out.append((sha, date, ids))
            merges += len(parents.split()) > 1
        elif "WAIVER" in body:
            prose += 1
    return out, prose, merges


def full_classes(parts):
    rows = {}
    for p in parts:
        with open(p, encoding="utf-8") as fh:
            for line in fh:
                m = PART_ROW_RX.match(line)
                if m:
                    rows[m.group(2)] = (os.path.basename(p), int(m.group(1)), m.group(3))
    return rows


def lookup(table, sha):
    for k, v in table.items():
        if sha.startswith(k):
            return k, v
    return None, None


def commit_status(sha, full, heur):
    _, sp = lookup(SPECIAL, sha)
    if sp:
        return sp
    _, fix = lookup(SUSPICIOUS_FIX, sha)
    if fix:
        return "suspicious - fix in " + fix
    _, row = lookup(full, sha)
    cls = heur.get(sha[:9])
    if row is None and cls is None:
        return "legacy - under triage"
    if row is not None and row[2].startswith("SUSPICIOUS"):
        raise SystemExit("SUSPICIOUS commit %s (%s #%d) has no package in SUSPICIOUS_FIX or SPECIAL" % (sha[:9], row[0], row[1]))
    parts = []
    if row is not None:
        parts.append(row[2])
    parts.append("heuristic " + (cls or "merge"))
    return "legacy - triaged (%s)" % "; ".join(parts)


def generic(text):
    """Grant prose copied into the public register: private drive paths become <gate root> / <work root> (N5 hygiene)."""
    text = re.sub(r"\b[A-Za-z]:[\\/]+codex[\\/]+vp-handover", "<gate root>", text)
    return re.sub(r"\b[A-Za-z]:[\\/]+codex", "<work root>", text)


def grant_entries(grants_dir):
    """(entries, revoked ids) from the grant files; the file must name its own id in a GRANT line."""
    entries, revoked = [], []
    for name in sorted(os.listdir(grants_dir)):
        if not name.endswith(".md"):
            continue
        if ".REVOKED" in name.upper():
            revoked.append(name[:-3])
            continue
        wid = name[:-3]
        with open(os.path.join(grants_dir, name), encoding="utf-8", errors="replace") as fh:
            text = fh.read()
        if not re.search(r"\bGRANT(?:-WITH-CONDITIONS)?\s+" + re.escape(wid) + r"(?![A-Za-z0-9_.\-])", text):
            raise SystemExit("grant file %s has no GRANT %s line" % (name, wid))
        gm = re.search(r"^\s*Grantor:\s*([A-Za-z]+)[^\n]*$", text, re.M)
        dm = re.search(r"(\d{4}-\d{2}-\d{2})", gm.group(0)) if gm else None
        dm = dm or re.search(r"^\s*Date:\s*(\d{4}-\d{2}-\d{2})", text, re.M)
        if not gm or gm.group(1).lower() not in T.GRANTORS or not dm:
            raise SystemExit("grant file %s needs 'Grantor: coordinator|owner' and a YYYY-MM-DD date (Grantor or Date line)" % name)
        basis = re.search(r"^\s*Basis:\s*(.+)$", text, re.M)
        finding = re.search(r"^\s*Findings?:\s*(.+)$", text, re.M)
        entries.append({"id": wid, "grantor": gm.group(1).lower(), "date": dm.group(1),
                        "reason": generic(basis.group(1).strip()) if basis else "see %s/%s.md" % (T.GRANT_DIR, wid),
                        "finding": generic(finding.group(1).strip()) if finding else "see %s/%s.md (Basis)" % (T.GRANT_DIR, wid),
                        "grant_record": "%s/%s.md" % (T.GRANT_DIR, wid), "status": "granted"})
    return entries, revoked


def build(root, parts, classes_path, grants_dir):
    commits, prose, merges = range_waivers(root)
    full = full_classes(parts)
    with open(classes_path, encoding="utf-8") as fh:
        heur = {c["sha"][:9]: c["cls"] for c in json.load(fh)}
    by_id = {}
    for sha, date, ids in commits:
        st = commit_status(sha, full, heur)
        for wid in ids:
            e = by_id.setdefault(wid, {"id": wid, "grantor": None, "date": date, "reason": LEGACY_REASON, "finding": set(),
                                       "grant_record": None, "commits": {}})
            e["commits"][sha] = st
            _, row = lookup(full, sha)
            e["finding"].add("%s #%d" % (row[0].replace(".md", ""), row[1]) if row else "waiver-triage.md")
    legacy = []
    for wid in sorted(by_id):
        e = by_id[wid]
        sts = sorted(set(e["commits"].values()))
        e["status"] = sts[0] if len(sts) == 1 else ("suspicious - fix in (see commits)" if any(s.startswith("suspicious") for s in sts)
                                                    else "legacy - mixed (see commits)")
        e["finding"] = "w6-review " + ", ".join(sorted(e["finding"]))
        legacy.append({k: e[k] for k in ("id", "grantor", "date", "reason", "finding", "grant_record", "status", "commits")})
    granted, revoked = grant_entries(grants_dir)
    have = {e["id"] for e in granted}
    for b in BOOTSTRAP:
        if b["id"] not in have:
            granted.append(dict(b, grantor="coordinator", grant_record="%s/%s.md" % (T.GRANT_DIR, b["id"]), status="granted"))
    clash = sorted(set(by_id) & {e["id"] for e in granted})
    if clash:
        raise SystemExit("granted ids that are also W2-W6 legacy ids: %s" % ", ".join(clash))
    doc = {"note": ("Waiver register (B1, TEAM-RULES 'Waivers', owner 11-29). A WAIVER trailer alone waives nothing. "
                    "check_test_tamper reads this file from the range TIP commit. granted: grant file <gate root>/"
                    "waiver-grants/<ID>.md written by the coordinator or the owner. legacy: W2-W6 trailers, waive only the "
                    "listed shas. Generated by tools/gen_waiver_register_legacy.py; process in docs/audit/waiver-register.md."),
           "legacy_range": {"base": T.LEGACY_BASE, "tip": T.LEGACY_TIP},
           "entries": sorted(granted, key=lambda e: e["id"]) + legacy}
    text = json.dumps(doc, indent=1, ensure_ascii=True) + "\n"
    reg = T.parse_register(text)  # the checker's own strict parser
    stats = {"trailer_commits": len(commits), "merges": merges,
             "prose_only": prose, "legacy_ids": len(legacy), "granted": len(granted), "revoked": revoked, "full_rows": len(full),
             "suspicious": sorted({(sha[:9], s) for e in legacy for sha, s in e["commits"].items() if s.startswith("suspicious")}),
             "entries": len(reg)}
    return text, stats


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--out", default=None)
    ap.add_argument("--parts", nargs="*", default=DEFAULT_PARTS)
    ap.add_argument("--classes", default=DEFAULT_CLASSES)
    ap.add_argument("--grants", default=DEFAULT_GRANTS)
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--table", action="store_true")
    a = ap.parse_args(argv)
    out = a.out or os.path.join(a.root, T.REGISTER_PATH)
    text, st = build(a.root, a.parts, a.classes, a.grants)
    print("full-check rows %d; trailer commits %d (merges %d); prose-only WAIVER mentions %d (no entry); legacy ids %d; "
          "granted %d; revoked (no entry) %s; register entries %d; suspicious commits %d" % (
              st["full_rows"], st["trailer_commits"], st["merges"], st["prose_only"], st["legacy_ids"], st["granted"],
              ", ".join(st["revoked"]) or "none", st["entries"], len(st["suspicious"])))
    if a.table:
        for sha, s in st["suspicious"]:
            print("  %s | %s" % (sha, s))
    if a.check:
        try:
            with open(out, encoding="utf-8") as fh:
                same = fh.read() == text
        except OSError:
            same = False
        print("register " + ("up to date" if same else "DIFFERS from a fresh generation"))
        return 0 if same else 1
    with open(out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    print("wrote " + out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
