# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""B1 waiver register tests for tools/check_test_tamper.py (TEAM-RULES "Waivers", owner 11-29).

Derived bar: the rule itself. A trailer waives only through a register entry read from the range tip plus a grant file
waiver-grants/<ID>.md that holds "GRANT <ID>" and "Grantor: <grantor>". A legacy W2-W6 id waives only the shas it lists, and
pre-register history (ancestors of LEGACY_BASE) keeps the old trailer rule. Every expected rc below follows from that rule,
not from a measured run. The red cases (unregistered, no grant file, grant naming another id, legacy reuse, working-tree
register, side-branch trailer) are rc 0 at 57f9a545a, where a trailer alone waives, and rc 1 here.
"""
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

_p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_test_tamper.py")
_s = importlib.util.spec_from_file_location("check_test_tamper", _p)
T = importlib.util.module_from_spec(_s)
_s.loader.exec_module(T)
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REAL_BASE = getattr(T, "LEGACY_BASE", "fc757b1bc985d8ddde84a31b970ef41c60dff705")
REAL_TIP = getattr(T, "LEGACY_TIP", "57f9a545acec61dc501b1b905d4780afa2b43b1b")
REG = "docs/audit/waiver-register.json"
AUTO = object()


def U(n):
    """One whole new C++ test unit on one line (P-TOOLS T-2: a fixture's side/main edit adds complete TEST_METHOD units,
    which the add-only rule passes, so the merge tests judge only the MERGE's own change)."""
    return "TEST_METHOD(Check%s) { Assert::IsTrue(true, L\"%s\"); }" % (n, n)


def committed_register():
    """The register as committed at HEAD of this repository (the checker reads the tip commit, never the working tree)."""
    text = subprocess.run(["git", "-C", REPO, "show", "HEAD:" + REG], capture_output=True, text=True, encoding="utf-8",
                          check=True).stdout
    return T.parse_register(text)


def _rmtree(d):
    def fix(func, path, _):
        os.chmod(path, stat.S_IWRITE)
        func(path)
    if "onexc" in shutil.rmtree.__code__.co_varnames:
        shutil.rmtree(d, onexc=fix)
    else:
        shutil.rmtree(d, onerror=fix)


class RegisterRepo(unittest.TestCase):
    """A synthetic repository: c0 (root) - B (the synthetic LEGACY_BASE) - L1 (W2-W6 legacy commit, trailer WAIVER-OLD) -
    P (the synthetic LEGACY_TIP); later commits are "after the landing" of the register."""

    def setUp(self):
        self._saved = (getattr(T, "LEGACY_BASE", None), getattr(T, "LEGACY_TIP", None))
        self.r = tempfile.mkdtemp()
        self.gate = tempfile.mkdtemp()
        self.grants = {}
        self._g("init", "-q")
        os.makedirs(os.path.join(self.r, "tools"))
        os.makedirs(os.path.join(self.r, "docs", "audit"))
        self._write("tools/check_a.py", "x=0\n")
        self.c0 = self._commit("root")
        self._write("tools/check_a.py", "x=1\n")
        self.base = self._commit("base (pre-register)\n\nWAIVER-PRE: old rule")
        self._write("tools/check_a.py", "x=2\n")
        self.l1 = self._commit("legacy W2-W6 edit\n\nWAIVER-OLD: legacy trailer")
        self.tip = self._commit("seal", allow_empty=True)
        T.LEGACY_BASE, T.LEGACY_TIP = self.base, self.tip
        self.entries = [self._legacy("WAIVER-OLD", [self.l1]), self._granted("WAIVER-T-REG")]
        self._grant("WAIVER-T-REG")
        self._write_register()
        self.land = self._commit("land register\n\nWAIVER-T-REG: test register commit")

    def tearDown(self):
        T.LEGACY_BASE, T.LEGACY_TIP = self._saved
        for d in (self.r, self.gate):
            _rmtree(d)

    # helpers
    def _g(self, *a):
        return subprocess.run(["git", "-C", self.r, "-c", "user.name=t", "-c", "user.email=t@t"] + list(a),
                              check=True, capture_output=True, text=True).stdout

    def _write(self, rel, text):
        with open(os.path.join(self.r, rel), "w", newline="\n") as fh:
            fh.write(text)

    def _commit(self, msg, allow_empty=False):
        self._g("add", "-A")
        self._g("commit", "-qm", msg, *(["--allow-empty"] if allow_empty else []))
        return self._g("rev-parse", "HEAD").strip()

    def _legacy(self, wid, shas, status="legacy - triaged (MECHANICAL)"):
        return {"id": wid, "grantor": None, "date": "2026-11-20", "reason": "pre-register W2-W6", "finding": "triage",
                "grant_record": None, "status": status, "commits": {s: status for s in shas}}

    def _granted(self, wid, grantor="coordinator"):
        return {"id": wid, "grantor": grantor, "date": "2026-11-29", "reason": "test", "finding": "test",
                "grant_record": "waiver-grants/%s.md" % wid, "status": "granted"}

    def _grant(self, wid, body=None, commits=AUTO):
        """Record a grant file; _run writes it. commits: AUTO = a "Commits:" line listing every commit whose trailer names
        wid at run time (the coordinator lists the commits it reviewed), a list of shas, or None for no Commits line."""
        self.grants[wid] = (body if body is not None else "GRANT %s\nGrantor: coordinator (test), 2026-11-29\nBasis: test\n" % wid,
                            commits)
        self._write_grants()

    def _trailer_commits(self, wid):
        raw = self._g("log", "--all", "--format=%H%x1f%B%x1e")
        out = []
        for chunk in raw.split("\x1e"):
            chunk = chunk.strip("\n")
            if chunk:
                sha, body = chunk.split("\x1f", 1)
                if re.search(r"^" + re.escape(wid) + r"(\s*:.*)?\s*$", body, re.M):
                    out.append(sha)
        return out

    def _write_grants(self):
        os.makedirs(os.path.join(self.gate, "waiver-grants"), exist_ok=True)
        for wid, (body, commits) in self.grants.items():
            if commits is AUTO:
                commits = self._trailer_commits(wid)
            text = body if commits is None else body + "Commits: %s\n" % ", ".join(commits)
            with open(os.path.join(self.gate, "waiver-grants", wid + ".md"), "w") as fh:
                fh.write(text)

    def _write_register(self):
        with open(os.path.join(self.r, REG), "w", newline="\n") as fh:
            json.dump({"legacy_range": {"base": self.base, "tip": self.tip}, "entries": self.entries}, fh, indent=1)

    def _register_commit(self, *extra):
        self.entries += list(extra)
        self._write_register()
        return self._commit("register entries\n\nWAIVER-T-REG: test register commit")

    def _edit(self, msg, value):
        self._write("tools/check_a.py", "x=%s\n" % value)
        return self._commit(msg)

    def _run(self, rng=None, strict=True, gate=None):
        self._write_grants()
        argv = ["--root", self.r, "--range", rng or (self.land + "..HEAD"), "--gate-root", gate or self.gate] + (["--strict"] if strict else [])
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = T.main(argv)
        return rc, buf.getvalue()


class RedAtBaseTests(RegisterRepo):
    """Each case is waived by its trailer alone at 57f9a545a (rc 0) and must stay flagged now (rc 1)."""

    def test_unregistered_trailer_after_landing_is_flagged(self):
        self._edit("checker edit\n\nWAIVER-NEW: self-issued", 3)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("UNREGISTERED", out)
        self.assertIn("WAIVER-NEW has no register entry", out)
        self.assertIn("unregistered 1", out)

    def test_registered_entry_without_grant_file_is_flagged(self):
        self._register_commit(self._granted("WAIVER-NOFILE"))
        self._edit("checker edit\n\nWAIVER-NOFILE: entry only", 3)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("gate file not found", out)

    def test_grant_file_that_does_not_name_the_id_is_flagged(self):
        self._register_commit(self._granted("WAIVER-X"))
        for body in ("GRANT WAIVER-OTHER\nGrantor: coordinator\n",   # another id
                     "GRANT WAIVER-X-2\nGrantor: coordinator\n",     # a longer id is not this id
                     "WAIVER-X looks fine\nGrantor: coordinator\n",  # no GRANT verdict
                     "GRANT WAIVER-X\n",                             # no Grantor line
                     "GRANT WAIVER-X\nGrantor: owner\n",             # entry says coordinator
                     "GRANT WAIVER-X\nGrantor: coordinator\nREVOKED 2026-11-29 by the coordinator\n",
                     "GRANT WAIVER-X pending\nGrantor: coordinator\n"):
            self._grant("WAIVER-X", body)
            if not self._g("log", "-1", "--format=%s").startswith("checker edit X"):
                self._edit("checker edit X\n\nWAIVER-X: needs a grant", 3)
            rc, out = self._run()
            self.assertEqual(rc, 1, body)
            self.assertIn("UNREGISTERED", out, body)

    def test_legacy_id_reused_after_landing_is_flagged(self):
        self._edit("reuses an old id\n\nWAIVER-OLD: copied from W2-W6", 3)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("legacy W2-W6 id reused outside its listed commits", out)

    def test_register_edit_in_the_working_tree_only_waives_nothing(self):
        self._edit("checker edit\n\nWAIVER-WT: granted only in the working tree", 3)
        self._grant("WAIVER-WT")
        self.entries.append(self._granted("WAIVER-WT"))
        self._write_register()  # never committed
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("WAIVER-WT has no register entry", out)

    def test_side_branch_commit_not_under_the_legacy_base_needs_a_grant(self):
        # A TD-style lane that forked before LEGACY_BASE: its commits are not ancestors of LEGACY_BASE, so the old rule
        # does not apply to them; a trailer alone is flagged, and a granted entry + grant file waives.
        self._g("checkout", "-q", "-b", "td", self.c0)
        self._write("tools/check_td.py", "x=td\n")
        side = self._commit("td lane edit\n\nWAIVER-TD-LANE: trailer only")
        self._g("checkout", "-q", "-")
        self._g("merge", "-q", "--no-ff", "-m", "merge td", "td")
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("WAIVER-TD-LANE has no register entry", out)
        self._register_commit(self._granted("WAIVER-TD-LANE"))
        self._grant("WAIVER-TD-LANE")
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("register-waived 2", out)  # the td commit and the register commit
        self.assertIn("unregistered 0", out)
        self.assertNotIn(side, self._g("rev-list", self.base))

    def test_late_waiver_counts_only_from_a_resolving_commit(self):
        bad = self._edit("unwaived checker edit", 3)
        late = self._commit("late\n\nWAIVER-LATE-X: not registered\nWaives: " + bad[:9], allow_empty=True)
        self.assertEqual(self._run()[0], 1)
        self._register_commit(self._granted("WAIVER-LATE-X"))
        self._grant("WAIVER-LATE-X", commits=[late, bad])  # the grant names the waiving AND the waived commit
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("late 1", out)


class AuditRound1Tests(RegisterRepo):
    """B1 audit round 1 (11-29): grants are bound to the commits they name; revocations and refusals fail closed; the
    gate root lies outside the repository; legacy shas lie inside W2-W6; duplicate JSON keys are refused."""

    def test_granted_id_copied_onto_an_unlisted_commit_is_flagged(self):
        self._register_commit(self._granted("WAIVER-G"))
        first = self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        self._grant("WAIVER-G", commits=[first])
        self.assertEqual(self._run()[0], 0)
        self._edit("unrelated change\n\nWAIVER-G: copied", 4)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("Commits: line does not list", out)

    def test_waives_line_pointing_at_an_unlisted_commit_is_flagged(self):
        self._register_commit(self._granted("WAIVER-G"))
        bad = self._edit("unwaived checker edit", 3)
        late = self._commit("late\n\nWAIVER-G: reviewed\nWaives: " + bad[:9], allow_empty=True)
        self._grant("WAIVER-G", commits=[late])  # the waiving commit is granted, the waived one is not named
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("waiving commit's grant Commits: line does not", out)
        self._grant("WAIVER-G", commits=[late, bad])
        self.assertEqual(self._run()[0], 0)

    def test_commits_line_forms(self):
        self._register_commit(self._granted("WAIVER-G"))
        sha = self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        for commits, want in (([sha[:9]], 0), ([sha], 0), ([sha[:8]], 1), (["0123456789"], 1), (None, 1),
                              (["%s, %s" % (sha[:12], self.land)], 0), (["zzzzzzzzz"], 1)):
            self._grant("WAIVER-G", commits=commits)
            rc, out = self._run()
            self.assertEqual(rc, want, (commits, out))

    def test_revocation_and_refusal_lines_fail_closed(self):
        self._register_commit(self._granted("WAIVER-G"))
        self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        base = "GRANT WAIVER-G\nGrantor: coordinator\n"
        for line in ("Revoked WAIVER-G", "  REVOKED by the coordinator", "**REVOKED**", "- REVOKED WAIVER-G", "# REVOKED",
                     "Status: REVOKED", "**Status:** revoked 11-29", "> REVOKED", "REJECTED", "NOT GRANTED", "Denied WAIVER-G",
                     # B1 audit r2 MUST-2 / S-1: a verdict line revokes this grant whatever ids it names, after any label
                     "REVOKED WAIVER-OTHER", "Note: REVOKED elsewhere"):
            self._grant("WAIVER-G", base + line + "\n")
            rc, out = self._run()
            self.assertEqual(rc, 1, line)
        for line in ("Basis: The revoked M1M2 grant has no entry.", "Note: an earlier REVOKED entry was replaced"):
            self._grant("WAIVER-G", base + line + "\n")
            self.assertEqual(self._run()[0], 0, line)

    def test_refusal_wording_on_the_grant_line_is_not_a_grant(self):
        self._register_commit(self._granted("WAIVER-G"))
        self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        for first in ("REJECTED: GRANT WAIVER-G", "Don't GRANT WAIVER-G", "Never GRANT WAIVER-G", "GRANT WAIVER-G? Declined.",
                      "Requested: GRANT WAIVER-G"):
            self._grant("WAIVER-G", first + "\nGrantor: coordinator\n")
            self.assertEqual(self._run()[0], 1, first)
        for grantor in ("Grantor: coder\nGrantor: coordinator", "Grantor: coordinator to decide; draft by coder"):
            self._grant("WAIVER-G", "GRANT WAIVER-G\n" + grantor + "\n")
            self.assertEqual(self._run()[0], 1, grantor)

    def test_gate_root_inside_the_repository_is_an_error(self):
        self._register_commit(self._granted("WAIVER-G"))
        self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        inside = os.path.join(self.r, "gate")
        os.makedirs(os.path.join(inside, "waiver-grants"))
        with open(os.path.join(inside, "waiver-grants", "WAIVER-G.md"), "w") as fh:
            fh.write("GRANT WAIVER-G\nGrantor: coordinator\nCommits: %s\n" % self._g("rev-parse", "HEAD").strip())
        rc, out = self._run(gate=inside)
        self.assertEqual(rc, 2, out)
        self.assertIn("inside the repository", out)
        self.assertEqual(self._run(gate=self.r)[0], 2)

    def test_legacy_sha_outside_w2_w6_is_an_error(self):
        late = self._edit("post-landing change\n\nWAIVER-OLD: smuggled", 3)
        self.entries[0]["commits"][late] = "legacy - triaged (MECHANICAL)"
        self._register_commit()
        rc, out = self._run()
        self.assertEqual(rc, 2, out)
        self.assertIn("outside", out)

    def test_duplicate_json_keys_are_an_error(self):
        with open(os.path.join(self.r, REG), "w", newline="\n") as fh:
            fh.write('{"legacy_range": {"base": "%s", "tip": "%s"}, "entries": [{"id": "WAIVER-T-REG", "grantor": "coordinator",'
                     ' "date": "2026-11-29", "reason": "r", "finding": "f", "grant_record": "waiver-grants/WAIVER-T-REG.md",'
                     ' "status": "requested", "status": "granted"}]}' % (self.base, self.tip))
        self._commit("dup keys\n\nWAIVER-T-REG: x")
        self.assertEqual(self._run()[0], 2)


class PassingTests(RegisterRepo):
    def test_valid_grant_waives(self):
        self._register_commit(self._granted("WAIVER-OK"))
        self._grant("WAIVER-OK")
        self._edit("checker edit\n\nWAIVER-OK: granted", 3)
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("register-waived 2", out)  # the register commit and the edit
        self.assertIn("unregistered 0", out)

    def test_owner_grant_and_grant_with_conditions_waive(self):
        self._register_commit(self._granted("WAIVER-OWN", grantor="owner"))
        self._grant("WAIVER-OWN", "GRANT-WITH-CONDITIONS WAIVER-OWN\nGrantor: owner, 2026-11-29\n")  # + Commits (AUTO)
        self._edit("checker edit\n\nWAIVER-OWN: owner granted", 3)
        self.assertEqual(self._run()[0], 0)

    def test_legacy_commits_inside_w2_w6_pass_and_pre_register_keeps_the_trailer_rule(self):
        rc, out = self._run(rng=self.c0 + "..HEAD")
        self.assertEqual(rc, 0, out)
        self.assertIn("legacy 1", out)
        self.assertIn("pre-register trailer 1", out)

    def test_malformed_register_is_an_error(self):
        self.entries.append(dict(self._granted("WAIVER-T-REG")))  # duplicate id
        self._write_register()
        self._commit("dup\n\nWAIVER-T-REG: x")
        self.assertEqual(self._run()[0], 2)


class AuditRound2Tests(RegisterRepo):
    """B1 audit round 2 (11-29). Derived bars: each expected rc follows from the rule in the B1b brief, not from a run.
    MUST-2: any revocation line revokes this file's grant, whatever ids it names. q5: the register at the tip and the
    grant folder must agree. L-2: the first summary line splits waivers by kind. L-5: after the landing, a ledger waiver
    needs the register too. L-6a: a merge is judged by its own change (remerge diff)."""

    TEST = "src/VP-V/tests/FooTests.cpp"

    def test_revocation_naming_a_successor_id_revokes(self):
        self._register_commit(self._granted("WAIVER-G"))
        self._edit("granted change\n\nWAIVER-G: reviewed", 3)
        base = "GRANT WAIVER-G\nGrantor: coordinator\n"
        self._grant("WAIVER-G", base)
        self.assertEqual(self._run()[0], 0)
        for line in ("REVOKED: superseded by WAIVER-G-V2", "REVOKED (see WAIVER-B1-AUDIT1)", "Revoked - replaced by WAIVER-G2 11-30",
                     "[REVOKED]", "| WAIVER-G | REVOKED |", "Update 11-30: REVOKED", "Status = revoked",
                     "SUPERSEDED by WAIVER-G2", "Rescinded", "CANCELLED", "VOID"):
            self._grant("WAIVER-G", base + line + "\n")
            rc, out = self._run()
            self.assertEqual(rc, 1, line)
            self.assertIn("REVOKED line", out, line)

    def test_grant_file_without_register_entry_fails_and_names_the_fix(self):
        self.assertEqual(self._run()[0], 0)
        self._grant("WAIVER-ORPHAN", commits=[self.land])  # the coordinator wrote a grant; no register entry yet
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FAIL register: grant file waiver-grants/WAIVER-ORPHAN.md has no register entry", out)
        self.assertIn("WAIVER-REGISTER-<pkg>", out)
        self.assertEqual(self._run(strict=False)[0], 0)
        self._register_commit(self._granted("WAIVER-ORPHAN"))
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("register vs grant folder: 0 problem(s)", out)

    def test_revoked_grant_file_needs_no_entry(self):
        with open(os.path.join(self.gate, "waiver-grants", "WAIVER-GONE.REVOKED.md"), "w") as fh:
            fh.write("GRANT WAIVER-GONE\nREVOKED WAIVER-GONE\n")
        self.assertEqual(self._run()[0], 0)

    def test_granted_entry_with_missing_or_revoked_grant_fails(self):
        self._register_commit(self._granted("WAIVER-LATER"))  # no commit uses it, so nothing is flagged
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FAIL register: register entry WAIVER-LATER is granted but waiver-grants/WAIVER-LATER.md is not a valid grant", out)
        self.assertIn("0 flagged", out)
        self._grant("WAIVER-LATER", commits=[self.land])
        self.assertEqual(self._run()[0], 0)
        self._grant("WAIVER-LATER", "GRANT WAIVER-LATER\nGrantor: coordinator\nREVOKED: superseded\n", commits=[self.land])
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("REVOKED line", out)

    def test_first_summary_line_splits_waivers_by_kind(self):
        self._register_commit(self._granted("WAIVER-OK"))
        self._grant("WAIVER-OK")
        self._edit("checker edit\n\nWAIVER-OK: granted", 3)
        rc, out = self._run(rng=self.c0 + "..HEAD")
        self.assertEqual(rc, 0, out)
        # c0..HEAD: base (pre-register trailer), l1 (legacy), land + register commit + edit (register); seal is clean
        self.assertIn("5 waived (register 3, legacy 1, late 0, trailer 1, ledger 0)", out.splitlines()[0])

    def test_post_register_ledger_waiver_needs_a_register_entry(self):
        bad = self._edit("unwaived checker edit (gated in a ledger)", 3)
        with open(os.path.join(self.gate, "gate-led.md"), "w") as fh:
            fh.write("sha: %s verdict: GRANT\n" % bad)
        with open(os.path.join(self.r, "docs", "audit", "waiver-ledger.json"), "w") as fh:
            json.dump({"entries": [{"sha": bad, "waiver_id": "WAIVER-LED", "gate_record": "gate-led.md"}]}, fh)
        self._commit("ledger\n\nWAIVER-T-REG: ledger commit")
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("post-register ledger entry needs a register entry", out)
        self._register_commit(self._granted("WAIVER-LED"))
        self._grant("WAIVER-LED", commits=[bad])
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("ledger 1)", out)

    # merges (L-6a)
    def _test_file(self, lines):
        os.makedirs(os.path.join(self.r, "src", "VP-V", "tests"), exist_ok=True)
        self._write(self.TEST, "".join(l + "\n" for l in lines))

    def _branch_pair(self, main_lines, side_lines, base_lines=("CHECK(1);", "CHECK(2);")):
        self._test_file(list(base_lines))
        self._commit("test base\n\nWAIVER-T-REG: add test file")
        self._g("checkout", "-q", "-B", "side")
        self._test_file(side_lines)
        self._commit("side edit (add-only)")
        self._g("checkout", "-q", "-")
        self._test_file(main_lines)
        self._commit("main edit (add-only)")

    def _conflict_merge(self, resolution):
        self._branch_pair([U(1), U(2), U("2b")], [U(1), U(2), U("2a")], base_lines=(U(1), U(2)))
        r = subprocess.run(["git", "-C", self.r, "-c", "user.name=t", "-c", "user.email=t@t", "merge", "-q", "--no-ff",
                            "--no-commit", "side"], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0, "expected a conflict")
        self._test_file(resolution)
        return self._commit("resolve conflict")

    def test_clean_merge_is_not_flagged(self):
        self._branch_pair([U(1), U(2), U(3)], [U(0), U(1), U(2)], base_lines=(U(1), U(2)))
        self._g("merge", "-q", "--no-ff", "-m", "clean merge", "side")
        rc, out = self._run()
        self.assertEqual(rc, 0, out)

    def test_evil_merge_that_edits_a_guarded_test_is_flagged(self):
        self._branch_pair(["CHECK(1);", "CHECK(2);", "CHECK(3);"], ["CHECK(0);", "CHECK(1);", "CHECK(2);"])
        self._g("merge", "-q", "--no-ff", "--no-commit", "side")
        self._test_file(["CHECK(0);", "CHECK(1);", "CHECK(3);"])  # drops CHECK(2) during the "merge"
        merge = self._commit("evil merge")
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)
        self.assertIn(self.TEST, out)

    def test_conflict_resolved_to_the_first_parents_text_is_not_flagged(self):
        self._conflict_merge([U(1), U(2), U("2b")])
        rc, out = self._run()
        self.assertEqual(rc, 0, out)

    def test_conflict_resolved_as_a_union_is_not_flagged(self):
        self._conflict_merge([U(1), U(2), U("2b"), U("2a")])
        rc, out = self._run()
        self.assertEqual(rc, 0, out)

    def test_conflict_resolved_to_the_second_parents_text_loses_a_first_parent_line(self):
        # the integration line had unit 2b; taking the side's text removes it from the integration line
        merge = self._conflict_merge([U(1), U(2), U("2a")])
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)

    def test_merge_resolution_adding_a_checker_or_deleting_a_test_is_flagged(self):
        self._branch_pair(["CHECK(1);", "CHECK(2);", "CHECK(3);"], ["CHECK(0);", "CHECK(1);", "CHECK(2);"])
        self._g("merge", "-q", "--no-ff", "--no-commit", "side")
        self._write("tools/check_new.py", "x = 1\n")
        merge = self._commit("merge adds a checker")
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s merge adds a checker [checker] tools/check_new.py" % merge[:9], out)
        self._g("checkout", "-q", "-B", "side2")
        self._commit("side2 noop", allow_empty=True)
        self._g("checkout", "-q", "-")
        self._g("merge", "-q", "--no-ff", "--no-commit", "side2")
        self._g("rm", "-q", self.TEST)
        merge2 = self._commit("merge deletes a test")
        rc, out = self._run()
        self.assertIn("FLAG %s merge deletes a test [test] %s: deleted" % (merge2[:9], self.TEST), out)

    def test_granted_merge_waives_its_own_resolution(self):
        self._branch_pair([U(1), U(2), U(3)], [U(0), U(1), U(2)], base_lines=(U(1), U(2)))
        self._register_commit(self._granted("WAIVER-MERGE"))
        self._g("merge", "-q", "--no-ff", "--no-commit", "side")
        self._test_file([U(0), U(1), U(3)])
        self._commit("reviewed merge\n\nWAIVER-MERGE: resolution drops unit 2, granted")
        self._grant("WAIVER-MERGE")
        rc, out = self._run()
        self.assertEqual(rc, 0, out)


