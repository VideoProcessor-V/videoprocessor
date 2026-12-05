# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P-BILL-2 (red contract): three Bill lines of LibplaceboVideoRenderer.cpp come back verbatim (owner A1 2026-12-05).

After P-BILL-2 these Bill lines (Bill base 246353416) are byte-identical in the working LVR.cpp at their own site and
are NOT rows of docs/audit/bill-line-edits.json:
  S1  the last line of Bill's `const bool tunnelRgbFallback = ...;` statement (with Bill's continuation lines before it);
  S3  Bill's `else if (...)` that follows the `if (nativePlanarUpload)` block, preceded by a guarded VP-V branch that
      calls PrepareRawPayload (A1 treatment), with no `else` after Bill's block;
  S8  the `ClampDesiredDepthToCapacity(` line of Bill's PrefillTargetLocked body.
Bill's text is read from git object 246353416; a literal in this file is only an anchor used to locate a site.
The negative controls run tools/check_bill_lines_kept.py on fixture repositories (a Bill base commit, then a tip), the
pattern of tools/test_check_bill_lines_kept.py. Needs git on PATH: without it the tests error (never skip).
"""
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
BILL_BASE = "246353416"
LVR = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
REGISTER = "docs/audit/bill-line-edits.json"
# The tree P-BILL-2 starts from: its S3 hook text is the "re-wrapped as at 7b8889fdb" negative control.
OLD_WRAP_REV = "7b8889fdb"

# Anchors (located in Bill's text and in the working text; never compared as evidence).
S1_ANCHOR = "const bool tunnelRgbFallback ="
S1_VPV_TERM = "IsExtraTunnelRgbFallback"
S3_ANCHOR = "if (nativePlanarUpload)"
S3_VPV_CALL = "PrepareRawPayload"
S3_NEXT_IF = "if (!analysisSource.IsValid())"
S8_ANCHOR = "PrefillTargetLocked() const"
S8_LINE_KEY = "ClampDesiredDepthToCapacity("
S8_VPV_CALL = "ResolveQueueTarget"
HOOK_TAG = "VPV-HOOK"


def git_text(rev, path, cwd=ROOT):
    done = subprocess.run(["git", "show", "%s:%s" % (rev, path)], cwd=cwd, capture_output=True)
    if done.returncode != 0:
        raise AssertionError("git show %s:%s failed: %s" % (rev, path, done.stderr.decode("utf-8", "replace")))
    return done.stdout.decode("utf-8")


def lines_of(text):
    """Lines without their line ending (CRLF and LF trees compare equal)."""
    return [ln.rstrip("\r") for ln in text.replace("\r\n", "\n").split("\n")]


def working_lines():
    with open(os.path.join(ROOT, *LVR.split("/")), encoding="utf-8", newline="") as fh:
        return lines_of(fh.read())


def code_only(line):
    """The line without string/char literals and // comments (enough for brace counting in this file)."""
    out, i, quote = [], 0, None
    while i < len(line):
        ch = line[i]
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = None
            i += 1
            continue
        if ch in "\"'":
            quote = ch
        elif line.startswith("//", i):
            break
        else:
            out.append(ch)
        i += 1
    return "".join(out)


def unique_index(lines, predicate, what, start=0):
    hits = [i for i in range(start, len(lines)) if predicate(lines[i])]
    if len(hits) != 1:
        raise AssertionError("%s: expected exactly one line, found %d" % (what, len(hits)))
    return hits[0]


def next_index(lines, predicate, what, start):
    """Index of the first line at or after start that matches."""
    for i in range(start, len(lines)):
        if predicate(lines[i]):
            return i
    raise AssertionError("%s: no line after %d" % (what, start + 1))


def block_end(lines, start):
    """Index of the line closing the first { at or after lines[start]."""
    depth, opened = 0, False
    for i in range(start, len(lines)):
        for ch in code_only(lines[i]):
            if ch == "{":
                depth, opened = depth + 1, True
            elif ch == "}":
                depth -= 1
                if opened and depth == 0:
                    return i
    raise AssertionError("no closing brace after line %d" % (start + 1))


def statement_end(lines, start):
    """Index of the line that ends the statement starting at lines[start] (first `;` outside comments)."""
    for i in range(start, len(lines)):
        if ";" in code_only(lines[i]):
            return i
    raise AssertionError("no statement end after line %d" % (start + 1))


