# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""check_test_categories.py: the excluded Footage / Corpus / Bench categories (TQ-X2) and the unknown-attribute check."""
import contextlib
import importlib.util
import io
import os
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))


def _load(name):
    s = importlib.util.spec_from_file_location(name, os.path.join(_dir, name + ".py"))
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


C = _load("check_test_categories")
L = C.lib

SOURCE = r"""
TEST_CLASS(KindTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(TheTest)
		TEST_METHOD_ATTRIBUTE(L"Category", L"%s")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(TheTest) { }
};
"""


def run_checker(category, entries=()):
    """(rc, output) of check_test_categories.main on one synthetic test source carrying the category attribute."""
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "KindTests.cpp")
        with open(p, "w", encoding="utf-8") as f:
            f.write(SOURCE % category)
        real_sources, real_manifest, real_root = L.test_sources, L.load_manifest, L.repo_root
        L.repo_root = lambda: d   # relpath needs the source and the root on one drive
        L.test_sources = lambda _root: iter([p])
        L.load_manifest = lambda path=None: {"entries": list(entries)}
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                rc = C.main()
        finally:
            L.test_sources, L.load_manifest, L.repo_root = real_sources, real_manifest, real_root
        return rc, out.getvalue()


class DedicatedCategories(unittest.TestCase):
    def test_footage_corpus_and_bench_attributes_are_accepted(self):
        for kind in ("Footage", "Corpus", "Bench"):
            with self.subTest(kind=kind):
                rc, out = run_checker(kind)
                self.assertEqual(rc, 0, out)

    def test_unknown_attribute_category_fails(self):
        rc, out = run_checker("Footge")
        self.assertEqual(rc, 1)
        self.assertIn("unknown Category attribute Footge", out)

    def test_manifest_entry_of_a_dedicated_kind_is_known(self):
        entry = {"kind": "class", "value": "KindTests", "category": "Footage"}
        rc, out = run_checker("Footage", [entry])
        self.assertEqual(rc, 0, out)

    def test_attribute_and_manifest_disagreeing_on_exclusion_fails(self):
        entry = {"kind": "class", "value": "KindTests", "category": "Corpus"}
        rc, out = run_checker("Cpu", [entry])
        self.assertEqual(rc, 1)
        self.assertIn("disagrees with the manifest", out)

    def test_manifest_entry_with_an_unknown_category_fails(self):
        entry = {"kind": "class", "value": "KindTests", "category": "Benchmark"}
        rc, out = run_checker("Cpu", [entry])
        self.assertEqual(rc, 1)
        self.assertIn("unknown category Benchmark", out)

    def test_repository_manifest_passes(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = C.main()
        self.assertEqual(rc, 0, out.getvalue())


class MostSpecificEntryWins(unittest.TestCase):
    """TQ-RG-C4: a Slow methodPrefix inside a GpuWarp class is classified Slow whatever the manifest order."""

    CLASS_WARP = {"kind": "class", "value": "KindTests", "category": "GpuWarp"}
    PREFIX_SLOW = {"kind": "methodPrefix", "value": "TheTe", "category": "Slow"}
    METHOD_SLOW = {"kind": "method", "value": "KindTests::TheTest", "category": "Slow"}

    def test_specific_entry_after_the_class_entry_is_not_shadowed(self):
        rc, out = run_checker("Slow", [self.CLASS_WARP, self.PREFIX_SLOW])
        self.assertEqual(rc, 0, out)

    def test_specific_entry_before_the_class_entry_is_not_shadowed(self):
        rc, out = run_checker("Slow", [self.PREFIX_SLOW, self.CLASS_WARP])
        self.assertEqual(rc, 0, out)

    def test_a_method_entry_beats_a_prefix_entry_in_either_order(self):
        for order in ([self.PREFIX_SLOW, self.METHOD_SLOW, self.CLASS_WARP], [self.CLASS_WARP, self.METHOD_SLOW, self.PREFIX_SLOW]):
            rc, out = run_checker("Slow", order)
            self.assertEqual(rc, 0, out)

    def test_the_class_entry_alone_still_disagrees_with_a_slow_attribute(self):
        # With no more specific entry the class entry (GpuWarp, not excluded) is the classification: the old check holds.
        rc, out = run_checker("Slow", [self.CLASS_WARP])
        self.assertEqual(rc, 1)
        self.assertIn("disagrees with the manifest", out)

    def test_best_entry_ranks_by_kind_then_prefix_length(self):
        entries = [{"kind": "classPrefix", "value": "Kind", "category": "A"}, self.CLASS_WARP,
                   {"kind": "methodPrefix", "value": "The", "category": "B"}, self.PREFIX_SLOW]
        self.assertEqual(L.best_entry(entries, "KindTests", "TheTest")["value"], "TheTe")
        self.assertEqual(L.best_entry(entries, "KindTests", "Other")["value"], "KindTests")
        self.assertIsNone(L.best_entry(entries, "Unrelated", "Other"))


class GpuPatternsReadCodeOfTheMethodOnly(unittest.TestCase):
    """B3 11-29: a GPU pattern counts only in code (and literals) of the method's own body. Before, the body ran to the
    next test macro over unblanked text, so the next test's header comment or a namespace-level GPU helper after the
    class marked a CPU method as a GPU test (three self-issued Cpu rows: AmbientSdrLift, CrossfadeMix, DitherNeed)."""

    SRC = r"""
TEST_CLASS(PlainTests)
{
public:
	TEST_METHOD(CpuBeforeAComment)
	{
		int braces = 0; { ++braces; }   // a nested block, and a "}" in a string: "}"
	}
	// ---- GPU (WARP unless VP_TEST_GPU=hardware): the next test renders on a TestDeviceParams device ----
	TEST_METHOD(CpuLastInTheClass)
	{
		Assert::IsTrue(true);
	}
};
namespace
{
	void Helper() { TargetLutGpuFixture fixture; }
}
TEST_CLASS(OtherTests)
{
public:
	TEST_METHOD(ReadsTheEnvironment)
	{
		const char* v = std::getenv("VP_TEST_GPU");
	}
	TEST_METHOD(MakesADevice)
	{
		pl_d3d11_create(log, &params);
	}
	/* VP_TEST_GPU in a block comment between bodies: not code */
	TEST_METHOD(CpuWithABlockComment)
	{
		/* TestDeviceParams */ int x = 0;
	}
};
"""

    def scan(self):
        return {t["method"]: t["gpu"] for t in L.scan_text(self.SRC)}

    def test_a_comment_after_the_body_does_not_make_the_method_gpu(self):
        self.assertFalse(self.scan()["CpuBeforeAComment"])

    def test_a_helper_after_the_class_does_not_make_the_last_method_gpu(self):
        self.assertFalse(self.scan()["CpuLastInTheClass"])

    def test_a_comment_inside_the_body_is_not_code(self):
        self.assertFalse(self.scan()["CpuWithABlockComment"])

    def test_negative_controls_code_and_literals_still_count(self):
        got = self.scan()
        self.assertTrue(got["ReadsTheEnvironment"], "a string literal naming VP_TEST_GPU is GPU use")
        self.assertTrue(got["MakesADevice"], "a device call in the body is GPU use")


if __name__ == "__main__":
    unittest.main()
