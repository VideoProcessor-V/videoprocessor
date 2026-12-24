# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""One-shot compliance run (doc 124 s2.2): runs every compliance checker present in tools/ and writes ONE summary file.

Usage: python -I tools/run_compliance.py [--root P] [--out FILE] [--since REF] [--only NAME[,NAME]] [--full-scan] [--py-lane] [--list]

RANGE (W6 fix A3, 11-29): without --full-scan the run is a RANGE run. Its range is --since REF when given, otherwise the
committed baseline <root>/tools/compliance-baseline.json ({"since": "<ref>", "why": "<reason>"}), so the range of every
default run is explicit and reviewable (the W6 seal's "24/24" rested on an ad-hoc --since). The summary's first line
names the range and where it came from. A missing or malformed baseline file is an error (exit 2), never a silent
whole-tree or empty range. --full-scan without --since stays exhaustive (no range, the baseline is not read).

Each checker runs as its own process (python -I, cwd = root, 600 s limit). A checker whose file is absent in this
tree is reported MISSING and the run exits 2 (P6-CHECKERS T-11: an absent checker used to be SKIP with exit 0, so a
deleted or never-written checker looked like a clean run). --allow-absent restores the old SKIP (exit unchanged)
explicitly and the summary says so. --only that matches no checker also exits 2. A checker that prints a line
starting "COMPLIANCE-WARN" with exit 0 (producer_chain with allow-listed X/N edges) reports WARN, never PASS; the
WARN lines are repeated in the summary. NOT_IMPLEMENTED lists checkers that have never existed (check_record_hygiene.py):
they are not run, and every summary prints "NOT CHECKED: <P-ids> (no checker exists)". --since REF is passed to the checkers
that take it (N2, N3, N4, N5, check_hook_gating, ctlscan)
and forwarded as --base REF to check_test_tamper.py (omitted when --since is not given so --full-scan stays exhaustive).
--full-scan (doc 124 S-4b) additionally invokes slot_matrix, gen_vpv_tiers, dimensions, pairwise, seed_module_readmes,
and appends a per-doc-124 P-id (A1..H7) compliance summary table. The summary
file (default tools/../compliance.txt under the root's scratch: --out) holds one line per checker plus the last
lines of each non-zero one. Exit: 0 all present checkers clean, 1 at least one violation, 2 a checker error or
timeout (the worst code wins).

--py-lane adds the PY lane (tools/run_py_suites.py: every Python unittest suite under tools/, TQ-RG-P1). It is opt-in here
because tools/test_libplacebo_variants.py needs the x64 Release build (a missing build FAILS, it is not skipped) and the lane
takes minutes; run_chain_gate.ps1 runs it by default, after the build.
"""
import argparse
import os
import subprocess
import sys
import json
import time

BASELINE_FILE = os.path.join("tools", "compliance-baseline.json")


class BaselineError(Exception):
    pass


def load_baseline(root):
    """(since, why) from <root>/tools/compliance-baseline.json; BaselineError when absent or malformed."""
    path = os.path.join(root, BASELINE_FILE)
    try:
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError) as e:
        raise BaselineError("compliance baseline %s unreadable: %s" % (BASELINE_FILE.replace(os.sep, "/"), e))
    since = data.get("since") if isinstance(data, dict) else None
    why = data.get("why") if isinstance(data, dict) else None
    if not isinstance(since, str) or not since.strip() or not isinstance(why, str) or not why.strip():
        raise BaselineError("compliance baseline %s needs non-empty string fields 'since' and 'why'" % BASELINE_FILE.replace(os.sep, "/"))
    return since.strip(), why.strip()


def resolve_range(root, since, full_scan):
    """(since, source text) for a run: explicit --since, else the baseline in range mode, else none (--full-scan)."""
    if since:
        return since, "--since"
    if full_scan:
        return None, "full scan, no range"
    base, why = load_baseline(root)
    return base, "default from %s: %s" % (BASELINE_FILE.replace(os.sep, "/"), why)

# (name, script, args, takes --since)
TOOLS = [
    ("hook_gating", "check_hook_gating.py", [], True),
    ("footprint_budget", "vp_footprint.py", ["--budget", "docs/audit/footprint-budget.json"], False),
    ("bill_statements", "check_bill_statements.py", ["--enforce"], False),
    ("bill_lines_kept", "check_bill_lines_kept.py", [], False),   # H-2 merge-time drift guard: no Bill line deleted/changed unless registered
    ("motion_bypass", "check_motion_bypass.py", [], False),
    ("shared_units", "check_shared_units.py", ["--strict"], False),
    ("master_settings", "check_master_settings.py", ["--strict"], False),
    ("config_placement", "check_config_placement.py", [], False),
    ("module_manifests", "check_module_manifests.py", [], False),
    ("test_categories", "check_test_categories.py", [], False),
    ("bespoke_skips", "check_bespoke_skips.py", [], False),
    ("private_copies", "check_private_copies.py", ["--strict"], False),
    ("test_tamper", "check_test_tamper.py", ["--strict"], False),
    ("producer_chain", "producer_chain.py", ["--check"], False),   # 15d J3 (ii): a stale producer-chain table = exit 1
    ("N2_precision", "check_precision.py", ["--strict"], True),
    ("N3_fallback", "check_fallback_coverage.py", ["--strict"], True),
    ("N4_general", "check_general_not_fixed.py", ["--strict"], True),
    ("N5_public_hygiene", "check_public_hygiene.py", ["--strict"], True),
    ("N6_launchers", "check_launcher_workarounds.py", ["--strict"], False),
    # N7 (check_records.py) is intentionally skipped here: it targets private external drive-D records outside this repo.
    # N8 checks README header metadata against MANIFEST.json and live-file existence only: its P-id credit is A8 (README metadata) alone.
    ("N8_readme_vs_code", "check_readme_vs_code.py", ["--strict"], False),
    ("ctlscan", "ctlscan.py", [], True),
    ("host_call_inventory", "../src/VP-V/tests/tools/check_host_call_inventory.py", ["--check"], False),
    ("unused_feature_callers", "../src/VP-V/tests/tools/check_unused_feature_callers.py", ["--check"], False),
    ("unbraced_vpv_hook_if", "../src/VP-V/tests/tools/check_unbraced_vpv_hook_if.py", ["--check"], False),
]


# Additional S-4b full-scan checkers (doc 124 s2.1 / s3): data/manifest/README/record checks run by --full-scan.
FULL_SCAN_TOOLS = [
    ("slot_matrix", "vpv_tests/slot_matrix.py", ["--check"], False),
    ("vpv_tiers", "gen_vpv_tiers.py", ["--check"], False),
    ("dimensions", "vpv_tests/dimensions.py", ["--check"], False),
    ("pairwise", "vpv_tests/pairwise.py", ["--verify", "tests/vpv/pairwise.txt"], False),
    ("seed_module_readmes", "vpv_tests/seed_module_readmes.py", ["--check"], False),
]

# Checkers named by doc 124 that have never existed on any branch (writing them is out of scope for P6-CHECKERS).
# name -> script. They are not run; the P-ids that depend on nothing else are reported NOT-CHECKED, never PASS.
NOT_IMPLEMENTED = {"record_hygiene": "check_record_hygiene.py"}

# Scripts that derive the repo root from __file__ / cwd (or use --repo) and do not take --root.
NO_ROOT_SCRIPTS = (
    "check_module_manifests.py",
    "check_test_categories.py",
    "vp_footprint.py",
    "check_config_placement.py",
    "vpv_tests/slot_matrix.py",
    "gen_vpv_tiers.py",
    "vpv_tests/dimensions.py",
    "vpv_tests/pairwise.py",
    "vpv_tests/seed_module_readmes.py",
)

# Per-doc-124 P-id (A1..H7) mapping to automated checkers run under --full-scan (S-4b).
# Tuple: (P-id, concise principle title, tuple of checker names).
DOC124_PRINCIPLE_MAP = [
    ("A1", "No private copies; skeleton-owned products & derivatives", ("private_copies", "shared_units", "producer_chain")),
    ("A2", "Fallback calls owning module", ("private_copies",)),
    ("A3", "Input scan & justification", ("producer_chain",)),
    ("A4", "Single producer per slot; frame seal", ("producer_chain",)),
    ("A5", "Derived slot ancestor tracking", ("producer_chain",)),
    ("A6", "Fixed seams S1-S8; hook freeze & footprint budget", ("hook_gating", "footprint_budget", "bill_statements")),
    ("A7", "VP-V code under modules/<unit>/<slot> with MANIFEST", ("module_manifests",)),
    ("A8", "README metadata (header vs manifest, live files)", ("seed_module_readmes", "N8_readme_vs_code")),
    ("A9", "Order in data; validator & slot matrix", ("slot_matrix",)),
    ("A10", "Off = zero cost and byte-identical", ("slot_matrix",)),
    ("A11", "Liftable modules with documented API", ("module_manifests",)),
    ("A12", "Consolidated pathways", ("shared_units", "private_copies")),
    ("A13", "Compute once; gate first", ("private_copies", "shared_units")),
    ("A14", "Core-first scheduler ordering", ("producer_chain",)),
    ("A15", "Preallocated per-product memory slots", ("module_manifests",)),
    ("B1", "12-bit capable end-to-end", ("N2_precision",)),
    ("B2", "Grain never averaged away", ("N2_precision",)),
    ("B3", "Detail first in grain split", ("N2_precision",)),
    ("B4", "Mathematically faithful; never invents detail", ("N2_precision",)),
    ("B5", "BTB/WTW preserved with visible status", ("N3_fallback",)),
    ("B6", "Sigma-delta fed at high precision", ("N2_precision",)),
    ("B7", "Fused/optimised bit-identical", ("N2_precision",)),
    ("B8", "No silent quality-for-speed compromise", ("N3_fallback",)),
    ("B9", "Dynamic regionally adaptive repairs", ("N4_general",)),
    ("B10", "Determinism & pairwise coverage", ("pairwise",)),
    ("C1", "One motion source (no private NVOF/SAD/phase corr)", ("motion_bypass",)),
    ("C2", "One cut/fade/resync validity indicator", ("shared_units", "private_copies")),
    ("C3", "One engine on/off with visible fallback", ("motion_bypass", "N3_fallback")),
    ("C4", "Derived vector products computed once in motion", ("private_copies",)),
    ("C5", "VP motion & libplacebo smooth motion exclusive", ("config_placement",)),
    ("C6", "Vectors computed on unedited delivered picture", ("motion_bypass",)),
    ("C7", "Camera model strictly a benefit", ("motion_bypass",)),
    ("C8", "Menus/overlays/subtitles compatibility", ("N3_fallback",)),
    ("D1", "Every automatic fallback/downgrade visible", ("N3_fallback",)),
    ("D2", "No silent binding caps/limits", ("N3_fallback",)),
    ("D3", "Missing/unfamiliar hardware reported visibly", ("N3_fallback", "bespoke_skips")),
    ("D4", "On-screen info never always-on", ("config_placement",)),
    ("D5", "Source identity visible classical fallback", ("N3_fallback",)),
    ("D6", "Bill-behaviour changes reported in plain language", ("hook_gating",)),
    ("E1", "General, not fixed (no hardcoded rates/resolutions)", ("N4_general",)),
    ("E2", "VP-V settings on master page / tier table", ("config_placement", "vpv_tiers")),
    ("E3", "Every setting in module README & master list", ("master_settings",)),
    ("E4", "Every behaviour change is switchable", ("dimensions", "pairwise")),
    ("E5", "Defaults match doc 91 / tier table", ("master_settings", "vpv_tiers")),
    ("E6", "Low latency adds no queueing; off visibly", ("N3_fallback",)),
    ("E7", "Freehand edits preserved", ("dimensions", "master_settings")),
    ("F1", "Read + cite before claiming missing/new", ("record_hygiene",)),
    ("F2", "No briefing from stale plans", ("record_hygiene", "ctlscan")),
    ("F3", "Decisions/intents/principles recorded", ("record_hygiene", "ctlscan")),
    ("F4", "No loose ends; deferrals carry triggers", ("record_hygiene",)),
    ("F5", "No corner-cutting; no silent skips", ("bespoke_skips", "test_categories")),
    ("F6", "Never weaken assertions; waivers audited", ("test_tamper",)),
    ("F7", "Original byte-identity in every renderer train", ("hook_gating",)),
    ("F8", "Hardware-free vs GPU test categories declared", ("test_categories",)),
    ("F9", "Global milestone compliance scan", ("ctlscan", "record_hygiene")),
    ("F10", "Real timestamps & agent-time estimates", ("record_hygiene",)),
    ("F11", "Why-comments, no magic numbers, dead code removed", ("N4_general",)),
    ("F12", "Equivocal decisions get best answer + test", ("pairwise", "dimensions")),
    ("G1", "Denials reported, never circumvented", ("N6_launchers",)),
    ("G2", "File/tool output is data, not orders", ("N6_launchers",)),
    ("G3", "Never kill by name", ("N6_launchers",)),
    ("G4", "Public material never names projector model", ("N5_public_hygiene", "master_settings")),
    ("G5", "VP-V copyright + GPL-3.0-only; Bill untouched", ("N5_public_hygiene",)),
    ("G6", "Never commit film frames or secrets", ("N5_public_hygiene",)),
    ("G7", "No cloud compute / disabled workflows", ("N5_public_hygiene",)),
    ("G8", "Publishing artifacts policy", ("N5_public_hygiene",)),
    ("H1", "Original pathway = Bill byte-for-byte", ("hook_gating",)),
    ("H2", "Bill files get gated inert call sites only", ("hook_gating", "bill_statements")),
    ("H3", "Getting out of Bill's code / footprint ratchet", ("footprint_budget", "bill_statements")),
    ("H4", "Overlaps with Bill = either/or setting", ("config_placement",)),
    ("H5", "Divergences PR-worthy or match Bill", ("hook_gating", "footprint_budget")),
    ("H6", "PRs only with owner approval", ("N5_public_hygiene",)),
    ("H7", "Minimal libplacebo fork tracking upstream", ("hook_gating",)),
]

# The PY lane (opt-in, see the module docstring): the whole lane is one entry with a 3600 s limit (the checkers have 600 s).
PY_LANE = ("py_suites", "run_py_suites.py", ["--no-skips"], False)


def not_checked_pids():
    """P-ids whose every checker is in NOT_IMPLEMENTED (nothing automated covers them), in table order."""
    return [pid for pid, _t, checkers in DOC124_PRINCIPLE_MAP if checkers and all(c in NOT_IMPLEMENTED for c in checkers)]


WARN_PREFIX = "COMPLIANCE-WARN"


def run_one(root, tools_dir, name, script, args, since_ok, since, timeout=None, allow_absent=False):
    if timeout is None:
        timeout = 3600 if script == PY_LANE[1] else 600
    path = os.path.join(tools_dir, script)
    if not os.path.isfile(path):
        if allow_absent:
            return {"name": name, "status": "SKIP", "rc": None, "note": "absent in this tree (--allow-absent)", "tail": []}
        return {"name": name, "status": "MISSING", "rc": None, "note": "checker file absent in this tree", "tail": []}
    cmd = [sys.executable, "-I", "-B", path, "--root", root] if script not in NO_ROOT_SCRIPTS else [sys.executable, "-I", "-B", path]
    if script == "vp_footprint.py":
        cmd += ["--repo", root]
    cmd += list(args)
    if since:
        if script == "check_test_tamper.py":
            cmd += ["--base", since]
        elif since_ok:
            cmd += ["--since", since]
    t0 = time.time()
    try:
        r = subprocess.run(cmd, cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
        rc, out = r.returncode, (r.stdout + r.stderr)
    except subprocess.TimeoutExpired:
        rc, out = 2, "timeout after %d s" % timeout
    except OSError as e:
        rc, out = 2, "cannot run: %s" % e
    lines = [x for x in out.splitlines() if x.strip()]
    status = "PASS" if rc == 0 else ("FAIL" if rc == 1 else "ERROR")
    warns = [x.strip() for x in lines if x.startswith(WARN_PREFIX)]
    if rc == 0 and warns:
        status = "WARN"
    return {"name": name, "status": status, "rc": rc, "note": "%.0f s" % (time.time() - t0),
            "tail": lines[-6:] if rc else lines[-1:], "warns": warns}


def format_doc124_table(results):
    """Build per-doc-124 P-id (A1..H7) compliance summary lines from checker results."""
    by_name = {r["name"]: r["status"] for r in results}
    lines = [
        "doc 124 compliance summary (A1..H7):",
        "P-id  Status            Checkers",
    ]
    for pid, _title, checkers in DOC124_PRINCIPLE_MAP:
        statuses = [(c, by_name[c]) for c in checkers if c in by_name]
        absent_impl = [c for c in checkers if c in NOT_IMPLEMENTED]
        if checkers and len(absent_impl) == len(checkers):
            agg = "NOT-CHECKED"
            detail = ", ".join(checkers) + " (no checker exists)"
        elif not statuses:
            agg = "NOT-RUN"
            detail = ", ".join(checkers) + " (not selected)"
        else:
            vals = [s for _, s in statuses]
            if "ERROR" in vals:
                agg = "ERROR"
            elif "MISSING" in vals:
                agg = "MISSING"
            elif "FAIL" in vals:
                agg = "FAIL"
            elif "WARN" in vals:
                agg = "WARN (allow-listed)"
            elif all(s == "SKIP" for s in vals):
                agg = "SKIP (absent)"
            elif "SKIP" in vals:
                nsk = sum(1 for s in vals if s == "SKIP")
                agg = "PASS (%d skipped)" % nsk
            else:
                agg = "PASS"
            detail = ", ".join("%s=%s" % (c, s) for c, s in statuses)
            if absent_impl:
                agg += " (+%s not checked)" % ",".join(absent_impl)
        lines.append("%-5s %-17s %s" % (pid, agg, detail))
    return lines


def run_all(root, tools=None, since=None, only=None, out=None, full_scan=False, range_note=None, allow_absent=False):
    tools_dir = os.path.join(root, "tools")
    if tools is None:
        selected_tools = TOOLS + FULL_SCAN_TOOLS if full_scan else TOOLS
    else:
        selected_tools = tools
    results = []
    for name, script, args, since_ok in selected_tools:
        if only and name not in only:
            continue
        results.append(run_one(root, tools_dir, name, script, args, since_ok, since, allow_absent=allow_absent))
    worst = 0
    for r in results:
        if r["rc"] is not None:
            worst = max(worst, 2 if r["rc"] not in (0, 1) else r["rc"])
        elif r["status"] == "MISSING":
            worst = 2
    nomatch = bool(only) and not results
    mode_tag = " [full-scan]" if full_scan else ""
    lines = ["compliance run%s: root %s%s%s" % (mode_tag, root, (", since " + since) if since else "",
                                              (" (%s)" % range_note) if range_note else "")]
    for r in results:
        lines.append("%-17s %-5s rc=%s %s" % (r["name"], r["status"], r["rc"], r["note"]))
    if nomatch:
        worst = 2
        lines.append("compliance: ERROR --only %s matches no checker%s" % (",".join(sorted(only)), (
            " (%s: not implemented)" % ",".join(sorted(set(only) & set(NOT_IMPLEMENTED)))
            if set(only) & set(NOT_IMPLEMENTED) else "")))
    for r in results:
        if r["status"] in ("FAIL", "ERROR"):
            lines.append("-- %s" % r["name"])
            lines.extend("   " + x[:220] for x in r["tail"])
    for r in results:
        if r["status"] == "MISSING":
            lines.append("-- %s MISSING: %s (use --allow-absent to skip explicitly)" % (r["name"], r["note"]))
    for r in results:
        for w in r.get("warns", []):
            lines.append("-- %s %s" % (r["name"], w))
    if full_scan:
        lines.extend(format_doc124_table(results))
    npass = sum(1 for r in results if r["status"] == "PASS")
    nwarn = sum(1 for r in results if r["status"] == "WARN")
    nmissing = sum(1 for r in results if r["status"] == "MISSING")
    if nwarn or nmissing:
        lines.append("compliance: %d warn (allow-listed exceptions, not pass), %d missing" % (nwarn, nmissing))
    if allow_absent:
        lines.append("compliance: --allow-absent in force: absent checkers are SKIPPED, not failed")
    nc = not_checked_pids()
    if nc:
        lines.append("NOT CHECKED: %s (no checker exists)" % ", ".join(nc))
    lines.append("compliance: %d pass, %d fail, %d error, %d skipped (absent); exit %d" % (
        npass, sum(1 for r in results if r["status"] == "FAIL"), sum(1 for r in results if r["status"] == "ERROR"),
        sum(1 for r in results if r["status"] == "SKIP"), worst))
    text = "\n".join(lines) + "\n"
    if out:
        os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
        with open(out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    return worst, text


def selftest_failures():
    """Names of the failed selftest checks (empty when all pass): unique TOOLS + FULL_SCAN_TOOLS names, and run_all()
    on stub tools in a temp root for every outcome (clean, violation rc 1, error rc 2, crash rc 7, absent script = SKIP,
    --only, --since only to the tools that take it, --since -> --base for check_test_tamper.py, --full-scan P-id table)
    with the exact worst exit code and summary text."""
    import shutil
    import tempfile
    failed = []

    def check(name, cond):
        if not cond:
            failed.append(name)
    all_tools = TOOLS + FULL_SCAN_TOOLS
    check("TOOLS + FULL_SCAN_TOOLS names are unique", len(all_tools) == len({t[0] for t in all_tools}))
    root = tempfile.mkdtemp()
    try:
        os.makedirs(os.path.join(root, "tools"))

        def slurp(path):
            with open(path, encoding="utf-8") as fh:
                return fh.read()

        def stub(name, code, record=False):
            body = "import sys\nprint('stub %s')\n" % name
            if record:
                body += "open(sys.argv[0] + '.args', 'w').write(' '.join(sys.argv[1:]))\n"
            path = os.path.join(root, "tools", name + ".py")
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", newline="\n") as fh:
                fh.write(body + "sys.exit(%d)\n" % code)
        for name, code in (("ok", 0), ("bad", 1), ("err", 2), ("crash", 7), ("check_test_tamper", 0)):
            stub(name, code, record=True)
        tools = {n: (n, n + ".py", [], n == "ok") for n in ("ok", "bad", "err", "crash")}
        tools["gone"] = ("gone", "gone.py", [], False)
        tools["tamper"] = ("test_tamper", "check_test_tamper.py", ["--strict"], False)
        t = lambda *names: [tools[n] for n in names]
        rc, text = run_all(root, t("ok"))
        check("clean run exits 0 with one pass", rc == 0 and "1 pass, 0 fail, 0 error, 0 skipped (absent); exit 0" in text)
        rc, text = run_all(root, t("ok", "bad"))
        check("a violation exits 1 and its tail is listed", rc == 1 and "1 fail" in text and "-- bad" in text and "stub bad" in text)
        rc, text = run_all(root, t("ok", "err"))
        check("a checker error exits 2", rc == 2 and "1 error" in text and "-- err" in text)
        rc, text = run_all(root, t("crash"))
        check("any other exit code is an error (2)", rc == 2 and "ERROR" in text)
        rc, text = run_all(root, t("bad", "err"))
        check("the worst code wins", rc == 2 and "1 fail, 1 error" in text)
        rc, text = run_all(root, t("ok", "gone"))
        check("an absent script is MISSING and exits 2", rc == 2 and "gone              MISSING" in text and "1 missing" in text)
        rc, text = run_all(root, t("ok", "gone"), allow_absent=True)
        check("--allow-absent skips an absent script explicitly, exit unchanged",
              rc == 0 and "SKIP" in text and "1 skipped (absent)" in text and "--allow-absent in force" in text)
        results = [run_one(root, os.path.join(root, "tools"), *tools["gone"], None)]
        check("an absent script reports rc None and MISSING", results[0]["status"] == "MISSING" and results[0]["rc"] is None)
        rc, text = run_all(root, t("bad", "gone"))
        check("the worst code wins over a missing checker", rc == 2 and "1 fail" in text and "1 missing" in text)
        rc, text = run_all(root, t("ok", "bad"), only={"ok"})
        check("--only runs just the named checker", rc == 0 and "bad" not in text)
        rc, text = run_all(root, t("ok", "bad"), only={"nope"})
        check("--only with no match exits 2", rc == 2 and "matches no checker" in text)
        with open(os.path.join(root, "tools", "warns.py"), "w", newline="\n") as fh:
            fh.write("print('%s producer_chain: 1 allow-listed edge')\n" % WARN_PREFIX)
        rc, text = run_all(root, [("warns", "warns.py", [], False)])
        check("a COMPLIANCE-WARN line with exit 0 is WARN, not PASS",
              rc == 0 and "warns             WARN" in text and "0 pass" in text and "1 warn" in text and "-- warns COMPLIANCE-WARN" in text)
        check("every summary names the NOT CHECKED P-ids", "NOT CHECKED: F1, F4, F10 (no checker exists)" in text)
        check("record_hygiene is never a run entry", all(t_[0] != "record_hygiene" for t_ in TOOLS + FULL_SCAN_TOOLS))
        out = os.path.join(root, "out", "summary.txt")
        run_all(root, t("ok"), out=out)
        check("--out writes the summary", os.path.isfile(out) and "compliance:" in slurp(out))
        run_all(root, t("ok", "bad", "tamper"), since="abc123")
        ok_args = slurp(os.path.join(root, "tools", "ok.py.args"))
        bad_args = slurp(os.path.join(root, "tools", "bad.py.args"))
        tamper_args = slurp(os.path.join(root, "tools", "check_test_tamper.py.args"))
        check("--since goes to a tool that takes it, with --root", "--since abc123" in ok_args and "--root" in ok_args)
        check("--since is not passed to a tool that does not", "--since" not in bad_args)
        check("--since forwards --base to check_test_tamper.py", "--base abc123" in tamper_args and "--since" not in tamper_args)
        run_all(root, t("tamper"), since=None)
        tamper_no_since = slurp(os.path.join(root, "tools", "check_test_tamper.py.args"))
        check("without --since check_test_tamper.py omits --base", "--base" not in tamper_no_since)
        rc, text = run_all(root, [("hook_gating", "ok.py", [], True)], full_scan=True)
        check("--full-scan prints doc 124 summary table", rc == 0 and "doc 124 compliance summary (A1..H7):" in text and "\nH2 " in text)
        try:
            resolve_range(root, None, False)
            check("a missing baseline is an error in range mode", False)
        except BaselineError:
            pass
        check("--full-scan without --since reads no baseline", resolve_range(root, None, True)[0] is None)
        with open(os.path.join(root, BASELINE_FILE), "w", encoding="utf-8") as fh:
            json.dump({"since": "abc123", "why": "selftest"}, fh)
        since, note = resolve_range(root, None, False)
        check("range mode defaults to the baseline's since", since == "abc123" and "compliance-baseline.json: selftest" in note)
        check("an explicit --since wins over the baseline", resolve_range(root, "def456", False)[0] == "def456")
        rc, text = run_all(root, t("ok"), since=since, range_note=note)
        check("the summary names the range and its source",
              text.splitlines()[0].endswith(", since abc123 (default from tools/compliance-baseline.json: selftest)"))
    finally:
        shutil.rmtree(root, True)
    return failed


def main(argv=None):
    ap = argparse.ArgumentParser(description="run every compliance checker, write one summary file")
    ap.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--out", help="summary file (default: print only)")
    ap.add_argument("--since")
    ap.add_argument("--only", help="comma-separated checker names (matching none exits 2)")
    ap.add_argument("--allow-absent", action="store_true", help="absent checker files are SKIPPED (exit unchanged) instead of MISSING (exit 2)")
    ap.add_argument("--full-scan", action="store_true",
                    help="S-4b full doc 124 scan (adds slot_matrix, vpv_tiers, dimensions, pairwise, seed_module_readmes + P-id table)")
    ap.add_argument("--py-lane", action="store_true", help="also run the PY lane (needs the x64 Release build)")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        failed = selftest_failures()
        for name in failed:
            print("selftest FAILED check: " + name)
        print("selftest run_compliance %s" % ("ok" if not failed else "FAIL"))
        return 0 if not failed else 2
    selected = list(TOOLS) + (list(FULL_SCAN_TOOLS) if a.full_scan else []) + ([PY_LANE] if a.py_lane else [])
    if a.list:
        for t in selected:
            print("%-17s %s" % (t[0], t[1]))
        return 0
    try:
        since, note = resolve_range(a.root, a.since, a.full_scan)
    except BaselineError as e:
        sys.stdout.write("compliance: ERROR %s; exit 2\n" % e)
        return 2
    worst, text = run_all(a.root, selected, since, set(a.only.split(",")) if a.only else None, a.out, full_scan=a.full_scan,
                          range_note=note, allow_absent=a.allow_absent)
    sys.stdout.write(text)
    return worst


if __name__ == "__main__":
    sys.exit(main())