def s3_site(lines):
    """(index of the line after the nativePlanarUpload block, that block's closing index)."""
    anchor = unique_index(lines, lambda s: s.strip() == S3_ANCHOR, S3_ANCHOR)
    close = block_end(lines, anchor)
    return close + 1, close


def bill_sites():
    """Bill's three restored lines and their context, read from git object 246353416."""
    bill = lines_of(git_text(BILL_BASE, LVR))
    s1_start = unique_index(bill, lambda s: S1_ANCHOR in s, S1_ANCHOR + " (Bill)")
    s1_end = statement_end(bill, s1_start)
    s3_at, _ = s3_site(bill)
    fn = unique_index(bill, lambda s: S8_ANCHOR in s, S8_ANCHOR + " (Bill)")
    fn_end = block_end(bill, fn)
    s8 = [ln for ln in bill[fn:fn_end + 1] if S8_LINE_KEY in ln]
    if len(s8) != 1:
        raise AssertionError("Bill's PrefillTargetLocked: expected one %s line, found %d" % (S8_LINE_KEY, len(s8)))
    return {
        "bill": bill,
        "s1_continuation": bill[s1_start + 1:s1_end + 1],
        "s1": bill[s1_end],
        "s3": bill[s3_at],
        "s3_index": s3_at,
        "s8": s8[0],
    }


def register_rows(path=os.path.join(ROOT, *REGISTER.split("/"))):
    with open(path, encoding="utf-8") as fh:
        doc = json.load(fh)
    return doc, doc["entries"]


def run_checker(root, register=None, base=None):
    cmd = [sys.executable, "-I", "-B", SCRIPT, "--root", root]
    if base:
        cmd += ["--base", base]
    if register:
        cmd += ["--register", register]
    done = subprocess.run(cmd, cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=900)
    return done.returncode, done.stdout + done.stderr


