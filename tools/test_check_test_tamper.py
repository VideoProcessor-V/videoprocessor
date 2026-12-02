# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
import contextlib
import importlib.util
import io
import json
import os
import subprocess
import tempfile
import unittest

_p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_test_tamper.py")
_s = importlib.util.spec_from_file_location("check_test_tamper", _p)
T = importlib.util.module_from_spec(_s)
_s.loader.exec_module(T)


def F(path, status="M", add=(), rem=()):
    return {"path": path, "status": status, "added": list(add), "removed": list(rem)}


class JudgeTests(unittest.TestCase):
    def test_edited_assertion_flags(self):
        v, _, _ = T.judge([F("src/VP-V/tests/FooTests.cpp", add=["CHECK(2)"], rem=["CHECK(1)"])], "m")
        self.assertEqual(v[0][0], "test")

    def test_add_only_test_passes_with_note(self):
        v, n, _ = T.judge([F("src/VP-V/tests/FooTests.cpp", add=["TEST(x){}"])], "m")
        self.assertEqual(v, [])
        self.assertTrue(n)

    def test_new_test_file_passes(self):
        v, _, _ = T.judge([F("src/VP-V/tests/NewTests.cpp", "A", add=["a"])], "m")
        self.assertEqual(v, [])

    def test_deleted_test_flags(self):
        v, _, _ = T.judge([F("src/VP-V/tests/FooTests.cpp", "D", rem=["a"])], "m")
        self.assertTrue(v)

    def test_checker_needs_waiver(self):
        f = [F("tools/check_foo.py", add=["x"])]
        self.assertTrue(T.judge(f, "m")[0])
        v, _, w = T.judge(f, "m\n\nWAIVER-ABC_1: reason")
        self.assertEqual(v, [])
        self.assertTrue(w)

    def test_baseline_shrink_ok_growth_flags(self):
        self.assertEqual(T.judge([F("tools/x-baseline.json", rem=["1"])], "m")[0], [])
        self.assertTrue(T.judge([F("tools/x-baseline.json", add=["2"], rem=["1"])], "m")[0])

    def test_hook_approvals_and_manifest_are_baselines(self):
        # HOOKGATE-CHECKER-HOLES (4): a new approval row or manifest site admits a Bill-file hook like a budget rise
        for p in ("docs/audit/hook-approvals.json", "docs/audit/hook-sites.json"):
            self.assertEqual(T.classify(p), "baseline", p)
            self.assertTrue(T.judge([F(p, add=['"id": "HA-9"'])], "m")[0], p)
            self.assertEqual(T.judge([F(p, add=['"id": "HA-9"'])], "m\n\nWAIVER-HA9: reason")[0], [], p)
            self.assertEqual(T.judge([F(p, rem=['"id": "HA-1"'])], "m")[0], [], p)
        self.assertEqual(T.classify("docs/audit/hook-notes.json"), "other")

    def test_allowlist_line_in_other_file(self):
        self.assertTrue(T.judge([F("src/a.cpp", add=["// ALLOW_SITES += 1"])], "m")[0])
        self.assertEqual(T.judge([F("src/a.cpp", add=["int x;"])], "m")[0], [])

    def test_product_rows_folder_change_is_a_rule_19_change(self):
        row = '        { kP10GrainSplit, "repair/grain_split", kExpectedGrainSplitUnit, "grain split pass" },'
        moved = '        { kP10GrainSplit, "repair/elsewhere", kExpectedGrainSplitUnit, "grain split pass" },'
        cat = "src/VP-V/core/ProductCatalog.h"
        v, _, _ = T.judge([F(cat, add=[moved], rem=[row])], "m")
        self.assertEqual(v[0][0], "register_owner")
        v, _, _ = T.judge([F(cat, add=[moved])], "m")
        self.assertEqual(v[0][0], "register_owner")
        v, _, w = T.judge([F(cat, add=[moved], rem=[row])], "m" + chr(10) + chr(10) + "WAIVER-X: r")
        self.assertEqual((v, w), ([], True))
        v, _, _ = T.judge([F(cat, add=["inline int Other();"])], "m")
        self.assertEqual(v, [])
        v, _, _ = T.judge([F("src/VP-V/core/Other.h", add=[moved])], "m")
        self.assertEqual(v, [])

    def test_waiver_needs_line_start(self):
        self.assertFalse(T.has_waiver("fix mentions WAIVER-X inline"))
        self.assertTrue(T.has_waiver("a\nWAIVER-X"))

    def test_python_tests_and_selftests_are_guarded(self):
        # Weakening an assertion in tools/**/test_*.py flags without a WAIVER trailer.
        for p in ("tools/test_avx2_boundary.py", "tools/looprig/test_looprig.py", "tools/eval/test_light_eval.py"):
            self.assertEqual(T.classify(p), "test", p)
            weaken = [F(p, add=["self.assertNotEqual(v, 'FAIL')"], rem=["self.assertEqual(v, 'PASS')"])]
            v, _, _ = T.judge(weaken, "weaken")
            self.assertEqual(len(v), 1, p)
            self.assertEqual(v[0][0], "test", p)
            vw, _, w = T.judge(weaken, "weaken\n\nWAIVER-PY-1: ok")
            self.assertEqual((vw, w), ([], True), p)
            # Pure addition passes with a note.
            va, na, _ = T.judge([F(p, add=["self.assertTrue(ok)"])], "add assert")
            self.assertEqual(va, [], p)
            self.assertTrue(na, p)
            # Deleting a python test file flags.
            vd, _, _ = T.judge([F(p, "D", rem=["x"])], "del")
            self.assertEqual(vd[0][0], "test", p)
        # Checker tools with selftests are guarded as checker.
        for p in ("tools/vp_footprint.py", "tools/vpv_tests/pairwise.py"):
            self.assertEqual(T.classify(p), "checker", p)
            self.assertEqual(T.judge([F(p, add=["x=1"])], "m")[0][0][0], "checker", p)
        # Weakening an assert/selftest line in any other tools/**/*.py flags as selftest.
        st = [F("tools/eval/source_id/score_identity.py", add=["pass"], rem=["assert got == want"])]
        vs, _, _ = T.judge(st, "gut selftest")
        self.assertEqual(vs[0][0], "selftest")
        vsw, _, ww = T.judge(st, "gut selftest\n\nWAIVER-PY-2: ok")
        self.assertEqual((vsw, ww), ([], True))
        # Non-assert edits in non-checker tools/**/*.py remain unflagged.
        self.assertEqual(T.judge([F("tools/eval/source_id/score_identity.py", add=["x = 2"], rem=["x = 1"])], "m")[0], [])

    def test_bill_file_modification_flags_even_add_only_and_vpv_file_passes(self):
        # GATE-BILLFILE-CHECK: an unwaived edit to a Bill-owned file (at a591ad3b5 outside src/VP-V/) is flagged
        # as bill_file even when add-only (closing the W1 #16 escape on tools/test_libplacebo_variants.py).
        bill_set = {
            "tools/test_libplacebo_variants.py",
            "src/VideoProcessor-BetaTests/BetaParametersTests.cpp",
            "src/VideoProcessor-Lib/Foo.cpp",
        }
        add_only_bill = [F("tools/test_libplacebo_variants.py", add=["# additive line"])]
        # In-test negative control: without bill_files (old unguarded behaviour), add-only Bill tool test passed silently!
        v_old, notes_old, _ = T.judge(add_only_bill, "unwaived bill edit", bill_files=None)
        self.assertEqual(v_old, [], "Negative control: without bill_files, add-only Bill test passed as test-adding only")
        self.assertTrue(any("test-adding only" in n for n in notes_old))

        # With bill_files active: flagged as bill_file, NEVER exempted by test-adding only!
        v_bill, notes_bill, _ = T.judge(add_only_bill, "unwaived bill edit", bill_files=bill_set)
        self.assertEqual([x[0] for x in v_bill], ["bill_file"])
        self.assertFalse(any("test-adding only" in n for n in notes_bill))

        # Bill BetaTests add-only & Bill src deletion also flag as bill_file.
        v_beta, _, _ = T.judge([F("src/VideoProcessor-BetaTests/BetaParametersTests.cpp", add=["// x"])], "m", bill_files=bill_set)
        self.assertEqual([x[0] for x in v_beta], ["bill_file"])
        v_del, _, _ = T.judge([F("src/VideoProcessor-Lib/Foo.cpp", status="D", rem=["x"])], "m", bill_files=bill_set)
        self.assertEqual([x[0] for x in v_del], ["bill_file"])

        # VP-V files (absent from bill_set) and WAIVER-carrying commits pass cleanly.
        self.assertEqual(T.judge([F("tools/test_vpv_libplacebo_variants.py", add=["# hi"])], "m", bill_files=bill_set)[0], [])
        self.assertEqual(T.judge([F("src/VP-V/tests/NewTests.cpp", add=["// hi"])], "m", bill_files=bill_set)[0], [])
        vw, _, waived = T.judge(add_only_bill, "m\n\nWAIVER-BILLFILE-1: approved", bill_files=bill_set)
        self.assertEqual((vw, waived), ([], True))