class PlantedMarkerTests(RegisterRepo):
    """B1 audit r3 MUST-3. Derived bar: a merge that loses an integration-branch test line is flagged (fix lead 2 ruling);
    marker-like lines committed into a file must not hide that loss. Real markers never sit in a parent or in a committed
    result, so such a file is judged fail closed. Negative control: a clean merge of a file holding such text."""

    TEST = AuditRound2Tests.TEST
    _test_file = AuditRound2Tests._test_file
    _branch_pair = AuditRound2Tests._branch_pair

    def _planted_merge(self, main_lines, resolution):
        self._branch_pair(main_lines, ["CHECK(1);", "CHECK(2);", "CHECK(2a);"])
        r = subprocess.run(["git", "-C", self.r, "-c", "user.name=t", "-c", "user.email=t@t", "merge", "-q", "--no-ff",
                            "--no-commit", "side"], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0, "expected a conflict")
        self._test_file(resolution)
        return self._commit("resolve conflict")

    def test_planted_base_marker_does_not_hide_a_lost_test_line(self):
        merge = self._planted_merge(["CHECK(1);", "CHECK(2);", "/*", "||||||| note", "*/", "CHECK(2b);"],
                                    ["CHECK(1);", "CHECK(2);", "/*", "*/", "CHECK(2a);"])
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)

    def test_planted_marker_sequence_does_not_hide_a_lost_test_line(self):
        merge = self._planted_merge(["CHECK(1);", "CHECK(2);", "/*", "=======", "CHECK(2b);", ">>>>>>> x", "<<<<<<< y", "*/"],
                                    ["CHECK(1);", "CHECK(2);", "/*", "*/", "CHECK(2a);"])
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)

    def test_merge_result_that_keeps_a_real_marker_is_flagged(self):
        self._branch_pair(["CHECK(1);", "CHECK(2);", "CHECK(2b);"], ["CHECK(1);", "CHECK(2);", "CHECK(2a);"])
        subprocess.run(["git", "-C", self.r, "-c", "user.name=t", "-c", "user.email=t@t", "merge", "-q", "--no-ff", "--no-commit",
                        "side"], capture_output=True, text=True)
        merge = self._commit("commit the conflict as is")
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)

    def test_kept_conflict_with_the_re_merge_labels_is_flagged_by_the_kept_marker_rule_alone(self):
        # The committed result keeps the conflict with exactly the labels git's re-merge writes, so the remerge diff is
        # EMPTY: only the kept-marker rule (a result with more marker-like lines than either parent) can flag it.
        self._branch_pair(["CHECK(1);", "CHECK(2);", "CHECK(2b);"], ["CHECK(1);", "CHECK(2);", "CHECK(2a);"])
        subprocess.run(["git", "-C", self.r, "-c", "user.name=t", "-c", "user.email=t@t", "merge", "-q", "--no-ff", "--no-commit",
                        "side"], capture_output=True, text=True)
        merge = self._commit("commit the conflict as is")
        rd = self._g("-c", "merge.conflictStyle=merge", "show", "--remerge-diff", "-U0", "--format=", merge)
        labels = {l[1:8]: l[1:] for l in rd.splitlines() if l[:1] == "-" and l[1:8] in ("<" * 7, ">" * 7)}
        self.assertEqual(sorted(labels), ["<" * 7, ">" * 7], rd)
        path = os.path.join(self.r, self.TEST)
        with open(path, encoding="utf-8") as fh:
            text = fh.read()
        text = "".join((labels[l[:7]] + "\n") if l[:7] in labels else l + "\n" for l in text.splitlines())
        self._write(self.TEST, text)
        self._g("add", "-A")
        self._g("commit", "-q", "--amend", "--no-edit")
        merge = self._g("rev-parse", "HEAD").strip()
        rd = self._g("-c", "merge.conflictStyle=merge", "show", "--remerge-diff", "-U0", "--format=", merge)
        self.assertFalse([l for l in rd.splitlines() if l.startswith("@@ ")], rd)  # no hunk: the merge's own change is empty (headers only)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % merge[:9], out)

    def test_clean_merge_of_a_file_with_marker_like_text_is_not_flagged(self):
        base = (U(1), U(2), "=======")
        self._branch_pair(list(base) + [U(3)], [U(0)] + list(base), base_lines=base)
        self._g("merge", "-q", "--no-ff", "-m", "clean merge", "side")
        rc, out = self._run()
        self.assertEqual(rc, 0, out)