class RestoredLinesInTree(unittest.TestCase):
    """(a)-(c) on the real tree."""

    @classmethod
    def setUpClass(cls):
        cls.bill = bill_sites()
        cls.work = working_lines()
        cls.doc, cls.rows = register_rows()

    def restored(self):
        return [("S1", self.bill["s1"]), ("S3", self.bill["s3"]), ("S8", self.bill["s8"])]

    # ---- (a) the drift guard on the real tree ----
    def test_a_checker_clean_on_tree(self):
        code, out = run_checker(ROOT)
        self.assertEqual(code, 0, "check_bill_lines_kept.py must exit 0 on the tree\n" + out)

    def test_a_checker_clean_without_rows_for_the_restored_lines(self):
        # The same gate with every register row for the three restored lines removed: still clean only when the lines
        # are back verbatim (at 7b8889fdb they are edited in place and these rows are what lets the gate pass).
        texts = {t for _, t in self.restored()}
        kept = [r for r in self.rows if not (r.get("file") == LVR and r.get("base_line") in texts)]
        tmp = tempfile.mkdtemp(prefix="vp-bill2-reg-")
        self.addCleanup(shutil.rmtree, tmp, True)
        reg = os.path.join(tmp, "bill-line-edits.json")
        doc = dict(self.doc)
        doc["entries"] = kept
        with open(reg, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(doc, fh, indent=1)
        code, out = run_checker(ROOT, register=reg)
        self.assertEqual(code, 0, "with no rows for the S1/S3/S8 Bill lines the gate must still be clean "
                                  "(defect: a restored line is still edited in place)\n" + out)

    # ---- (b) each restored line verbatim at its site and absent from the register ----
    def test_b_restored_lines_not_registered(self):
        for site, text in self.restored():
            hits = [r for r in self.rows if r.get("file") == LVR and r.get("base_line") == text]
            self.assertEqual(hits, [], "%s: Bill line %r must not be a bill-line-edits.json row" % (site, text))

    def test_b_s1_last_line_verbatim_in_tunnel_rgb_fallback(self):
        start = unique_index(self.work, lambda s: S1_ANCHOR in s, S1_ANCHOR)
        end = statement_end(self.work, start)
        stmt = self.work[start:end + 1]
        self.assertEqual(stmt[-1], self.bill["s1"],
                         "S1: the tunnelRgbFallback statement must end with Bill's last line, byte-identical")
        cont = self.bill["s1_continuation"]
        self.assertEqual(stmt[-len(cont):], cont,
                         "S1: Bill's continuation lines must close the statement verbatim (VP-V term first)")
        self.assertTrue(any(S1_VPV_TERM in ln for ln in stmt[:-len(cont)]),
                        "S1: the VP-V %s term must stay in the statement, before Bill's lines" % S1_VPV_TERM)

    def test_b_s3_bill_else_if_verbatim_after_native_planar_block(self):
        after, _ = s3_site(self.work)
        stop = next_index(self.work, lambda s: s.strip() == S3_NEXT_IF, S3_NEXT_IF, after)
        hits = [i for i in range(after, stop) if self.work[i] == self.bill["s3"]]
        self.assertEqual(len(hits), 1, "S3: Bill's line %r must appear once, byte-identical, between the "
                                       "nativePlanarUpload block and %s" % (self.bill["s3"], S3_NEXT_IF))

    def test_b_s8_line_verbatim_in_prefill_target_locked(self):
        fn = unique_index(self.work, lambda s: S8_ANCHOR in s, S8_ANCHOR)
        body = self.work[fn:block_end(self.work, fn) + 1]
        self.assertIn(self.bill["s8"], body, "S8: Bill's ClampDesiredDepthToCapacity( line must be byte-identical "
                                             "(no trailing tag) in PrefillTargetLocked")
        self.assertTrue(any(S8_VPV_CALL in ln for ln in body), "S8: the VP-V resolver call must stay")

    # ---- (c) the S3 A1 shape ----
    def test_c_s3_vpv_branch_precedes_bill_and_no_else_follows(self):
        after, _ = s3_site(self.work)
        stop = next_index(self.work, lambda s: s.strip() == S3_NEXT_IF, S3_NEXT_IF, after)
        hits = [i for i in range(after, stop) if self.work[i] == self.bill["s3"]]
        self.assertEqual(len(hits), 1, "S3: Bill's else-if must be back verbatim")
        bill_at = hits[0]
        branch = self.work[after:bill_at]
        self.assertTrue(branch, "S3: a VP-V branch must precede Bill's else-if")
        self.assertTrue(branch[0].strip().startswith("else if"),
                        "S3: the VP-V branch chains on the nativePlanarUpload if: %r" % branch[0])
        joined = " ".join(code_only(ln) for ln in branch)
        self.assertIn(S3_VPV_CALL, joined, "S3: the VP-V branch calls %s" % S3_VPV_CALL)
        # PrepareRawPayload still runs only under Bill's own condition: Bill's else-if condition guards the VP-V call.
        bill_cond = self.bill["s3"].strip()[len("else if"):].strip()
        self.assertTrue(bill_cond.startswith("(") and bill_cond.endswith(")"), bill_cond)
        inner = bill_cond[1:-1].strip()
        self.assertIn(inner, joined, "S3: the VP-V branch is guarded by Bill's condition %r" % inner)
        self.assertLess(joined.index(inner), joined.index(S3_VPV_CALL),
                        "S3: Bill's condition is evaluated before %s (short-circuit)" % S3_VPV_CALL)
        for ln in branch:
            self.assertIn(HOOK_TAG, ln, "S3: every VP-V line is marked: %r" % ln)
        # Bill's block follows unchanged, and nothing chains an else onto it before the next statement.
        end = block_end(self.work, bill_at)
        self.assertLess(end, stop, "S3: Bill's block closes before %s" % S3_NEXT_IF)
        bill_end = block_end(self.bill["bill"], self.bill["s3_index"])
        self.assertEqual(self.work[bill_at:end + 1], self.bill["bill"][self.bill["s3_index"]:bill_end + 1],
                         "S3: Bill's else-if block must be byte-identical to Bill's")
        depth = 0
        for i in range(end + 1, stop):
            code = code_only(self.work[i]).strip()
            if depth == 0 and code.startswith("else"):
                self.fail("S3: an else at line %d chains onto Bill's block (control flow changed)" % (i + 1))
            depth += code.count("{") - code.count("}")


class FixtureNegativeControl(unittest.TestCase):
    """(d) Bill's LVR.cpp as the base commit; the tip carries one S3 form; the checker judges it."""

    @classmethod
    def setUpClass(cls):
        cls.bill_text = git_text(BILL_BASE, LVR)
        cls.bill = lines_of(cls.bill_text)
        cls.s3_at, cls.close = s3_site(cls.bill)
        cls.s3_line = cls.bill[cls.s3_at]

    def setUp(self):
        self.assertTrue(os.path.isfile(SCRIPT), "tools/check_bill_lines_kept.py is missing")
        self.dir = tempfile.mkdtemp(prefix="vp-bill2-fix-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.git("init", "-q")
        self.git("config", "user.email", "t@example.com")
        self.git("config", "user.name", "t")
        self.git("config", "core.autocrlf", "false")
        self.write_lvr(self.bill)
        self.base = self.commit("bill base")

    def git(self, *args):
        done = subprocess.run(["git", *args], cwd=self.dir, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def write(self, rel, text):
        path = os.path.join(self.dir, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)

    def write_lvr(self, lines):
        self.write(LVR, "\n".join(lines))

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", message)
        return self.git("rev-parse", "HEAD")

    def tip(self, lines, entries=()):
        self.write_lvr(lines)
        self.write(REGISTER, json.dumps({"schema": 1, "entries": list(entries)}, indent=1) + "\n")
        self.commit("tip")
        return run_checker(self.dir, base=self.base)

    def old_wrap(self):
        """Bill's file with only S3 replaced by its 7b8889fdb in-place wrap (hook lines read from git)."""
        old = lines_of(git_text(OLD_WRAP_REV, LVR))
        after, _ = s3_site(old)
        brace = next(i for i in range(after, len(old)) if code_only(old[i]).strip() == "{")
        wrap = old[after:brace]
        self.assertTrue(wrap and S3_VPV_CALL in " ".join(wrap), "the 7b8889fdb S3 wrap calls %s" % S3_VPV_CALL)
        self.assertNotIn(self.s3_line, wrap, "at 7b8889fdb Bill's else-if is edited in place")
        return self.bill[:self.s3_at] + wrap + self.bill[self.s3_at + 1:]

    def a1_form(self):
        """Bill's file with only the working tree's VP-V S3 branch inserted before Bill's untouched else-if."""
        work = working_lines()
        after, _ = s3_site(work)
        stop = next_index(work, lambda s: s.strip() == S3_NEXT_IF, S3_NEXT_IF, after)
        hits = [i for i in range(after, stop) if work[i] == self.s3_line]
        self.assertEqual(len(hits), 1, "the working tree must hold Bill's S3 line verbatim (P-BILL-2 not applied)")
        branch = work[after:hits[0]]
        self.assertTrue(branch, "the working tree must hold a VP-V branch before Bill's S3 line")
        return self.bill[:self.s3_at] + branch + self.bill[self.s3_at:]

    def row(self, text):
        return {"file": LVR, "base_line": text, "reason": "fixture in-place wrap", "approval": "fixture-approval-1"}

    def test_d_untouched_bill_passes(self):
        code, out = self.tip(self.bill)
        self.assertEqual(code, 0, "control: the untouched Bill file passes\n" + out)

    def test_d_old_in_place_wrap_fails_unregistered(self):
        code, out = self.tip(self.old_wrap())
        self.assertEqual(code, 1, "S3 re-wrapped as at 7b8889fdb must fail the drift guard\n" + out)
        self.assertIn("UNREGISTERED edit of Bill line %s:%d: %s" % (LVR, self.s3_at + 1, self.s3_line.strip()), out)

    def test_d_old_in_place_wrap_passes_only_with_its_row(self):
        # Why the base tree passes: the in-place wrap is covered by the register row P-BILL-2 deletes.
        code, out = self.tip(self.old_wrap(), [self.row(self.s3_line)])
        self.assertEqual(code, 0, "control: the old wrap with its register row passes\n" + out)

    def test_d_a1_form_passes_without_a_row(self):
        code, out = self.tip(self.a1_form())
        self.assertEqual(code, 0, "the working tree's S3 form keeps Bill's line: a pure addition, no row needed\n" + out)

    def test_d_a1_form_with_stale_row_fails(self):
        # A row left behind for the restored line is STALE: the register edit is part of the contract.
        code, out = self.tip(self.a1_form(), [self.row(self.s3_line)])
        self.assertEqual(code, 1, "a leftover row for a restored line must fail as stale\n" + out)
        self.assertIn("STALE register row", out)


if __name__ == "__main__":
    unittest.main()