class GitTests(unittest.TestCase):
    """Trailer, late-waiver, ledger and Bill-file rules on PRE-REGISTER history: every synthetic commit is made an ancestor
    of LEGACY_BASE (the brief keeps today's rule there, B1). The register rule for later commits is covered by
    test_check_test_tamper_register.py."""

    def _g(self, root, *a):
        subprocess.run(["git", "-C", root, "-c", "user.name=t", "-c", "user.email=t@t"] + list(a),
                       check=True, capture_output=True)

    @contextlib.contextmanager
    def _pre_register(self, root):
        saved = getattr(T, "LEGACY_BASE", None)
        T.LEGACY_BASE = subprocess.run(["git", "-C", root, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        try:
            yield
        finally:
            T.LEGACY_BASE = saved

    def _main(self, argv):
        with self._pre_register(argv[argv.index("--root") + 1]):
            return T.main(argv)

    def test_range_scan(self):
        with tempfile.TemporaryDirectory() as r:
            self._g(r, "init", "-q")
            os.makedirs(os.path.join(r, "tools"))
            p = os.path.join(r, "tools", "check_a.py")
            open(p, "w").write("x=1\n")
            self._g(r, "add", "-A")
            self._g(r, "commit", "-qm", "base")
            base = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            open(p, "w").write("x=2\n")
            self._g(r, "commit", "-qam", "bad")
            open(p, "w").write("x=3\n")
            self._g(r, "commit", "-qam", "ok\n\nWAIVER-T9: why")
            with self._pre_register(r):
                res = T.scan(r, base + "..HEAD")
            self.assertEqual([bool(x["violations"]) for x in res], [True, False])
            self.assertEqual(self._main(["--root", r, "--range", base + "..HEAD", "--strict"]), 1)
            self.assertEqual(self._main(["--root", r, "--range", "nonsense..HEAD", "--strict"]), 2)

    def test_follow_up_waives_an_earlier_commit_without_history_rewrite(self):
        with tempfile.TemporaryDirectory() as r:
            self._g(r, "init", "-q")
            os.makedirs(os.path.join(r, "tools"))
            p = os.path.join(r, "tools", "check_a.py")
            open(p, "w").write("x=1\n")
            self._g(r, "add", "-A")
            self._g(r, "commit", "-qm", "base")
            base = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            open(p, "w").write("x=2\n")
            self._g(r, "commit", "-qam", "bad")
            bad = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            rng = base + "..HEAD"
            self.assertEqual(self._main(["--root", r, "--range", rng, "--strict"]), 1)
            self._g(r, "commit", "--allow-empty", "-qm", "late waiver\n\nWAIVER-T9: why\nWaives: " + bad[:9])
            self.assertEqual(self._main(["--root", r, "--range", rng, "--strict"]), 0)
            # a Waives: line without a WAIVER trailer, or naming another commit, waives nothing
            self._g(r, "commit", "--allow-empty", "-qm", "noise\n\nWaives: " + bad[:9])
            self.assertEqual(self._main(["--root", r, "--range", rng, "--strict"]), 0)
            self.assertEqual(T.late_waivers(["x\nWaives: abcdef1"]), set())

    def _bad_repo(self, r):
        self._g(r, "init", "-q")
        os.makedirs(os.path.join(r, "tools"))
        p = os.path.join(r, "tools", "check_a.py")
        open(p, "w").write("x=1\n")
        self._g(r, "add", "-A")
        self._g(r, "commit", "-qm", "base")
        base = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        open(p, "w").write("x=2\n")
        self._g(r, "commit", "-qam", "bad one")
        bad = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        return base + "..HEAD", bad

    def _write_ledger(self, r, entries, commit=True):
        """Write the ledger; commit it (with a trailer, so the ledger commit itself is not flagged) unless commit=False."""
        os.makedirs(os.path.join(r, "docs", "audit"), exist_ok=True)
        with open(os.path.join(r, "docs", "audit", "waiver-ledger.json"), "w") as fh:
            json.dump({"entries": entries}, fh)
        if commit:
            self._g(r, "add", "-A")
            self._g(r, "commit", "-qm", "ledger\n\nWAIVER-T-LEDGER: test ledger commit")

    def _grant(self, gate, rel, sha, verdict="GRANT"):
        os.makedirs(os.path.dirname(os.path.join(gate, rel)), exist_ok=True)
        with open(os.path.join(gate, rel), "w") as fh:
            fh.write("sha: %s verdict: %s\n" % (sha, verdict))

    def _run(self, argv):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = self._main(argv)
        return rc, buf.getvalue()

    def test_ledger_waives_only_with_an_existing_gate_record(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            self.assertEqual(self._run(argv)[0], 1)  # no ledger at all
            entry = {"sha": bad, "waiver_id": "WAIVER-T-LEDGER", "gate_record": "lead1/gate.md"}
            self._write_ledger(r, [entry])
            rc, out = self._run(argv)
            self.assertEqual(rc, 1)  # listed, gate record file absent: still flagged
            self.assertIn("MISSING gate record", out)
            self.assertIn("ledger-waived 0", out)
            self._grant(gate, "lead1/gate.md", bad, "GRANT-WITH-CONDITIONS")
            rc, out = self._run(argv)
            self.assertEqual(rc, 0)
            self.assertIn("ledger-waived 1", out)
            self.assertIn("trailer 1, ledger 1)", out)  # the ledger commit itself carries a trailer (B1 audit L-2 split)
            self.assertEqual(self._run(["--root", r, "--range", rng, "--gate-root", gate, "--json"])[0], 0)

    def test_ledger_entry_without_gate_record_or_for_another_sha_waives_nothing(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            self._grant(gate, "g.md", bad)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": None}])
            self.assertEqual(self._run(argv)[0], 1)
            self._write_ledger(r, [{"sha": "0" * 40, "waiver_id": "W", "gate_record": "g.md"}])
            self.assertEqual(self._run(argv)[0], 1)

    def test_m1_ledger_is_read_from_the_tip_commit_not_the_working_tree(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            self._grant(gate, "g.md", bad)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            # an uncommitted ledger (never passed the baseline guard) waives nothing
            self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": "g.md"}], commit=False)
            rc, out = self._run(argv)
            self.assertEqual(rc, 1)
            self.assertIn("ledger-waived 0", out)
            # --ledger FILE is refused under --strict (rc 2) and flagged as not committed otherwise
            led = os.path.join(r, "docs", "audit", "waiver-ledger.json")
            self.assertEqual(self._run(argv + ["--ledger", led])[0], 2)
            rc, out = self._run(["--root", r, "--range", rng, "--gate-root", gate, "--ledger", led])
            self.assertIn("NOT the committed ledger", out)

    def test_m2_sha_must_be_forty_lowercase_hex_and_unique(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            self._grant(gate, "g.md", bad)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            for sha in (bad[:7], bad[:12], bad.upper(), 1234567, None, ""):
                self._write_ledger(r, [{"sha": sha, "waiver_id": "W", "gate_record": "g.md"}])
                self.assertEqual(self._run(argv)[0], 2, repr(sha))  # a prefix no longer waives; the entry is an error
            good = {"sha": bad, "waiver_id": "W", "gate_record": "g.md"}
            self._write_ledger(r, [good, dict(good)])
            self.assertEqual(self._run(argv)[0], 2)  # duplicate
            self._write_ledger(r, ["not an object"])
            self.assertEqual(self._run(argv)[0], 2)
            self._write_ledger(r, [good])
            self.assertEqual(self._run(argv)[0], 0)

    def test_m3_gate_record_must_stay_inside_the_gate_root(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as base:
            rng, bad = self._bad_repo(r)
            gate = os.path.join(base, "gate")
            os.makedirs(gate)
            self._grant(base, "outside.md", bad)  # a valid verdict file, one level above the gate root
            self._grant(gate, "sub/in.md", bad)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            outside = os.path.join(base, "outside.md")
            for rec in ("../outside.md", "sub/../../outside.md", outside, outside.replace(os.sep, "/"), "/outside.md"):
                self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": rec}])
                rc, out = self._run(argv)
                self.assertEqual(rc, 1, rec)
                self.assertIn("escapes the gate root", out)
            self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": "sub/in.md"}])
            self.assertEqual(self._run(argv)[0], 0)

    def test_m4_empty_gate_file_waives_nothing(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": "g.md"}])
            for body in ("", "  \n\t\n"):
                open(os.path.join(gate, "g.md"), "w").write(body)
                rc, out = self._run(argv)
                self.assertEqual(rc, 1)
                self.assertIn("gate file is empty", out)

    def test_m5_gate_file_must_hold_a_grant_verdict_line_naming_the_sha(self):
        with tempfile.TemporaryDirectory() as r, tempfile.TemporaryDirectory() as gate:
            rng, bad = self._bad_repo(r)
            argv = ["--root", r, "--range", rng, "--strict", "--gate-root", gate]
            self._write_ledger(r, [{"sha": bad, "waiver_id": "W", "gate_record": "g.md"}])
            g = os.path.join(gate, "g.md")
            cases = [
                ("some text\nGRANT\n", 1),  # exists, non-empty, but does not name the sha
                ("sha: %s verdict: REFUSE\n" % bad, 1),  # names it, wrong verdict
                ("%s notes only\nGRANT elsewhere\n" % bad, 1),  # sha and GRANT on different lines
                ("sha: %s verdict: GRANT-WITH-CONDITIONS REFUSE\n" % bad, 1),
                ("sha: %s verdict: NOGRANT\n" % bad, 1),  # word boundary
                ("sha: %s verdict: GRANT\n" % bad[:8], 1),  # fewer than 9 characters
                # N1: a Totals-style line that mixes GRANT with a negative word must not waive (case-insensitive)
                ("Totals: GRANT 11 (a, b), DENY 1 (%s, unchanged)\n" % bad[:9], 1),
                ("sha: %s verdict: GRANT but denied later\n" % bad, 1),
                ("%s grant, Refused\n" % bad, 1),
                ("%s GRANT, not granted\n" % bad, 1),
                ("%s GRANT no-grant\n" % bad, 1),
                ("%s GRANT No Grant\n" % bad, 1),
                ("%s GRANT on hold\n" % bad, 1),
                ("%s GRANT, Pending\n" % bad, 1),
                ("%s GRANT withdrawn\n" % bad, 1),
                ("| %s | row | GRANT |\n" % bad[:9], 0),  # 9 characters is enough
                ("sha: %s verdict: GRANT-WITH-CONDITIONS\n" % bad, 0),
            ]
            for body, rc_want in cases:
                open(g, "w").write(body)
                rc, out = self._run(argv)
                self.assertEqual(rc, rc_want, body)
                if rc_want:
                    self.assertIn("MISSING gate record", out)

    def test_trailer_waiver_is_counted_apart_from_ledger_waiver(self):
        with tempfile.TemporaryDirectory() as r:
            rng, _ = self._bad_repo(r)
            p = os.path.join(r, "tools", "check_a.py")
            open(p, "w").write("x=3\n")
            self._g(r, "commit", "-qam", "ok\n\nWAIVER-T9: why")
            rc, out = self._run(["--root", r, "--range", rng, "--strict"])
            self.assertEqual(rc, 1)
            self.assertIn("1 waived (register 0, legacy 0, late 0, trailer 1, ledger 0), ledger-waived 0", out)

    def test_unreadable_ledger_is_an_error_and_the_ledger_file_is_guarded(self):
        with tempfile.TemporaryDirectory() as r:
            rng, _ = self._bad_repo(r)
            os.makedirs(os.path.join(r, "docs", "audit"))
            open(os.path.join(r, "docs", "audit", "waiver-ledger.json"), "w").write("{not json")
            self._g(r, "add", "-A")
            self._g(r, "commit", "-qm", "bad ledger\n\nWAIVER-T-L: x")
            self.assertEqual(self._run(["--root", r, "--range", rng, "--strict"])[0], 2)
        v, _, _ = T.judge([F("docs/audit/waiver-ledger.json", add=["x"])], "m")
        self.assertEqual(v[0][0], "baseline")
        v, _, _ = T.judge([F("tools/test_check_test_tamper.py", add=["x"])], "m")
        self.assertEqual(v[0][0], "checker")

    def test_selftest(self):
        self.assertEqual(T.main(["--selftest"]), 0)

    def test_bill_ref_flags_unwaived_bill_tool_edit_lists_inventory_and_waiver_passes(self):
        with tempfile.TemporaryDirectory() as r:
            self._g(r, "init", "-q")
            os.makedirs(os.path.join(r, "tools"))
            os.makedirs(os.path.join(r, "src", "VP-V", "tests"))
            bill_tool = os.path.join(r, "tools", "test_libplacebo_variants.py")
            vpv_test = os.path.join(r, "src", "VP-V", "tests", "VpvTests.cpp")
            open(bill_tool, "w").write("x = 1\n")
            open(vpv_test, "w").write("// base\n")
            self._g(r, "add", "-A")
            self._g(r, "commit", "-qm", "bill baseline")
            bill_ref = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()

            # 1. Additive VP-V test edit: NOT in bill_tree (src/VP-V/ excluded) -> passes with 0 bill-files.
            open(vpv_test, "a").write("// extra test\n")
            self._g(r, "commit", "-qam", "add vpv test")
            rc0, out0 = self._run(["--root", r, "--range", bill_ref + "..HEAD", "--strict", "--bill-ref", bill_ref])
            self.assertEqual(rc0, 0, out0)
            self.assertIn("bill-files in range: 0", out0)

            # 2. Unwaived add-only edit to Bill's tools/test_libplacebo_variants.py -> flagged as bill_file + listed in inventory.
            open(bill_tool, "a").write("# additive edit on Bill file\n")
            self._g(r, "commit", "-qam", "touch bill test tool")
            bad_sha = subprocess.run(["git", "-C", r, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            rc1, out1 = self._run(["--root", r, "--range", bill_ref + "..HEAD", "--strict", "--bill-ref", bill_ref])
            self.assertEqual(rc1, 1, out1)
            self.assertIn("[bill_file] tools/test_libplacebo_variants.py", out1)
            self.assertIn("bill-files in range: 1", out1)
            self.assertIn("bill-file %s M tools/test_libplacebo_variants.py" % bad_sha[:9], out1)

            # 3. Late WAIVER trailer waives the strict failure while preserving the bill-files inventory listing.
            self._g(r, "commit", "--allow-empty", "-qm", "waive bill edit\n\nWAIVER-BILLFILE-TEST: approved\nWaives: " + bad_sha[:9])
            rc2, out2 = self._run(["--root", r, "--range", bill_ref + "..HEAD", "--strict", "--bill-ref", bill_ref])
            self.assertEqual(rc2, 0, out2)
            self.assertIn("bill-files in range: 1", out2)


class TestGateBypassHardening(unittest.TestCase):
    def _f(self, path, status="M", added=(), removed=()):
        return {"path": path, "status": status, "added": list(added), "removed": list(removed)}

    def test_categories_manifest_any_edit_flagged(self):
        # Adding an exclusion entry, editing, or deleting a GpuWarp entry must ALL require a waiver.
        for added, removed in (
            (['{"kind": "class", "value": "FooTests", "category": "UpstreamStale"}'], []),
            (['"category": "GpuHardware"'], ['"category": "Cpu"']),
            ([], ['{"kind": "class", "value": "WarpTests", "category": "GpuWarp"}']),
        ):
            viol, _notes, waived = T.judge(
                [self._f("tools/test-categories.json", added=added, removed=removed)], "no waiver"
            )
            self.assertEqual([v[0] for v in viol], ["checker"])
            self.assertFalse(waived)

    def test_runner_and_filter_scripts_flagged_as_checker(self):
        for rel in (
            "tools/run_chain_gate.ps1",
            "tools/run_ldet_replay.ps1",
            "tools/categories_lib.py",
            "tools/gen_test_filters.py",
            "tools/run_py_suites.py",
            "tools/producer_chain.py",
            "tools/gen_vpv_tiers.py",
            "tools/vpv_tests/slot_matrix.py",
        ):
            viol, _notes, _w = T.judge([self._f(rel, added=["# tweak"])], "no waiver")
            self.assertEqual([v[0] for v in viol], ["checker"], rel)
            viol_w, _n, waived = T.judge(
                [self._f(rel, added=["# tweak"])], "tweak\n\nWAIVER-TEST-1: gated\n"
            )
            self.assertEqual(viol_w, [])
            self.assertTrue(waived)

    def test_pairwise_matrix_deletion_or_edit_flagged_add_only_noted(self):
        del_viol, _n, _w = T.judge(
            [self._f("tests/vpv/pairwise.txt", removed=["row-42 ..."])], "drop failing row"
        )
        self.assertEqual([v[0] for v in del_viol], ["test"])

        edit_viol, _n, _w = T.judge(
            [self._f("tests/vpv/pairwise.txt", added=["row-42 easy"], removed=["row-42 hard"])], "soften row"
        )
        self.assertEqual([v[0] for v in edit_viol], ["test"])

        add_viol, notes, _w = T.judge(
            [self._f("tests/vpv/pairwise.txt", added=["row-999 new"])], "add new combo"
        )
        self.assertEqual(add_viol, [])
        self.assertTrue(any("test-adding only" in n for n in notes))

    def test_ordinary_prod_header_stays_other_negative_control(self):
        self.assertEqual(T.classify("src/VP-V/core/X.h"), "other")
        self.assertEqual(
            T.judge([self._f("src/VP-V/core/X.h", added=["int a;"], removed=["int b;"])], "ordinary prod edit"),
            ([], [], False),
        )

    def test_ps1_test_suites_flag_deletion_and_weakening_while_allowing_additive_tests(self):
        # 07-NEW-01: PowerShell test suites under tools/ and pattern_lib/ must classify as "test",
        # flagging deletion or edited/removed assertions while allowing pure test additions.
        ps1_tests = (
            "tools/test_build_identity.ps1",
            "tools/test_installer_identity.ps1",
            "tools/test_face_model_packaging.ps1",
            "tools/test_runtime_packaging_onnx.ps1",
            "tools/soak/test_run_soak.ps1",
            "src/VP-V/modules/output/calibration_lut/pattern_lib/run_pattern_lib_tests.ps1",
        )
        for rel in ps1_tests:
            with self.subTest(path=rel):
                self.assertEqual(T.classify(rel), "test", rel)
                v_del, _n, w_del = T.judge([self._f(rel, status="D", removed=["throw 'bad'"])], "delete suite")
                self.assertEqual([v[0] for v in v_del], ["test"])
                self.assertFalse(w_del)
                v_weak, _n, _w = T.judge(
                    [self._f(rel, added=["# skipped check"], removed=["if ($hash -ne $want) { throw 'mismatch' }"])],
                    "weaken hash check",
                )
                self.assertEqual([v[0] for v in v_weak], ["test"])
                v_add, notes_add, _w = T.judge([self._f(rel, added=["Check 'new case' { }"])], "add test")
                self.assertEqual(v_add, [])
                self.assertTrue(any("test-adding only" in n for n in notes_add))

    def test_ps1_packaging_and_filter_scripts_flagged_as_checker(self):
        # 07-NEW-01: packaging helper scripts and tools/test_filters.ps1 must classify as "checker".
        for rel in (
            "tools/face_model_packaging.ps1",
            "tools/onnx_runtime_packaging.ps1",
            "tools/runtime_packaging.ps1",
            "tools/test_filters.ps1",
        ):
            with self.subTest(path=rel):
                self.assertEqual(T.classify(rel), "checker", rel)
                viol, _n, waived = T.judge([self._f(rel, added=["# weaken packaging gate"])], "no waiver")
                self.assertEqual([v[0] for v in viol], ["checker"])
                self.assertFalse(waived)
                viol_w, _n, waived_w = T.judge(
                    [self._f(rel, added=["# gated tweak"])], "tweak\n\nWAIVER-PKG-1: approved\n"
                )
                self.assertEqual(viol_w, [])
                self.assertTrue(waived_w)

    def test_ps1_helper_selftest_removal_flagged_without_waiver(self):
        # Removing a throw / Assert- check in a non-test tools/*.ps1 helper is caught as "selftest".
        rel = "tools/verify_config_event_log.ps1"
        self.assertEqual(T.classify(rel), "other")
        v_rem, _n, _w = T.judge([self._f(rel, removed=["if (-not $ok) { throw 'bad log' }"])], "drop check")
        self.assertEqual([v[0] for v in v_rem], ["selftest"])
        # Negative control: comment-only edit in the same script is not flagged.
        v_ok, _n, _w = T.judge([self._f(rel, added=["# note"], removed=["# old note"])], "doc tweak")
        self.assertEqual(v_ok, [])

    def test_packaging_overlay_manifest_flags_edit_and_deletion_without_shrink_exemption(self):
        # 07-NEW-01: weakening onnxruntime_minimum_version or deleting a SHA-256 entry in
        # packaging/vpv-release-overlay.json must ALWAYS require a waiver (never a "baseline shrink").
        rel = "packaging/vpv-release-overlay.json"
        self.assertEqual(T.classify(rel), "baseline")
        v_edit, _n, _w = T.judge(
            [self._f(rel, added=['"onnxruntime_minimum_version": "0.0.1"'], removed=['"onnxruntime_minimum_version": "1.20.0"'])],
            "lower min version",
        )
        self.assertEqual([v[0] for v in v_edit], ["baseline"])
        v_del_hash, _n, _w = T.judge(
            [self._f(rel, removed=['"sha256": "EBAFCE4E3C118D6554634BE5C27AB333B4C047A9A8C3FAF1D7CF93101C22F0F0"'])],
            "drop sha256 pin",
        )
        self.assertEqual([v[0] for v in v_del_hash], ["baseline"], "deleting a packaging digest must NOT pass as baseline shrink")
        v_waived, _n, waived = T.judge(
            [self._f(rel, removed=['"sha256": "EBAF..."'])], "approved bump\n\nWAIVER-PKG-2: approved\n"
        )
        self.assertEqual(v_waived, [])
        self.assertTrue(waived)


if __name__ == "__main__":
    unittest.main()
