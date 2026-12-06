# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
import importlib.util
import os
import tempfile
import unittest

_p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "run_compliance.py")
_s = importlib.util.spec_from_file_location("run_compliance", _p)
RC = importlib.util.module_from_spec(_s)
_s.loader.exec_module(RC)


def _tool(root, name, code, record_args=False):
    path = os.path.join(root, "tools", name)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    body = "import sys\nprint('x')\n"
    if record_args:
        body += "open(sys.argv[0] + '.args', 'w').write(' '.join(sys.argv[1:]))\n"
    with open(path, "w", newline="\n") as fh:
        fh.write(body + "sys.exit(%d)\n" % code)


class RunComplianceTests(unittest.TestCase):
    TOOLS = [("a", "a.py", [], False), ("b", "b.py", [], False), ("c", "c.py", [], False), ("gone", "gone.py", [], False)]

    def test_worst_code_wins(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            _tool(r, "b.py", 1)
            out = os.path.join(r, "out", "compliance.txt")
            rc, text = RC.run_all(r, self.TOOLS[:2], out=out)
            self.assertEqual(rc, 1)
            self.assertIn("1 pass, 1 fail, 0 error", text)
            self.assertTrue(os.path.isfile(out))
            _tool(r, "c.py", 2)
            self.assertEqual(RC.run_all(r, self.TOOLS[:3])[0], 2)

    # P6-CHECKERS T-11: an absent checker is MISSING and exits 2 (it used to be SKIP with exit 0).
    def test_absent_checker_is_missing_and_exits_2(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            _tool(r, "b.py", 1)
            rc, text = RC.run_all(r, self.TOOLS[:1] + self.TOOLS[3:])
            self.assertEqual(rc, 2, text)
            self.assertRegex(text, r"(?m)^gone\s+MISSING\b")
            self.assertNotRegex(text, r"(?m)^gone\s+(SKIP|PASS)\b")
            # MISSING outranks a violation (the worst code wins).
            self.assertEqual(RC.run_all(r, self.TOOLS[:2] + self.TOOLS[3:])[0], 2)

    def test_negative_control_all_present_has_no_missing(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            rc, text = RC.run_all(r, self.TOOLS[:1])
            self.assertEqual(rc, 0, text)
            self.assertNotIn("MISSING", text)

    def test_main_absent_checker_exits_2_and_allow_absent_restores_skip(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_hook_gating.py", 0)   # check_bill_statements.py is absent in this root
            argv = ["--root", r, "--only", "hook_gating,bill_statements", "--since", "abc1234"]
            rc, text = self._main_text(argv)
            self.assertEqual(rc, 2, text)
            self.assertRegex(text, r"(?m)^bill_statements\s+MISSING\b")
            rc, text = self._main_text(argv + ["--allow-absent"])
            self.assertEqual(rc, 0, text)
            self.assertRegex(text, r"(?m)^bill_statements\s+SKIP\b")
            self.assertRegex(text, r"(?m)^hook_gating\s+PASS\b")
            self.assertIn("allow-absent", text, "the summary must say the absent checkers were allowed explicitly")

    def test_main_only_matching_nothing_exits_2(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_hook_gating.py", 0)
            rc, text = self._main_text(["--root", r, "--only", "nonexistent", "--since", "abc1234"])
            self.assertEqual(rc, 2, text)
            # negative control: a matching --only on the same root is clean
            rc, text = self._main_text(["--root", r, "--only", "hook_gating", "--since", "abc1234"])
            self.assertEqual(rc, 0, text)

    def test_not_implemented_ids_are_not_checked_in_every_summary(self):
        # check_record_hygiene.py has never existed: F4 and F10 are NOT CHECKED, never PASS and never a silent SKIP.
        registered = {t[0] for t in RC.TOOLS + RC.FULL_SCAN_TOOLS}
        self.assertNotIn("record_hygiene", registered)
        self.assertIn("record_hygiene", repr(RC.NOT_IMPLEMENTED))
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            rc, text = RC.run_all(r, self.TOOLS[:1])
            self.assertEqual(rc, 0, text)
            self.assertIn("NOT CHECKED: F1, F4, F10 (no checker exists)", text)

    def test_all_clean_is_zero(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            self.assertEqual(RC.run_all(r, self.TOOLS[:1])[0], 0)

    def test_only_filter(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "a.py", 0)
            _tool(r, "b.py", 1)
            self.assertEqual(RC.run_all(r, self.TOOLS[:2], only={"a"})[0], 0)

    def test_selftest(self):
        self.assertEqual(RC.main(["--selftest"]), 0)

    def test_all_registered_tools_exist(self):
        tools_dir = os.path.dirname(os.path.abspath(__file__))
        self.assertTrue(RC.TOOLS)
        for name, script, _, _ in RC.TOOLS:
            path = os.path.join(tools_dir, script)
            self.assertTrue(os.path.isfile(path), f"registered compliance tool '{name}' missing: {path}")

    def test_py_lane_is_opt_in_and_registered(self):
        # TQ-RG-P1: the PY lane (every Python suite) is not in the default checker list; --py-lane adds it.
        self.assertNotIn("py_suites", [t[0] for t in RC.TOOLS])
        self.assertEqual(RC.PY_LANE[:2], ("py_suites", "run_py_suites.py"))
        self.assertTrue(os.path.isfile(os.path.join(os.path.dirname(_p), RC.PY_LANE[1])))
        import contextlib
        import io
        for flag, expected in (([], False), (["--py-lane"], True)):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(RC.main(["--list"] + flag), 0)
            self.assertEqual("py_suites" in out.getvalue(), expected, flag)

    def test_py_lane_has_a_longer_limit_than_a_checker(self):
        import subprocess
        seen = []
        real = subprocess.run
        subprocess.run = lambda *a, **k: (seen.append(k.get("timeout")), real(*a, **k))[1]
        try:
            with tempfile.TemporaryDirectory() as r:
                _tool(r, "run_py_suites.py", 0)
                _tool(r, "a.py", 0)
                RC.run_all(r, [RC.PY_LANE, ("a", "a.py", [], False)])
        finally:
            subprocess.run = real
        self.assertEqual(seen, [3600, 600])

    def test_full_scan_lists_all_s4b_tools_and_doc124_map(self):
        import contextlib
        import io
        # record_hygiene is NOT_IMPLEMENTED (P6-CHECKERS T-11): it is no longer an expected full-scan tool.
        expected_s4b = ("slot_matrix", "vpv_tiers", "dimensions", "pairwise", "seed_module_readmes")
        for flag, present in (([], False), (["--full-scan"], True)):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(RC.main(["--list"] + flag), 0)
            for name in expected_s4b:
                self.assertEqual(name in out.getvalue(), present, (flag, name))
        tools_dir = os.path.dirname(os.path.abspath(__file__))
        for name, script, _, _ in RC.FULL_SCAN_TOOLS:
            if name == "record_hygiene":
                continue
            self.assertTrue(os.path.isfile(os.path.join(tools_dir, script)), f"full-scan tool '{name}' missing: {script}")
        registered = {t[0] for t in RC.TOOLS + RC.FULL_SCAN_TOOLS}
        pids = [row[0] for row in RC.DOC124_PRINCIPLE_MAP]
        for expected_pid in ("A1", "A15", "B1", "B10", "C1", "C8", "D1", "D6", "E1", "E7", "F1", "F12", "G1", "G8", "H1", "H7"):
            self.assertIn(expected_pid, pids)
        for pid, _title, checkers in RC.DOC124_PRINCIPLE_MAP:
            self.assertTrue(checkers, f"{pid} has no mapped checkers")
            for c in checkers:
                if c in registered:
                    continue
                self.assertIn(c, repr(RC.NOT_IMPLEMENTED), f"{pid} references unregistered checker {c}")

    def test_full_scan_negative_control_failing_slot_matrix_exits_1(self):
        with tempfile.TemporaryDirectory() as r:
            for name, script, _, _ in RC.TOOLS + RC.FULL_SCAN_TOOLS:
                if name == "record_hygiene":
                    continue
                _tool(r, script, 0, record_args=(name == "slot_matrix"))
            rc_ok, text_ok = RC.run_all(r, full_scan=True)
            self.assertEqual(rc_ok, 0)
            self.assertIn("doc 124 compliance summary (A1..H7):", text_ok)
            self.assertIn("A9    PASS", text_ok)
            for pid in ("F1", "F4", "F10"):
                self.assertRegex(text_ok, r"(?m)^%s\s+NOT-CHECKED\b" % pid)
                self.assertNotRegex(text_ok, r"(?m)^%s\s+(PASS|SKIP)" % pid)
            self.assertIn("NOT CHECKED: F1, F4, F10 (no checker exists)", text_ok)
            self.assertNotIn("MISSING", text_ok)
            # slot_matrix does not take --root; verify --root was NOT injected.
            with open(os.path.join(r, "tools", "vpv_tests", "slot_matrix.py.args"), encoding="utf-8") as fh:
                sm_args = fh.read()
            self.assertIn("--check", sm_args)
            self.assertNotIn("--root", sm_args)
            # Negative control: failing slot_matrix turns --full-scan exit code to 1 and marks A9/A10 FAIL.
            _tool(r, "vpv_tests/slot_matrix.py", 1)
            rc_fail, text_fail = RC.run_all(r, full_scan=True)
            self.assertEqual(rc_fail, 1)
            self.assertIn("-- slot_matrix", text_fail)
            self.assertIn("A9    FAIL", text_fail)
            self.assertIn("A10   FAIL", text_fail)
            # Checker error (rc 2) propagates rc 2 and marks A9 ERROR.
            _tool(r, "vpv_tests/slot_matrix.py", 2)
            rc_err, text_err = RC.run_all(r, full_scan=True)
            self.assertEqual(rc_err, 2)
            self.assertIn("A9    ERROR", text_err)

    def test_since_forwards_base_to_check_test_tamper_only_when_set(self):
        tamper = [("test_tamper", "check_test_tamper.py", ["--strict"], False)]
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_test_tamper.py", 0, record_args=True)
            rc, _ = RC.run_all(r, tamper, since="d01f67e84")
            self.assertEqual(rc, 0)
            with open(os.path.join(r, "tools", "check_test_tamper.py.args"), encoding="utf-8") as fh:
                with_since = fh.read()
            self.assertIn("--base d01f67e84", with_since)
            self.assertNotIn("--since", with_since)
            rc, _ = RC.run_all(r, tamper, since=None)
            self.assertEqual(rc, 0)
            with open(os.path.join(r, "tools", "check_test_tamper.py.args"), encoding="utf-8") as fh:
                without_since = fh.read()
            self.assertNotIn("--base", without_since)
            self.assertNotIn("--since", without_since)

    # W6 fix A3: the default range of a range run comes from the committed tools/compliance-baseline.json and is printed.
    def _main_text(self, argv):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = RC.main(argv)
        return rc, out.getvalue()

    def test_default_range_comes_from_the_baseline_file_and_is_printed(self):
        import json
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_hook_gating.py", 0, record_args=True)
            _tool(r, "check_test_tamper.py", 0, record_args=True)
            with open(os.path.join(r, "tools", "compliance-baseline.json"), "w", encoding="utf-8") as fh:
                json.dump({"since": "feedc0de1", "why": "unit test"}, fh)
            rc, text = self._main_text(["--root", r, "--only", "hook_gating,test_tamper"])
            self.assertEqual(rc, 0)
            self.assertIn(", since feedc0de1 (default from tools/compliance-baseline.json: unit test)", text.splitlines()[0])
            with open(os.path.join(r, "tools", "check_hook_gating.py.args"), encoding="utf-8") as fh:
                self.assertIn("--since feedc0de1", fh.read())
            with open(os.path.join(r, "tools", "check_test_tamper.py.args"), encoding="utf-8") as fh:
                self.assertIn("--base feedc0de1", fh.read())
            # An explicit --since wins and is labelled as such.
            rc, text = self._main_text(["--root", r, "--only", "hook_gating", "--since", "0123abcd"])
            self.assertIn(", since 0123abcd (--since)", text.splitlines()[0])
            # --full-scan without --since stays exhaustive: no range is passed.
            rc, text = self._main_text(["--root", r, "--only", "hook_gating", "--full-scan"])
            self.assertNotIn("since", text.splitlines()[0])
            with open(os.path.join(r, "tools", "check_hook_gating.py.args"), encoding="utf-8") as fh:
                self.assertNotIn("--since", fh.read())

    def test_missing_or_malformed_baseline_is_an_error_not_a_silent_range(self):
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_hook_gating.py", 0)
            rc, text = self._main_text(["--root", r, "--only", "hook_gating"])
            self.assertEqual(rc, 2)
            self.assertIn("compliance-baseline.json unreadable", text)
            with open(os.path.join(r, "tools", "compliance-baseline.json"), "w", encoding="utf-8") as fh:
                fh.write('{"since": ""}')
            rc, text = self._main_text(["--root", r, "--only", "hook_gating"])
            self.assertEqual(rc, 2)
            self.assertIn("needs non-empty string fields", text)

    def test_committed_baseline_has_valid_commit_sha_and_why(self):
        import re
        import subprocess
        repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        since, why = RC.load_baseline(repo)
        self.assertRegex(since, r"^[0-9a-f]{7,40}$")
        self.assertTrue(why.strip())
        probe = subprocess.run(
            ["git", "-C", repo, "rev-parse", "--verify", since + "^{commit}"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(probe.returncode, 0, f"baseline commit {since!r} not found in git: {probe.stderr}")

    def test_bill_statements_enforce_is_wired_in_compliance_and_chain_gate(self):
        entry = [t for t in RC.TOOLS if t[0] == "bill_statements"]
        self.assertEqual(entry, [("bill_statements", "check_bill_statements.py", ["--enforce"], False)])
        self.assertNotIn("check_bill_statements.py", RC.NO_ROOT_SCRIPTS)
        by_pid = {pid: checkers for pid, _title, checkers in RC.DOC124_PRINCIPLE_MAP}
        for pid in ("A6", "H2", "H3"):
            self.assertIn("bill_statements", by_pid[pid], f"bill_statements missing from DOC124 {pid}")
        with tempfile.TemporaryDirectory() as r:
            _tool(r, "check_bill_statements.py", 0, record_args=True)
            rc, _ = RC.run_all(r, entry, since="deadbeef0")
            self.assertEqual(rc, 0)
            with open(os.path.join(r, "tools", "check_bill_statements.py.args"), encoding="utf-8") as fh:
                args = fh.read()
            self.assertIn("--root " + r, args)
            self.assertIn("--enforce", args)
            self.assertNotIn("--since", args)
        gate_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "run_chain_gate.ps1")
        with open(gate_path, encoding="utf-8") as fh:
            gate = fh.read()
        self.assertIn('@("tools/check_bill_statements.py", "--enforce")', gate)


class ReadmeCheckerMappingIsNarrowed(unittest.TestCase):
    """SW-TOOLS T-13: check_readme_vs_code.py compares a module README's header metadata (slot, unit, order, status) and
    the manifest's live files with MANIFEST.json (its docstring, checks 1-4). Base credits it for A8 and also for D1
    (fallbacks visible), E3 (every setting in README + master list) and F1 (read + cite before claiming new), none of which
    it inspects, so a clean README header turned those rows PASS. It may only be credited for A8, under a row named for
    what it checks ("README metadata")."""

    UNCHECKED = ("D1", "E3", "F1")

    @staticmethod
    def readme_checker():
        hits = [entry for entry in RC.TOOLS + RC.FULL_SCAN_TOOLS if entry[1] == "check_readme_vs_code.py"]
        if len(hits) != 1:
            raise AssertionError("check_readme_vs_code.py registered %d times" % len(hits))
        return hits[0][0]

    def test_the_readme_checker_is_credited_for_a8_only(self):
        name = self.readme_checker()
        credited = [pid for pid, _title, checkers in RC.DOC124_PRINCIPLE_MAP if name in checkers]
        self.assertEqual(credited, ["A8"])

    def test_the_row_is_named_readme_metadata(self):
        # The rename may sit on the checker's row in the tool table or on the P-id row that credits it.
        name = self.readme_checker()
        titles = [title for _pid, title, checkers in RC.DOC124_PRINCIPLE_MAP if name in checkers]
        self.assertTrue(any("README metadata" in text for text in [name] + titles), (name, titles))

    def test_the_uncredited_rows_do_not_pass_on_the_readme_checker(self):
        # Full scan with only the README checker run (and passing): base prints PASS for D1, E3 and F1 on its result
        # alone. Narrowed, those rows no longer list it, so its PASS cannot reach them (NOT-RUN / NOT-CHECKED instead).
        # Negative control: A8 still reports the checker's PASS.
        name = self.readme_checker()
        lines = RC.format_doc124_table([{"name": name, "status": "PASS"}])
        rows = {line.split()[0]: line for line in lines[2:] if line.strip()}
        self.assertRegex(rows["A8"], r"^A8\s+PASS\b")
        for pid in self.UNCHECKED:
            with self.subTest(pid=pid):
                self.assertNotRegex(rows[pid], r"^%s\s+PASS\b" % pid)
                self.assertNotIn(name, rows[pid])


if __name__ == "__main__":
    unittest.main()