class OldWaivesLineTests(RegisterRepo):
    """B1 audit r2 MUST-1. A sha prefix named by a Waives: line in a pre-register or W2-W6 commit must not waive a commit
    after the landing (a ground "vanity" sha could match it). Built here with a side commit X that exists before the old
    commits, so they can name its prefix; X reaches the scanned range through a clean merge after the landing. A Waives:
    line naming a W2-W6 commit (L0) still waives it (the 13 real late waivers)."""

    SOURCE = "legacy"

    def setUp(self):
        self._saved = (getattr(T, "LEGACY_BASE", None), getattr(T, "LEGACY_TIP", None))
        self.r, self.gate, self.grants = tempfile.mkdtemp(), tempfile.mkdtemp(), {}
        self._g("init", "-q")
        os.makedirs(os.path.join(self.r, "tools"))
        os.makedirs(os.path.join(self.r, "docs", "audit"))
        self._write("tools/check_a.py", "x=0\n")
        self.c0 = self._commit("root")
        main = self._g("rev-parse", "--abbrev-ref", "HEAD").strip()
        self._g("checkout", "-q", "-b", "ground")
        self._write("tools/check_g.py", "g=1\n")
        self.x = self._commit("ground checker edit, no trailer")
        self._g("checkout", "-q", main)
        pre_w = ("\nWaives: " + self.x[:9]) if self.SOURCE == "pre" else ""
        self._write("tools/check_a.py", "x=1\n")
        self.base = self._commit("base (pre-register)\n\nWAIVER-PRE: old rule" + pre_w)
        self._write("tools/check_a.py", "x=2\n")
        self.l0 = self._commit("legacy W2-W6 edit, trailer missed")
        leg_w = ("\nWaives: " + self.x[:9]) if self.SOURCE == "legacy" else ""
        self._write("tools/check_a.py", "x=3\n")
        self.l1 = self._commit("legacy W2-W6 edit\n\nWAIVER-OLD: legacy trailer\nWaives: " + self.l0[:9] + leg_w)
        self.tip = self._commit("seal", allow_empty=True)
        T.LEGACY_BASE, T.LEGACY_TIP = self.base, self.tip
        self.entries = [self._legacy("WAIVER-OLD", [self.l1]), self._granted("WAIVER-T-REG")]
        self._grant("WAIVER-T-REG")
        self._write_register()
        self.land = self._commit("land register\n\nWAIVER-T-REG: test register commit")
        self._g("merge", "-q", "--no-ff", "-m", "merge ground", "ground")

    def test_old_waives_line_does_not_waive_a_post_landing_commit(self):
        rc, out = self._run(rng=self.c0 + "..HEAD")
        self.assertEqual(rc, 1, out)
        self.assertIn("FLAG %s" % self.x[:9], out)
        self.assertIn("may waive only an ancestor", out)
        self.assertNotIn("FLAG %s" % self.l0[:9], out)  # the W2-W6 target is still late-waived
        self.assertIn("late 1", out)


