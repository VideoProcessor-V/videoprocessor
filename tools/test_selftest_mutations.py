# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-RG-P3..P8: the --selftest of a checker must FAIL when the checker is gutted. Each case loads the checker, applies one
mutation (a deleted pattern, a function that no longer discriminates) and asserts that its selftest now reports failures;
the unmutated checker reports none. Before these selftests, gutting the same code still printed "selftest ok"."""
import contextlib
import importlib.util
import io
import json
import os
import re
import shutil
import stat
import subprocess
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
NEVER = re.compile(r"(?!x)x")   # matches nothing


def load(*parts):
    path = os.path.join(_dir, *parts)
    spec = importlib.util.spec_from_file_location("mut_" + os.path.basename(path)[:-3], path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fails(module):
    """True when the module's selftest reports a failed check, or crashes (a gutted function that the selftest then trips
    over is a failed selftest too)."""
    try:
        return bool(module.selftest_failures())
    except Exception:
        return True


def pairwise_failures(module):
    """pairwise.selftest asserts; (True when it raised AssertionError)."""
    with contextlib.redirect_stdout(io.StringIO()):
        try:
            module.selftest()
        except AssertionError:
            return True
    return False


class CleanCheckersPass(unittest.TestCase):
    def test_every_selftest_is_clean_on_the_unmutated_checker(self):
        self.assertEqual(load("run_compliance.py").selftest_failures(), [])
        self.assertEqual(load("check_test_tamper.py").selftest_failures(), [])
        self.assertEqual(load("check_launcher_workarounds.py").selftest_failures(), [])
        self.assertEqual(load("check_fallback_coverage.py").selftest_failures(), [])
        self.assertEqual(load("check_precision.py").selftest_failures(), [])
        self.assertFalse(pairwise_failures(load("vpv_tests", "pairwise.py")))

    def test_each_selftest_command_exits_zero(self):
        for name in ("run_compliance", "check_test_tamper", "check_launcher_workarounds", "check_fallback_coverage", "check_precision"):
            with self.subTest(checker=name), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(load(name + ".py").main(["--selftest"]), 0)


class RunComplianceMutations(unittest.TestCase):
    def test_a_run_all_that_always_exits_zero_fails_the_selftest(self):
        m = load("run_compliance.py")
        m.run_all = lambda *a, **k: (0, "compliance: 1 pass, 0 fail, 0 error, 0 skipped (absent); exit 0\n")
        self.assertTrue(fails(m))

    def test_a_run_one_that_always_passes_fails_the_selftest(self):
        m = load("run_compliance.py")
        m.run_one = lambda root, td, name, *a, **k: {"name": name, "status": "PASS", "rc": 0, "note": "", "tail": []}
        self.assertTrue(fails(m))

    def test_a_run_one_that_passes_an_absent_script_fails_the_selftest(self):
        m = load("run_compliance.py")
        real = m.run_one

        def absent_passes(root, td, name, script, *a, **k):
            r = real(root, td, name, script, *a, **k)
            if not os.path.isfile(os.path.join(td, script)):
                r = dict(r, status="PASS", rc=0)
            return r
        m.run_one = absent_passes
        self.assertTrue(fails(m))

    def test_a_run_one_that_quietly_skips_an_absent_script_fails_the_selftest(self):
        # P6-CHECKERS T-11: the old fail-open behaviour (absent = SKIP, rc None, exit unchanged) must trip the selftest.
        m = load("run_compliance.py")
        real = m.run_one

        def absent_skips(root, td, name, script, *a, **k):
            r = real(root, td, name, script, *a, **k)
            if not os.path.isfile(os.path.join(td, script)):
                r = dict(r, status="SKIP", rc=None, note="absent in this tree")
            return r
        m.run_one = absent_skips
        self.assertTrue(fails(m))

    def test_a_duplicated_tool_name_fails_the_selftest(self):
        m = load("run_compliance.py")
        m.TOOLS = m.TOOLS + [m.TOOLS[0]]
        self.assertIn("TOOLS + FULL_SCAN_TOOLS names are unique", m.selftest_failures())


class TestTamperMutations(unittest.TestCase):
    def test_each_gutted_function_fails_the_selftest(self):
        for attr, replacement in (
                ("classify", lambda p: "other"),
                ("judge", lambda files, message: ([], [], False)),
                ("has_waiver", lambda message: True),
                ("late_waivers", lambda msgs: set()),
                ("parse_ledger", lambda text: []),
                ("gate_check", lambda root, record, sha: (True, "")),
                ("tip_of", lambda rng: "HEAD")):
            with self.subTest(gutted=attr):
                m = load("check_test_tamper.py")
                setattr(m, attr, replacement)
                self.assertTrue(fails(m))

    def test_each_deleted_class_glob_fails_the_selftest(self):
        for attr in ("CHECKER_GLOBS", "BASELINE_GLOBS"):
            with self.subTest(emptied=attr):
                m = load("check_test_tamper.py")
                setattr(m, attr, [])
                self.assertTrue(fails(m))

    def test_a_dropped_allow_rx_or_row_rx_fails_the_selftest(self):
        for attr in ("ALLOW_RX", "PRODUCT_ROW_RX", "WAIVER_RX", "WAIVES_RX", "LEDGER_SHA_RX", "VERDICT_RX"):
            with self.subTest(dropped=attr):
                m = load("check_test_tamper.py")
                setattr(m, attr, NEVER)
                self.assertTrue(fails(m))

    def test_a_negative_rx_that_matches_nothing_fails_the_selftest(self):
        m = load("check_test_tamper.py")
        m.NEGATIVE_RX = NEVER
        self.assertTrue(fails(m))


class B1WaiverRegisterMutations(unittest.TestCase):
    """P8B-02 / B11: end-to-end tamper mutation proofs covering B1 waiver-register, grant, remerge, and category downgrade."""

    @staticmethod
    def _rmtree(d):
        def fix(func, path, _):
            os.chmod(path, stat.S_IWRITE)
            func(path)
        if "onexc" in shutil.rmtree.__code__.co_varnames:
            shutil.rmtree(d, onexc=fix)
        else:
            shutil.rmtree(d, onerror=fix)

    def _build_fixture(self):
        m = load("check_test_tamper.py")
        repo = tempfile.mkdtemp(prefix="vp_b1mut_repo_")
        gate = tempfile.mkdtemp(prefix="vp_b1mut_gate_")
        self.addCleanup(self._rmtree, repo)
        self.addCleanup(self._rmtree, gate)
        env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@t",
                   GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@t")

        def git(*args):
            p = subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True, encoding="utf-8", env=env)
            self.assertEqual(p.returncode, 0, p.stderr)
            return p.stdout.strip()

        def write(rel, text):
            full = os.path.join(repo, *rel.split("/"))
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(text)

        def commit(msg, allow_empty=False):
            git("add", "-A")
            args = ["commit", "-q", "-m", msg]
            if allow_empty:
                args.append("--allow-empty")
            git(*args)
            return git("rev-parse", "HEAD")

        def granted_entry(wid, grantor="coordinator"):
            return {
                "id": wid, "grantor": grantor, "date": "2026-11-29", "reason": "test",
                "finding": "test", "grant_record": f"waiver-grants/{wid}.md", "status": "granted",
            }

        def write_grant(wid, commits_line, grantor="coordinator", extra=""):
            gdir = os.path.join(gate, "waiver-grants")
            os.makedirs(gdir, exist_ok=True)
            with open(os.path.join(gdir, wid + ".md"), "w", encoding="utf-8", newline="\n") as fh:
                fh.write(f"GRANT {wid}\nGrantor: {grantor}\nBasis: test\nCommits: {commits_line}\n{extra}")

        def write_register(entries):
            write("docs/audit/waiver-register.json",
                  json.dumps({"legacy_range": {"base": base, "tip": tip}, "entries": entries}, indent=1) + "\n")

        git("init", "-q")
        write("tools/check_demo.py", "ok = 1\n")
        write("tools/test-categories.json", json.dumps({"entries": [{"kind": "method", "value": "A::T", "category": "Cpu"}]}) + "\n")
        commit("root")
        write("tools/check_demo.py", "ok = 2\n")
        base = commit("base\n\nWAIVER-PRE: pre-register")
        tip = commit("tip", allow_empty=True)
        m.LEGACY_BASE, m.LEGACY_TIP = base, tip

        entries = [granted_entry("WAIVER-REG-LAND")]
        write_register(entries)
        land = commit("land register\n\nWAIVER-REG-LAND: land test register")
        write_grant("WAIVER-REG-LAND", land)

        def run_strict():
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = m.main(["--root", repo, "--gate-root", gate, "--range", land + "..HEAD", "--strict"])
            return rc, buf.getvalue()

        return m, repo, gate, write, commit, granted_entry, write_grant, write_register, entries, land, run_strict

    def test_clean_granted_waiver_passes_as_positive_control(self):
        _, _, _, write, commit, granted_entry, write_grant, write_register, entries, _, run_strict = self._build_fixture()
        write("tools/check_demo.py", "ok = 3\n")
        sha = commit("legit checker edit\n\nWAIVER-CLEAN-1: approved edit")
        entries.append(granted_entry("WAIVER-CLEAN-1"))
        write_register(entries)
        reg_sha = commit("register clean waiver\n\nWAIVER-CLEAN-1: register")
        write_grant("WAIVER-CLEAN-1", f"{sha}, {reg_sha}")
        rc, out = run_strict()
        self.assertEqual(rc, 0, out)

    def test_mutation_1_forged_self_issued_waiver_absent_from_register_fails(self):
        _, _, _, write, commit, _, _, _, _, _, run_strict = self._build_fixture()
        write("tools/check_demo.py", "ok = 99\n")
        commit("forged edit\n\nWAIVER-SELF-ISSUED: invented by coder")
        rc, out = run_strict()
        self.assertEqual(rc, 1, out)
        self.assertIn("unregistered", out)

    def test_mutation_2_grant_with_mismatched_commit_sha_fails(self):
        _, _, _, write, commit, granted_entry, write_grant, write_register, entries, _, run_strict = self._build_fixture()
        write("tools/check_demo.py", "ok = 4\n")
        commit("checker edit\n\nWAIVER-BAD-SHA: approved")
        entries.append(granted_entry("WAIVER-BAD-SHA"))
        write_register(entries)
        reg_sha = commit("register bad sha\n\nWAIVER-BAD-SHA: register")
        write_grant("WAIVER-BAD-SHA", f"deadbeef0000, {reg_sha}")
        rc, out = run_strict()
        self.assertEqual(rc, 1, out)

    def test_mutation_3_untrusted_grantor_and_missing_grant_file_fail(self):
        _, _, _, write, commit, granted_entry, write_grant, write_register, entries, _, run_strict = self._build_fixture()
        write("tools/check_demo.py", "ok = 5\n")
        sha = commit("checker edit\n\nWAIVER-UNTRUSTED: approved")
        entries.append(granted_entry("WAIVER-UNTRUSTED"))
        write_register(entries)
        reg_sha = commit("register untrusted\n\nWAIVER-UNTRUSTED: register")
        # Missing grant file -> fails closed.
        rc_missing, out_missing = run_strict()
        self.assertEqual(rc_missing, 1, out_missing)
        # Untrusted grantor (coder instead of coordinator/owner) -> fails closed.
        write_grant("WAIVER-UNTRUSTED", f"{sha}, {reg_sha}", grantor="coder")
        rc_bad, out_bad = run_strict()
        self.assertEqual(rc_bad, 1, out_bad)

    def test_mutation_4_revoked_grant_or_wrong_scope_late_waives_fails(self):
        _, _, _, write, commit, granted_entry, write_grant, write_register, entries, _, run_strict = self._build_fixture()
        write("tools/check_demo.py", "ok = 6\n")
        unwaived = commit("unwaived edit")
        entries.append(granted_entry("WAIVER-LATE-1"))
        write_register(entries)
        late_sha = commit(f"late waive\n\nWAIVER-LATE-1: late\nWaives: {unwaived}")
        # Grant lists only late_sha (omits unwaived target SHA -> wrong scope remerge).
        write_grant("WAIVER-LATE-1", late_sha)
        rc_scope, out_scope = run_strict()
        self.assertEqual(rc_scope, 1, out_scope)
        # Grant covers both SHAs but carries a REVOKED line -> fails closed.
        write_grant("WAIVER-LATE-1", f"{unwaived}, {late_sha}", extra="REVOKED: superseded\n")
        rc_rev, out_rev = run_strict()
        self.assertEqual(rc_rev, 1, out_rev)

    def test_mutation_5_silent_test_categories_cpu_to_gpuhardware_downgrade_fails(self):
        _, _, _, write, commit, _, _, _, _, _, run_strict = self._build_fixture()
        write("tools/test-categories.json",
              json.dumps({"entries": [{"kind": "method", "value": "A::T", "category": "GpuHardware"}]}) + "\n")
        commit("silent category downgrade without waiver")
        rc, out = run_strict()
        self.assertEqual(rc, 1, out)
        self.assertIn("tools/test-categories.json", out)


class LauncherMutations(unittest.TestCase):
    def test_deleting_any_one_pattern_fails_the_selftest(self):
        ids = [pid for pid, _ in load("check_launcher_workarounds.py").PATTERNS]
        self.assertEqual(len(ids), 6)
        for pid in ids:
            with self.subTest(deleted=pid):
                m = load("check_launcher_workarounds.py")
                m.PATTERNS = [(p, rx) for p, rx in m.PATTERNS if p != pid]
                self.assertTrue(fails(m))

    def test_deleting_the_cmd_wrapper_rule_fails_the_selftest(self):
        m = load("check_launcher_workarounds.py")
        m.WRAP_RX = NEVER
        self.assertTrue(fails(m))

    def test_an_evaluate_that_allows_everything_fails_the_selftest(self):
        m = load("check_launcher_workarounds.py")
        m.evaluate = lambda hits, allow, added=None: ([], [])
        self.assertTrue(fails(m))

    def test_an_evaluate_that_ignores_the_reason_and_row_fails_the_selftest(self):
        m = load("check_launcher_workarounds.py")
        real = m.evaluate
        m.evaluate = lambda hits, allow, added=None: real(hits, [dict(e, reason="r", row="x") for e in allow], added)
        self.assertTrue(fails(m))


class FallbackMutations(unittest.TestCase):
    def test_deleting_a_site_class_fails_the_selftest(self):
        for attr in ("LOG_CALL", "CAP", "PLERR"):
            with self.subTest(deleted=attr):
                m = load("check_fallback_coverage.py")
                setattr(m, attr, NEVER)
                self.assertTrue(fails(m))

    def test_a_cover_or_tag_that_matches_nothing_or_everything_fails_the_selftest(self):
        for attr, rx in (("COVER", NEVER), ("COVER", re.compile("")), ("TAG", NEVER), ("TAG", re.compile("")), ("FB_WORDS", NEVER)):
            with self.subTest(mutated=attr, rx=rx.pattern):
                m = load("check_fallback_coverage.py")
                setattr(m, attr, rx)
                self.assertTrue(fails(m))

    def test_a_catalog_hits_that_finds_nothing_fails_the_selftest(self):
        m = load("check_fallback_coverage.py")
        m.catalog_hits = lambda root: []
        self.assertTrue(fails(m))

    def test_a_catalog_hits_that_always_complains_fails_the_selftest(self):
        m = load("check_fallback_coverage.py")
        m.catalog_hits = lambda root: [{"file": "catalog:x:formatter"}]
        self.assertTrue(fails(m))


class PrecisionMutations(unittest.TestCase):
    def test_deleting_a_rule_fails_the_selftest(self):
        for attr in ("FMT", "SHIFT", "SHIFT_CONST_DEF", "SHIFT_CTX", "U8", "U8_CTX", "TAG"):
            with self.subTest(deleted=attr):
                m = load("check_precision.py")
                setattr(m, attr, NEVER)
                self.assertTrue(fails(m))

    def test_a_named_shift_that_never_matches_fails_the_selftest(self):
        m = load("check_precision.py")
        m._named_shift = lambda names: None
        self.assertTrue(fails(m))

    def test_shift_constants_that_finds_nothing_fails_the_selftest(self):
        m = load("check_precision.py")
        m.shift_constants = lambda text: set()
        self.assertTrue(fails(m))

    def test_a_context_that_matches_everything_fails_the_selftest(self):
        for attr in ("SHIFT_CTX", "U8_CTX"):
            with self.subTest(widened=attr):
                m = load("check_precision.py")
                setattr(m, attr, re.compile(""))
                self.assertTrue(fails(m))


class PairwiseMutations(unittest.TestCase):
    def test_a_verify_that_reports_nothing_fails_the_selftest(self):
        m = load("vpv_tests", "pairwise.py")
        m.verify = lambda dims, lines: []
        self.assertTrue(pairwise_failures(m))

    def test_a_verify_that_always_reports_a_miss_fails_the_selftest(self):
        m = load("vpv_tests", "pairwise.py")
        m.verify = lambda dims, lines: [("a", "0", "b", "x")]
        self.assertTrue(pairwise_failures(m))

    def test_a_verify_that_ignores_the_rows_fails_the_selftest(self):
        m = load("vpv_tests", "pairwise.py")
        real = m.verify
        m.verify = lambda dims, lines: real(dims, [])
        self.assertTrue(pairwise_failures(m))


if __name__ == "__main__":
    unittest.main()
