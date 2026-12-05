# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TQ-RG-X3: check_bespoke_skips.py flags a test that logs a skip and returns with no SKIP-<KIND> marker."""
import contextlib
import importlib.util
import io
import json
import os
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))


def _load(name):
    s = importlib.util.spec_from_file_location(name, os.path.join(_dir, name + ".py"))
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


B = _load("check_bespoke_skips")
RC = _load("run_compliance")

HEAD = "TEST_CLASS(KindTests)\n{\npublic:\n\tTEST_METHOD(TheTest)\n\t{\n"
TAIL = "\t}\n};\n"


def hits(body):
    return B.scan_text("a/KindTests.cpp", HEAD + body + TAIL)


class Detection(unittest.TestCase):
    def test_a_logged_skip_followed_by_return_is_a_hit_in_each_house_shape(self):
        shapes = [
            'if (!x) { Logger::WriteMessage("clip missing: skipped\\n"); return; }\n',
            'if (!x) { Logger::WriteMessage(L"Native replay diagnostic skipped: no file."); return; }\n',
            'if (!x)\n{\n\tLogger::WriteMessage("optical flow engine unavailable: not run\\n");\n\treturn;\n}\n',
            'if (!x)\n{\n\tLogger::WriteMessage("TemporalDetailGpuTiming: VP_TEST_GPU=hardware only; nothing run");\n\treturn;\n}\n',
            'for (;;) { if (!x) { Logger::WriteMessage((std::string(n) + ": no clip, skipped\\n").c_str()); continue; } }\n',
            'Logger::WriteMessage("IntentWalkBenchmark skipped (set VP_TEST_BENCH=1)");\nreturn;\n',
        ]
        for body in shapes:
            with self.subTest(body=body):
                found = hits(body)
                self.assertEqual(len(found), 1, found)
                self.assertEqual(found[0]["file"], "a/KindTests.cpp::KindTests::TheTest")

    def test_a_skip_marker_is_not_a_hit(self):
        for marker in ("SKIP-NO-FOOTAGE", "SKIP-NO-CORPUS", "SKIP-OPT-IN", "SKIP-NO-GPU", "SKIP-NO-HARDWARE"):
            with self.subTest(marker=marker):
                self.assertEqual(hits('if (!x) { Logger::WriteMessage("%s TheTest: skipped\\n"); return; }\n' % marker), [])

    def test_a_log_that_does_not_bail_is_not_a_hit(self):
        self.assertEqual(hits('Logger::WriteMessage("3 reels run, 1 skipped");\nAssert::IsTrue(ok);\n'), [])
        self.assertEqual(hits('Logger::WriteMessage("skipped the slow part");\nRunTheRest();\nreturn;\n'), [])

    def test_a_log_without_skip_words_is_not_a_hit(self):
        self.assertEqual(hits('Logger::WriteMessage("walk 12.5 ms");\nreturn;\n'), [])

    def test_comments_and_strings_are_not_hits(self):
        self.assertEqual(hits('// Logger::WriteMessage("x skipped"); return;\n'), [])
        self.assertEqual(hits('/* Logger::WriteMessage("x skipped"); return; */\n'), [])
        self.assertEqual(hits('const char* s = "Logger::WriteMessage(\\"x skipped\\"); return;";\n'), [])

    def test_a_hit_outside_a_test_method_is_keyed_to_the_file(self):
        text = 'static void Helper()\n{\n\tLogger::WriteMessage("x skipped"); return;\n}\n' + HEAD + TAIL
        found = B.scan_text("a/KindTests.cpp", text)
        self.assertEqual([h["file"] for h in found], ["a/KindTests.cpp::<file>"])
        self.assertEqual(found[0]["line"], 3)

    def test_the_selftest_passes(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(B.main(["--selftest"]), 0)

    def test_fork_only_or_return_flagged_outside_beta_tests(self):
        body = 'VP_FORK_ONLY_PL0004_OR_RETURN(L"Ns::KindTests::TheTest");\n'
        found = B.scan_text("src/VP-V/tests/KindTests.cpp", HEAD + body + TAIL)
        self.assertEqual(len(found), 1, found)
        self.assertEqual(found[0]["file"], "src/VP-V/tests/KindTests.cpp::KindTests::TheTest")
        # Negative controls: BetaTests path is allowed; comments and #define lines are ignored.
        self.assertEqual(B.scan_text("src/VideoProcessor-BetaTests/KindTests.cpp", HEAD + body + TAIL), [])
        self.assertEqual(hits('// VP_FORK_ONLY_PL0004_OR_RETURN(L"commented");\n'), [])
        define_src = "#define VP_FORK_ONLY_PL0004_OR_RETURN(x) ((void)0)\n" + HEAD + TAIL
        self.assertEqual(B.scan_text("src/VP-V/tests/KindTests.cpp", define_src), [])

    def test_five_line_cleanup_window_and_not_available_or_pending_flagged(self):
        shapes = [
            'if (!x) {\n\tLogger::WriteMessage("feature not available\\n");\n\tstd::free(p);\n\treturn;\n}\n',
            'if (!x) {\n\tLogger::WriteMessage("PENDING hardware gate\\n");\n\tpl_tex_destroy(g, &t);\n\treturn;\n}\n',
            'if (!x) {\n\tLogger::WriteMessage("device skipped\\n");\n\tLogger::WriteMessage("cleanup\\n");\n\treturn;\n}\n',
        ]
        for body in shapes:
            with self.subTest(body=body):
                found = hits(body)
                self.assertEqual(len(found), 1, found)
        # Negative controls: marker exempts; work/Assert before return is not a bespoke skip.
        self.assertEqual(hits('if (!x) {\n\tLogger::WriteMessage("SKIP-NO-GPU not available\\n");\n\tstd::free(p);\n\treturn;\n}\n'), [])
        self.assertEqual(hits('Logger::WriteMessage("PENDING note");\nAssert::IsTrue(ok);\nreturn;\n'), [])

    def test_invented_skip_marker_and_log_wrappers_are_flagged_with_negative_controls(self):
        # B11 M3: arbitrary SKIP-[A-Z] strings are no longer exempt, and Log/LogLine/Suite::Log skip wrappers are caught.
        bad_shapes = [
            'if (!x) { Logger::WriteMessage("SKIP-INVENTED-TOKEN TheTest: skipped\\n"); return; }\n',
            'if (!x) { Logger::WriteMessage("SKIP-CUSTOM not run\\n"); return; }\n',
            'if (!x) { Log("SKIPPED: missing corpus\\n"); return; }\n',
            'if (!x) { LogLine("feature skipped\\n"); return; }\n',
            'if (!x) { Suite::Log("clip not available\\n"); return; }\n',
        ]
        for body in bad_shapes:
            with self.subTest(body=body):
                found = hits(body)
                self.assertEqual(len(found), 1, found)
                self.assertEqual(found[0]["file"], "a/KindTests.cpp::KindTests::TheTest")
        # Negative controls: known closed-list markers still pass, and Log(...) without bail is not a hit.
        # SW-TOOLS S07 P10: SKIP-FORK-ONLY-PL0004 is on the one shared list (tools/skip_markers.json) that the chain gate
        # classifies as not run, so a logged PL0004 marker is no longer a bespoke skip here. The VP_FORK_ONLY_*_OR_RETURN
        # macro outside the Beta tests stays flagged (test_fork_only_or_return_flagged_outside_beta_tests).
        for known in ("SKIP-NO-PQ-OUTPUT", "SKIP-NO-DISPLAY-TIMING", "SKIP-PARKED-NETS", "SKIP-NO-BASELINE",
                      "SKIP-FORK-ONLY-PL0004"):
            with self.subTest(known=known):
                self.assertEqual(hits('if (!x) { Logger::WriteMessage("%s TheTest: skipped\\n"); return; }\n' % known), [])
        self.assertEqual(hits('Log("3 reels run, 1 skipped\\n");\nAssert::IsTrue(ok);\n'), [])


class SharedSkipMarkerList(unittest.TestCase):
    """SW-TOOLS S07 P10: KNOWN_SKIP_MARKERS was a second copy of the chain gate's marker lists and lacked
    SKIP-FORK-ONLY-PL0004 and SKIP-SOAK-OPT-IN, so a test logging either marker before a return was flagged here while the
    gate accepted it. Contract: both tools read tools/skip_markers.json ({"markers": [{"name": ..., "meaning": ...}]})."""

    MARKER_FILE = os.path.join(_dir, "skip_markers.json")
    MARKED = 'if (!x) { Logger::WriteMessage("%s TheTest: skipped\\n"); return; }\n'

    @classmethod
    def listed(cls):
        with open(cls.MARKER_FILE, encoding="utf-8") as f:
            return json.load(f)

    def test_every_listed_marker_is_accepted(self):
        names = [entry["name"] for entry in self.listed()["markers"]]
        for name in ("SKIP-FORK-ONLY-PL0004", "SKIP-SOAK-OPT-IN"):
            self.assertIn(name, names)
        for name in names:
            with self.subTest(marker=name):
                self.assertEqual(hits(self.MARKED % name), [])

    def test_an_unlisted_marker_is_a_hit(self):
        names = [entry["name"] for entry in self.listed()["markers"]]
        self.assertNotIn("SKIP-NOT-IN-THE-LIST", names)
        found = hits(self.MARKED % "SKIP-NOT-IN-THE-LIST")
        self.assertEqual([h["file"] for h in found], ["a/KindTests.cpp::KindTests::TheTest"])

    def test_the_checker_takes_its_list_from_the_marker_file(self):
        # The checker and its two helper modules copied next to an edited copy of the list: a marker added only to the
        # file is accepted, a marker removed only from the file is a hit. A hard-coded second list would ignore both.
        import shutil

        data = self.listed()
        data["markers"] = [e for e in data["markers"] if e["name"] != "SKIP-NO-FOOTAGE"]
        data["markers"].append({"name": "SKIP-ZZ-PROBE-ONLY", "meaning": "test-only marker (SW-TOOLS shared-list probe)"})
        with tempfile.TemporaryDirectory(prefix="sw-tools-bespoke-") as root:
            tools = os.path.join(root, "tools")
            os.makedirs(tools)
            for name in ("check_bespoke_skips.py", "categories_lib.py", "compliance_lib.py"):
                shutil.copy2(os.path.join(_dir, name), tools)
            with open(os.path.join(tools, "skip_markers.json"), "w", encoding="utf-8", newline="\n") as f:
                json.dump(data, f, indent=2)
            spec = importlib.util.spec_from_file_location("check_bespoke_skips_probe", os.path.join(tools, "check_bespoke_skips.py"))
            probe = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(probe)
            text = HEAD + self.MARKED % "SKIP-ZZ-PROBE-ONLY" + TAIL
            self.assertEqual(probe.scan_text("a/KindTests.cpp", text), [])
            text = HEAD + self.MARKED % "SKIP-NO-FOOTAGE" + TAIL
            self.assertEqual(len(probe.scan_text("a/KindTests.cpp", text)), 1)
            # Negative control: the real list still accepts SKIP-NO-FOOTAGE.
            self.assertEqual(hits(self.MARKED % "SKIP-NO-FOOTAGE"), [])


class Ratchet(unittest.TestCase):
    """The per-method ceilings against a baseline: a new hit fails, a lower count passes, an unlisted method has ceiling 0."""

    def _root(self, body):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        src = os.path.join(d.name, "src", "t")
        os.makedirs(src)
        with open(os.path.join(src, "KindTests.cpp"), "w", encoding="utf-8") as f:
            f.write(HEAD + body + TAIL)
        return d.name

    def _run(self, root, baseline, *extra):
        path = os.path.join(root, "baseline.json")
        if baseline is not None:
            with open(path, "w", encoding="utf-8") as f:
                json.dump({"total": sum(baseline.values()), "files": baseline, "classes": {}}, f)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = B.main(["--root", root, "--baseline", path, *extra])
        return rc, out.getvalue()

    BAD = 'if (!x) { Logger::WriteMessage("clip missing: skipped\\n"); return; }\n'
    KEY = "src/t/KindTests.cpp::KindTests::TheTest"

    def test_an_unlisted_hit_fails(self):
        rc, out = self._run(self._root(self.BAD), {})
        self.assertEqual(rc, 1, out)
        self.assertIn("GREW " + self.KEY, out)

    def test_a_listed_hit_passes_and_a_marker_version_passes_with_a_lower_count(self):
        self.assertEqual(self._run(self._root(self.BAD), {self.KEY: 1})[0], 0)
        good = 'if (!x) { Logger::WriteMessage("SKIP-NO-FOOTAGE TheTest: skipped\\n"); return; }\n'
        rc, out = self._run(self._root(good), {self.KEY: 1})
        self.assertEqual(rc, 0, out)
        self.assertIn("shrunk files 1", out)

    def test_a_second_hit_in_a_listed_method_fails(self):
        rc, out = self._run(self._root(self.BAD + self.BAD), {self.KEY: 1})
        self.assertEqual(rc, 1, out)
        self.assertIn("2 > ceiling 1", out)

    def test_write_baseline_refuses_to_grow_and_a_missing_baseline_is_an_error(self):
        root = self._root(self.BAD + self.BAD)
        rc, out = self._run(root, {self.KEY: 1}, "--write-baseline")
        self.assertEqual(rc, 1, out)
        self.assertIn("refusing to write a baseline that grew", out)
        self.assertEqual(self._run(self._root(self.BAD), None)[0], 2)


class Repository(unittest.TestCase):
    def test_the_repository_is_within_its_baseline(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = B.main([])
        self.assertEqual(rc, 0, out.getvalue())

    def test_the_baseline_lists_the_known_rows_and_is_not_empty(self):
        with open(os.path.join(_dir, "bespoke-skips-baseline.json"), encoding="utf-8") as f:
            base = json.load(f)
        self.assertGreater(base["total"], 0)
        self.assertEqual(base["total"], sum(base["files"].values()))
        for key in base["files"]:
            self.assertEqual(key.count("::"), 2, key)

    def test_the_checker_is_registered_in_run_compliance(self):
        names = {t[0]: t[1] for t in RC.TOOLS}
        self.assertEqual(names.get("bespoke_skips"), "check_bespoke_skips.py")
        self.assertTrue(os.path.isfile(os.path.join(_dir, "check_bespoke_skips.py")))


if __name__ == "__main__":
    unittest.main()