class OldWaivesLinePreRegisterTests(OldWaivesLineTests):
    SOURCE = "pre"


# Verbatim copies (hermetic fixtures, no skip) of two real gate-root files, taken 2026-11-29 ~08:50. The tests append the
# "Commits:" line (AUTO) that the coordinator adds to every grant file after B1 audit round 1.
# Source: <gate root>/waiver-grants/WAIVER-B1-REGISTER.md (a valid grant whose Basis mentions "revoked" in prose).
REAL_B1_REGISTER_GRANT = (
    "GRANT WAIVER-B1-REGISTER\n"
    "Grantor: coordinator\n"
    "Date: 2026-11-29\n"
    "Basis: reviewed 65a2341ea. It adds the waiver register, the checker rule (TEAM-RULES waiver rule), the legacy generator"
    " and docs. Re-ran by the fix lead: 14/14 pass. All 367 previously waived W2-W6 commits are still waived and none is"
    " flagged. The revoked M1M2 grant has no entry. Package audit to re-check.\n")
# Source: <gate root>/waiver-grants/WAIVER-DVFID-REVIEW-M1M2.REVOKED.md (revoked; written here as <ID>.md so the
# REVOKED verdict line, not the missing-file path, is what refuses it).
REAL_M1M2_REVOKED = (
    "GRANT WAIVER-DVFID-REVIEW-M1M2\n"
    "Grantor: coordinator (Claude Code), 2026-11-29\n"
    "Basis: Replayed from the R2-FIX-DVFID round. Waiver reviewed by the independent opus review 2026-11-28"
    " (reviews\\2026-11-28_dv-fidelity-FIX-opus-review.md: READY for verification) and granted by the coordinator on 11-28"
    " (DarkScene: coordinator ruling, stale test from 0fd081fdb). The change is unchanged by the rebase.\n"
    "\n"
    "REVOKED 2026-11-29 by the coordinator, after grant-audit.md found it INVALID: the commit post-dates the 11-28 review,"
    " adds a silent VP_TEST_DVFID_HASH_ONLY early return with no SKIP marker, and the M-2 base-hash check only logs NOT RUN."
    " Fix it in C1 before re-requesting.\n"
    "REVOKED WAIVER-DVFID-REVIEW-M1M2\n")


