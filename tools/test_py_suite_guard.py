# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-RG-P2 guard (PY lane): every VP-V tools/**/test_*.py must import without SystemExit (or any exception) and define at
least one unittest.TestCase. Only the exact Bill-owned top-level exclusions (run_py_suites.EXCLUDED_TOP_LEVEL_TESTS:
the 9 Bill CLI scripts + upstream-stale Bill test_avx2_boundary.py superseded by test_vpv_avx2_kernel_set.py)
are skipped; any other manual script or library named test_* fails closed."""
import importlib.util
import os
import sys
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
SKIP_DIRS = {"__pycache__", "testclips", "td-cli", "3rdparty"}

_rps_spec = importlib.util.spec_from_file_location("run_py_suites", os.path.join(_dir, "run_py_suites.py"))
_rps = importlib.util.module_from_spec(_rps_spec)
_rps_spec.loader.exec_module(_rps)
BILL_CLI_SCRIPTS = _rps.BILL_CLI_SCRIPTS
EXCLUDED_TOP_LEVEL_TESTS = _rps.EXCLUDED_TOP_LEVEL_TESTS


def suite_files(root=_dir):
    out = []
    top = os.path.abspath(root)
    for base, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        excluded = EXCLUDED_TOP_LEVEL_TESTS if os.path.abspath(base) == top else frozenset()
        out.extend(
            os.path.join(base, f)
            for f in sorted(files)
            if f.startswith("test_") and f.endswith(".py") and f not in excluded
        )
    return out


def problem(path, index=0):
    """Why this test_*.py is not a suite (None when it imports cleanly and defines a TestCase)."""
    parent = os.path.dirname(os.path.abspath(path))
    added = parent not in sys.path
    if added:
        sys.path.insert(0, parent)
    try:
        spec = importlib.util.spec_from_file_location("guarded_suite_%d" % index, path)
        module = importlib.util.module_from_spec(spec)
        try:
            spec.loader.exec_module(module)
        except SystemExit as e:
            return "SystemExit(%r) at import (a script that parses arguments at import?)" % (e.code,)
        except BaseException as e:   # an import error is as fatal to discovery as a SystemExit
            return "%s at import: %s" % (type(e).__name__, e)
        cases = [v for v in vars(module).values()
                 if isinstance(v, type) and issubclass(v, unittest.TestCase) and v is not unittest.TestCase]
        return None if cases else "defines no unittest.TestCase"
    finally:
        if added and parent in sys.path:
            sys.path.remove(parent)


class EveryTestFileIsASuite(unittest.TestCase):
    def test_every_test_py_imports_and_defines_a_test_case(self):
        files = suite_files()
        self.assertGreaterEqual(len(files), 40)
        bad = []
        for i, path in enumerate(files):
            why = problem(path, i)
            if why:
                bad.append("%s: %s" % (os.path.relpath(path, _dir).replace("\\", "/"), why))
        self.assertEqual(bad, [], "\n".join(bad))

    def test_the_known_non_suites_are_renamed_out_of_test_star(self):
        files = suite_files()
        self.assertGreaterEqual(len(files), 40)
        top_names = _rps.suite_files(_rps.ROOT, "tools")
        self.assertGreaterEqual(len(top_names), 35)
        names = {os.path.basename(p) for p in files}
        self.assertNotIn("test_categories_lib.py", names)
        for bill in EXCLUDED_TOP_LEVEL_TESTS:
            self.assertNotIn(bill, top_names)
            self.assertNotIn(bill, names)
        for kept in ("test_vpv_libplacebo_variants.py", "test_check_test_categories.py",
                     "test_check_module_manifests.py", "test_check_pure_move.py"):
            self.assertIn(kept, names)


class GuardLogic(unittest.TestCase):
    def _problem(self, text):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "test_x.py")
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
            return problem(path, 999)

    def test_a_clean_suite_has_no_problem(self):
        self.assertIsNone(self._problem("import unittest\nclass T(unittest.TestCase):\n    def test_a(self): pass\n"))

    def test_a_subclass_of_an_imported_case_counts(self):
        self.assertIsNone(self._problem("from unittest import TestCase\nclass T(TestCase): pass\n"))

    def test_argparse_at_import_is_a_problem(self):
        why = self._problem("import argparse\np = argparse.ArgumentParser()\np.add_argument('--video', required=True)\n"
                            "p.parse_args(['--none'])\n")
        self.assertIn("SystemExit", why)

    def test_a_file_without_a_test_case_is_a_problem(self):
        self.assertEqual(self._problem("def test_loose(): pass\n"), "defines no unittest.TestCase")
        self.assertEqual(self._problem("import unittest\nTestCase = unittest.TestCase\n"), "defines no unittest.TestCase")

    def test_an_import_error_is_a_problem(self):
        self.assertIn("ModuleNotFoundError", self._problem("import no_such_module_anywhere\n"))

    def test_bill_cli_exclusion_is_top_level_only_and_unlisted_crash_is_caught(self):
        with tempfile.TemporaryDirectory() as d:
            sub = os.path.join(d, "sub")
            os.makedirs(sub)
            with open(os.path.join(d, "test_subtitle_recording.py"), "w", encoding="utf-8") as f:
                f.write("import sys; sys.exit(2)\n")
            with open(os.path.join(sub, "test_subtitle_recording.py"), "w", encoding="utf-8") as f:
                f.write("import sys; sys.exit(2)\n")
            with open(os.path.join(d, "test_unlisted_crash.py"), "w", encoding="utf-8") as f:
                f.write("import sys; sys.exit(2)\n")
            rels = [os.path.relpath(p, d).replace("\\", "/") for p in suite_files(d)]
            self.assertNotIn("test_subtitle_recording.py", rels)
            self.assertIn("sub/test_subtitle_recording.py", rels)
            self.assertIn("test_unlisted_crash.py", rels)
            self.assertIn("SystemExit", problem(os.path.join(d, "test_unlisted_crash.py"), 998))


class ExclusionsNameRealFiles(unittest.TestCase):
    """SW-TOOLS S07 P7: an exclusion naming no file is dead, and it would silently exempt a future file of that name from the
    PY lane. Base lists test_libplacebo_variants.py, which is not in tools/ (the live suite is test_vpv_libplacebo_variants.py)."""

    def test_every_excluded_top_level_test_exists_in_tools(self):
        missing = sorted(n for n in EXCLUDED_TOP_LEVEL_TESTS if not os.path.isfile(os.path.join(_dir, n)))
        self.assertEqual(missing, [])

    def test_negative_control_the_live_libplacebo_suite_is_not_excluded(self):
        self.assertTrue(os.path.isfile(os.path.join(_dir, "test_vpv_libplacebo_variants.py")))
        self.assertNotIn("test_vpv_libplacebo_variants.py", EXCLUDED_TOP_LEVEL_TESTS)


if __name__ == "__main__":
    unittest.main()
