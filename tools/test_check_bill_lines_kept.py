# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P-BILL B4 (red contract): tools/check_bill_lines_kept.py, the merge-time drift guard of audit H-2.

The checker fails when a line of a Bill-owned file (every file in the --base tree) was deleted or changed, unless the
change is listed in docs/audit/bill-line-edits.json. Pure additions always pass. A register row that no longer
matches a deleted/changed base line fails too, so stale rows cannot linger.

Contract assumed here (the integrator diffs it against the production side):
  python -I -B tools/check_bill_lines_kept.py --root <repo> [--base <ref>]
      --base defaults to the Bill base (246353416, as run_compliance calls it with --root only).
      The working tree is checked. Exit 0 = clean, 1 = violation, 2 = usage/git error.
  docs/audit/bill-line-edits.json under --root:
      {"schema": 1, "entries": [{"file": <repo-relative path>, "base_line": <exact base line text, no newline>,
                                 "reason": <text>, "approval": <owner or approval id>}]}
Each fixture case runs in its own temporary git repository (a base commit, then a tip). Every failing case says which
checker defect lets it pass. Needs git on PATH: without it the tests error (never skip).
"""
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_dir)
SCRIPT = os.path.join(_dir, "check_bill_lines_kept.py")
REGISTER = "docs/audit/bill-line-edits.json"
BILL_BASE = "246353416"

BILL_FILE = "src/Lib/Renderer.cpp"
BILL_TEXT = (
    "#include <stdexcept>\n"
    "int Pick(int encoding)\n"
    "{\n"
    "switch (encoding)\n"
    "{\n"
    "case 1:\n"
    "return 10;\n"
    "default:\n"
    "throw std::runtime_error(\"libplacebo does not support this capture format\");\n"
    "}\n"
    "}\n"
    "int Sizes(int w)\n"
    "{\n"
    "int bytes = w * 4;\n"
    "int rowBytes = w * 2;\n"
    "return bytes + rowBytes;\n"
    "}\n"
)
THROW_LINE = "throw std::runtime_error(\"libplacebo does not support this capture format\");"
BYTES_LINE = "int bytes = w * 4;"
ROW_LINE = "int rowBytes = w * 2;"


def run_checker(root, base):
    cmd = [sys.executable, "-I", "-B", SCRIPT, "--root", root]
    if base:
        cmd += ["--base", base]
    done = subprocess.run(cmd, cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=600)
    return done.returncode, done.stdout + done.stderr


class FixtureRepo(unittest.TestCase):
    """Fixture repositories: one Bill base commit, then the change under test committed on top."""

    def setUp(self):
        self.assertTrue(os.path.isfile(SCRIPT), "tools/check_bill_lines_kept.py is missing (P-BILL B4 not built)")
        self.dir = tempfile.mkdtemp(prefix="vp-bill-lines-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.git("init", "-q")
        self.git("config", "user.email", "t@example.com")
        self.git("config", "user.name", "t")
        self.git("config", "core.autocrlf", "false")
        self.write(BILL_FILE, BILL_TEXT)
        self.write("src/Lib/Other.h", "#pragma once\nint Other();\n")
        self.base = self.commit("bill base")

    def git(self, *args):
        done = subprocess.run(["git", *args], cwd=self.dir, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def write(self, rel, text):
        path = os.path.join(self.dir, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", message)
        return self.git("rev-parse", "HEAD")

    def register(self, entries):
        self.write(REGISTER, json.dumps({"schema": 1, "entries": entries}, indent=1) + "\n")

    def entry(self, base_line, rel=BILL_FILE):
        return {"file": rel, "base_line": base_line, "reason": "fixture in-place wrap", "approval": "fixture-approval-1"}

    def tip(self, text, entries=()):
        self.write(BILL_FILE, text)
        self.register(list(entries))
        self.commit("tip")
        return run_checker(self.dir, self.base)

    def assertFails(self, result, why):
        code, out = result
        self.assertEqual(code, 1, why + "\n" + out)

    def assertPasses(self, result, why):
        code, out = result
        self.assertEqual(code, 0, why + "\n" + out)

    # ---- the clean controls (a checker that always exits 1 fails these) ----
    def test_unchanged_tree_passes(self):
        self.assertPasses(self.tip(BILL_TEXT), "an untouched Bill tree must pass")

    def test_pure_addition_passes(self):
        # Guard lines inserted before Bill's throw and around Bill's two size lines, Bill's lines kept byte-identical.
        added = BILL_TEXT.replace(
            "default:\n" + THROW_LINE,
            "default:\nif (auto vpv = TryVpv(encoding)) // VPV-HOOK\nreturn vpv; // VPV-HOOK\n" + THROW_LINE)
        added = added.replace(
            BYTES_LINE + "\n" + ROW_LINE + "\n",
            "if (!VpvFill(w)) // VPV-HOOK\n{ // VPV-HOOK\n" + BYTES_LINE + "\n" + ROW_LINE + "\n} // VPV-HOOK\n")
        added += "int VpvOnly() { return 0; } // VPV-HOOK\n"
        self.assertNotEqual(added, BILL_TEXT)
        self.assertPasses(self.tip(added), "pure additions keep every Bill line: must pass (defect: additions counted as changes)")

    def test_new_file_outside_the_base_passes(self):
        self.write("src/VP-V/host/New.cpp", "int Vpv() { return 1; }\n")
        self.assertPasses(self.tip(BILL_TEXT), "a new non-Bill file is not a Bill edit")

    # ---- deletions and changes ----
    def test_deleted_bill_line_fails(self):
        # The A1 relocation pattern: Bill's throw deleted (re-implemented elsewhere), nothing registered.
        self.assertFails(self.tip(BILL_TEXT.replace(THROW_LINE + "\n", "")),
                         "a deleted Bill line must fail (defect: deletions not detected)")

    def test_deleted_bill_line_fails_even_when_copied_into_a_vpv_file(self):
        self.write("src/VP-V/host/Copy.inl", THROW_LINE + "\n")
        self.assertFails(self.tip(BILL_TEXT.replace(THROW_LINE + "\n", "")),
                         "a Bill line relocated to a VP-V file is still deleted from Bill's file")

    def test_deleted_bill_file_fails(self):
        os.remove(os.path.join(self.dir, "src", "Lib", "Other.h"))
        self.assertFails(self.tip(BILL_TEXT), "deleting a whole Bill file deletes its lines (defect: only modified files scanned)")

    def test_changed_unregistered_bill_line_fails(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        self.assertFails(self.tip(changed), "an unregistered changed Bill line must fail (defect: edits with a VPV-HOOK tag accepted)")

    def test_reindented_bill_line_fails(self):
        changed = BILL_TEXT.replace(ROW_LINE, "\t" + ROW_LINE)
        self.assertFails(self.tip(changed), "a re-indented Bill line is changed (defect: whitespace-insensitive compare)")

    def test_bill_line_moved_within_its_file_fails(self):
        moved = BILL_TEXT.replace(ROW_LINE + "\n", "").replace("int Sizes(int w)\n", ROW_LINE + "\nint Sizes(int w)\n")
        self.assertNotEqual(moved, BILL_TEXT)
        self.assertFails(self.tip(moved), "a Bill line moved out of place fails (defect: multiset compare instead of a diff)")

    def test_one_of_two_identical_bill_lines_deleted_fails(self):
        twice = BILL_TEXT + "int Again(int w)\n{\nint bytes = w * 4;\nreturn bytes;\n}\n"
        self.write(BILL_FILE, twice)
        self.base = self.commit("bill base with a repeated line")
        self.assertFails(self.tip(twice.replace("{\nint bytes = w * 4;\nreturn bytes;", "{\nreturn 0;")),
                         "deleting one of two identical Bill lines fails (defect: set-membership compare)")

    # ---- the register ----
    def test_registered_change_passes(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        self.assertPasses(self.tip(changed, [self.entry(BYTES_LINE)]),
                          "a registered in-place edit must pass (defect: register ignored)")

    def test_registration_is_per_file(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        self.assertFails(self.tip(changed, [self.entry(BYTES_LINE, "src/Lib/Other.h")]),
                         "a row for another file does not cover this file's change (defect: file field ignored)")

    def test_registration_covers_only_its_own_line(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        changed = changed.replace(ROW_LINE, "int rowBytes = VpvRow(w); // VPV-HOOK")
        self.assertFails(self.tip(changed, [self.entry(BYTES_LINE)]),
                         "one registered row must not cover a second changed line (defect: file-level waiver)")

    def test_stale_row_for_a_restored_line_fails(self):
        # The row names a Bill line that is unchanged at the tip: the edit was reverted, the row must go.
        self.assertFails(self.tip(BILL_TEXT, [self.entry(BYTES_LINE)]),
                         "a row whose base line is no longer changed fails (defect: stale rows linger)")

    def test_stale_row_whose_text_matches_no_base_line_fails(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        rows = [self.entry(BYTES_LINE), self.entry("int bytes = w * 8;")]
        self.assertFails(self.tip(changed, rows), "a row whose text is not a base line fails (defect: rows never validated)")

    def test_row_without_reason_or_approval_fails(self):
        changed = BILL_TEXT.replace(BYTES_LINE, "int bytes = VpvBytes(w); // VPV-HOOK")
        for missing in ("reason", "approval"):
            row = self.entry(BYTES_LINE)
            row[missing] = ""
            self.assertFails(self.tip(changed, [row]), "a row with an empty " + missing + " fails (defect: unapproved waiver)")


class RealTree(unittest.TestCase):
    """The repository itself at the tip (needs the Bill base commit in the local history)."""

    def setUp(self):
        self.assertTrue(os.path.isfile(SCRIPT), "tools/check_bill_lines_kept.py is missing (P-BILL B4 not built)")

    def test_tip_is_clean_with_the_default_base(self):
        code, out = run_checker(ROOT, None)
        self.assertEqual(code, 0, "check_bill_lines_kept must exit 0 at the tip (as run_compliance calls it)\n" + out)

    def test_register_lists_none_of_the_a1_sites(self):
        # S1-S6 must be restored in place (zero deleted lines), so no row may waive them.
        with open(os.path.join(ROOT, *REGISTER.split("/")), encoding="utf-8") as f:
            entries = json.load(f)["entries"]
        self.assertTrue(entries, "the register is seeded with the in-place wrapped Bill expressions")
        a1_sites = {
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp": (
                "libplacebo does not support this capture format",   # S1
                "input.nativeBytes", "input.nativeRowBytes",         # S2
                "SceneDetectorResult sceneResult", "sceneDetector.Analyze(",   # S3
                "m_queueChanged.wait(",                              # S4, S5
            ),
            "src/VideoProcessor-VPRenderer/LibplaceboPluginExports.cpp": (
                "VP build identity:", "SetRendererConfigurationPath", "rejected a null renderer callback",
                "new LibplaceboVideoRenderer(", "if (!callback)",    # S6
            ),
        }
        for row in entries:
            for needle in a1_sites.get(row["file"], ()):
                self.assertNotIn(needle, row["base_line"], "an A1 site is registered instead of restored: %r" % (row,))

    def test_run_compliance_runs_it_without_since(self):
        spec = importlib.util.spec_from_file_location("run_compliance", os.path.join(_dir, "run_compliance.py"))
        rc = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(rc)
        rows = [t for t in rc.TOOLS if t[1] == "check_bill_lines_kept.py"]
        self.assertEqual(len(rows), 1, "check_bill_lines_kept.py is in run_compliance.TOOLS exactly once")
        self.assertIs(rows[0][3], False, "takes --since must be False")


if __name__ == "__main__":
    unittest.main()