class RevokedAnchorTests(RegisterRepo):
    """A revocation is an anchored REVOKED verdict line; prose mentioning a revocation never revokes (fix lead 11-29)."""

    def test_real_grant_mentioning_revoked_in_prose_stays_valid(self):
        self._register_commit(self._granted("WAIVER-B1-REGISTER"))
        self._grant("WAIVER-B1-REGISTER", REAL_B1_REGISTER_GRANT)
        self._edit("checker edit\n\nWAIVER-B1-REGISTER: granted", 3)
        rc, out = self._run()
        self.assertEqual(rc, 0, out)
        self.assertIn("unregistered 0", out)

    def test_real_revoked_grant_is_refused_by_its_revoked_line(self):
        self._register_commit(self._granted("WAIVER-DVFID-REVIEW-M1M2"))
        self._grant("WAIVER-DVFID-REVIEW-M1M2", REAL_M1M2_REVOKED)
        self._edit("checker edit\n\nWAIVER-DVFID-REVIEW-M1M2: revoked", 3)
        rc, out = self._run()
        self.assertEqual(rc, 1, out)
        self.assertIn("REVOKED line", out)
        # only the anchored id line, without the dated prose-start line, still revokes
        self._grant("WAIVER-DVFID-REVIEW-M1M2", REAL_M1M2_REVOKED.replace("REVOKED 2026-11-29", "Revoked on 2026-11-29"))
        self.assertEqual(self._run()[0], 1)


