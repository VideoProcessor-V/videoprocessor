# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""C3 (P6-SID-GATE): VP_SID_EVALUATION_BUILD must reach the test project only.

SidGates.h honours gated features given at CONSTRUCTION only when VP_SID_EVALUATION_BUILD is defined ("the test / replay
project defines VP_SID_EVALUATION_BUILD; the renderer, Lib and GUI projects do not"). SidFixTests::M3 can only exercise the
evaluation side (it runs inside the test DLL), so this suite checks the build files: the define may appear in exactly one
MSBuild file, the test project's auto-imported items props (Vpv.Directory.Build.targets section 7 imports
$(MSBuildProjectName).items.props), and no product project (renderer, renderer beta, Lib, GUI) or shared build file names it.
"""
import os
import re
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEFINE = "VP_SID_EVALUATION_BUILD"
BUILD_EXT = (".vcxproj", ".props", ".targets")
ALLOWED = "src/VP-V/build/VideoProcessor-Test.vcxproj.items.props"
TEST_PROJECT = "src/VideoProcessor-Test/VideoProcessor-Test.vcxproj.vcxproj"
# The product binaries (VideoProcessor.exe + the renderer pair, AGENTS.md "Deployment") and their auto-imported items props.
PRODUCT_PROJECTS = (
    "src/VideoProcessor-VPRenderer/VideoProcessor-VPRenderer.vcxproj",
    "src/VideoProcessor-VPRenderer/VideoProcessor-VPRendererBeta.vcxproj",
    "src/VideoProcessor-Lib/VideoProcessor-Lib.vcxproj",
    "src/VideoProcessor-GUI/VideoProcessor-GUI.vcxproj",
)
ITEMS_DIR = "src/VP-V/build"
SKIP_DIRS = {".git", "x64", "Win32", "Debug", "Release", "obj", "bin", "packages", "__pycache__", "testclips"}


def build_files(root):
    """Tracked MSBuild files (git ls-files); a plain walk when the tree is not a git checkout (fixtures)."""
    try:
        out = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True, check=True).stdout
        names = [n for n in out.decode("utf-8").split("\0") if n]
        if names:
            return sorted(n for n in names if n.lower().endswith(BUILD_EXT))
    except (OSError, subprocess.CalledProcessError):
        pass
    found = []
    for d, dirs, files in os.walk(root):
        dirs[:] = [x for x in dirs if x not in SKIP_DIRS]
        for f in files:
            if f.lower().endswith(BUILD_EXT):
                found.append(os.path.relpath(os.path.join(d, f), root).replace(os.sep, "/"))
    return sorted(found)


def read(root, rel):
    with open(os.path.join(root, *rel.split("/")), encoding="utf-8-sig", errors="replace") as f:
        return f.read()


def items_props_for(project_rel):
    """The items props Vpv.Directory.Build.targets auto-imports: $(MSBuildProjectName) is the project file name without its
    last extension (VideoProcessor-Test.vcxproj.vcxproj -> VideoProcessor-Test.vcxproj)."""
    stem = os.path.splitext(os.path.basename(project_rel))[0]
    return ITEMS_DIR + "/" + stem + ".items.props"


def violations(root):
    """Every MSBuild file other than ALLOWED that names the define, plus any explicit import of ALLOWED (it must arrive only
    through the auto-import keyed on the test project's name)."""
    bad = []
    allowed_name = os.path.basename(ALLOWED)
    for rel in build_files(root):
        text = read(root, rel)
        if rel != ALLOWED and DEFINE in text:
            bad.append(rel + ": defines or names " + DEFINE)
        if rel != ALLOWED and re.search(r"<Import\b[^>]*" + re.escape(allowed_name), text):
            bad.append(rel + ": imports " + allowed_name)
    return bad


class SidEvaluationDefineTest(unittest.TestCase):
    def test_only_the_test_project_defines_the_evaluation_build(self):
        self.assertEqual([], violations(ROOT))

    def test_the_allowed_file_is_the_test_projects_items_props_and_defines_it(self):
        self.assertEqual(ALLOWED, items_props_for(TEST_PROJECT), "the define file is keyed to the test project name")
        self.assertIn(DEFINE, read(ROOT, ALLOWED), "the test project is the evaluation build (SidFixTests::M3 fixture)")

    def test_product_projects_and_their_items_props_do_not_define_it(self):
        checked = 0
        for proj in PRODUCT_PROJECTS:
            self.assertTrue(os.path.isfile(os.path.join(ROOT, *proj.split("/"))), proj + " exists")
            self.assertNotIn(DEFINE, read(ROOT, proj), proj)
            checked += 1
            props = items_props_for(proj)
            if os.path.isfile(os.path.join(ROOT, *props.split("/"))):
                self.assertNotIn(DEFINE, read(ROOT, props), props)
                checked += 1
        self.assertGreaterEqual(checked, len(PRODUCT_PROJECTS) + 1, "at least one product items props was read")

    def test_negative_control_a_product_props_with_the_define_is_reported(self):
        with tempfile.TemporaryDirectory() as td:
            def w(rel, text):
                p = os.path.join(td, *rel.split("/"))
                os.makedirs(os.path.dirname(p), exist_ok=True)
                with open(p, "w", encoding="utf-8") as f:
                    f.write(text)
            define = "<PreprocessorDefinitions>" + DEFINE + ";%(PreprocessorDefinitions)</PreprocessorDefinitions>"
            w(ALLOWED, "<Project>" + define + "</Project>")
            w(ITEMS_DIR + "/VideoProcessor-Lib.items.props", "<Project></Project>")
            self.assertEqual([], violations(td), "clean fixture: only the test items props defines it")
            w(ITEMS_DIR + "/VideoProcessor-Lib.items.props", "<Project>" + define + "</Project>")
            bad = violations(td)
            self.assertEqual(1, len(bad))
            self.assertIn("VideoProcessor-Lib.items.props", bad[0])
            w(ITEMS_DIR + "/VideoProcessor-Lib.items.props", "<Project><Import Project=\"VideoProcessor-Test.vcxproj.items.props\" /></Project>")
            bad = violations(td)
            self.assertEqual(1, len(bad), "an explicit import of the test items props is reported too")
            self.assertIn("imports", bad[0])


if __name__ == "__main__":
    unittest.main()