class CommittedRegisterTests(unittest.TestCase):
    """The register committed in this repository covers every W2-W6 trailer exactly (generated, never hand-typed)."""

    def test_every_w2_w6_trailer_resolves_as_legacy_and_nothing_else(self):
        reg = committed_register()
        raw = subprocess.run(["git", "-C", REPO, "log", "--format=%H%x1f%B%x1e", REAL_BASE + ".." + REAL_TIP],
                             capture_output=True, text=True, encoding="utf-8", check=True).stdout
        listed = {s for e in reg.values() if T.is_legacy_status(e["status"]) for s in e["commits"]}
        seen = set()
        for chunk in raw.split("\x1e"):
            chunk = chunk.strip("\n")
            if not chunk:
                continue
            sha, body = chunk.split("\x1f", 1)
            ids = T.waiver_ids(body)
            if ids:
                seen.add(sha)
                self.assertEqual(T.resolve_waivers(ids, sha, reg, "/nonexistent", False), ("legacy", []), sha)
        self.assertEqual(listed, seen)
        self.assertEqual(len(seen), 456)  # full waiver check: 480 commits = 456 trailer commits + 24 prose-only mentions

    def test_suspicious_commits_carry_their_fix_package(self):
        reg = committed_register()
        st = {s[:9]: v for e in reg.values() if "commits" in e for s, v in e["commits"].items()}
        want = {"e52e607db": "A4 (S1), B2 (S3b), C2 (S7)", "198d16625": "A4", "d479cf77b": "B2", "eab9e033b": "B2",
                "0b52acb73": "B2", "a3334e50d": "B2", "c16bab58a": "A4", "4418e5201": "A4", "91c2478b4": "A4",
                "34237c285": "B2", "ebdf01ea0": "B2", "e69297000": "B2", "36b519dcf": "B2", "ce118a926": "B2",
                "cddc39314": "B2", "85ef8450e": "B2", "85a52da63": "B2", "988e6e6ea": "B4", "f559c4dbf": "B3"}
        for sha, pkg in want.items():
            self.assertTrue(st[sha].startswith("suspicious - fix in " + pkg), (sha, st[sha]))
        self.assertEqual(sum(1 for v in st.values() if v.startswith("suspicious")), len(want))
        self.assertEqual(st["13ab2c4a3"], "legacy - triaged; exemptions removed in B3")
        self.assertEqual(st["ef14c46fe"], "legacy - triaged (restored at the tip)")

    def test_revoked_grant_has_no_granted_entry(self):
        reg = committed_register()
        self.assertNotIn("WAIVER-DVFID-REVIEW-M1M2", reg)


if __name__ == "__main__":
    unittest.main()
