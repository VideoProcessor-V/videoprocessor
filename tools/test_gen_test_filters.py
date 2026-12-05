# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""RG-C1: the test-category scanner and the filter generator on a test-method wrapper macro.

A #define whose body declares TEST_METHOD(NAME) must not register a test named NAME (vstest's Name~ is a
case-insensitive substring match: Name!~NAME dropped every CPU test whose name contains "name"). Its
invocations are the tests, with the body's Category attribute. An ALL-CAPS placeholder name fails loudly.
"""
import contextlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))


def _load(name):
    s = importlib.util.spec_from_file_location(name, os.path.join(_dir, name + ".py"))
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


G = _load("gen_test_filters")
L = G.lib   # the one scanner module the generator uses (its ScanError and test_sources)

MACRO_SOURCE = r"""
#define ROW_METHOD(NAME, CLIP, PART) \
	BEGIN_TEST_METHOD_ATTRIBUTE(NAME) \
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware") \
	END_TEST_METHOD_ATTRIBUTE() \
	TEST_METHOD(NAME) \
	{ \
		RunRow(#NAME, CLIP, PART); \
	}
#define PLAIN_CONSTANT 3

namespace Ns
{
	TEST_CLASS(RowTests)
	{
	public:
		ROW_METHOD(Row_Clip_Part1, "clip", (0, 1))
		ROW_METHOD(Row_Clip_Part2, "clip", 1)
		TEST_METHOD(FileNameFormatStaysCpu)
		{
		}
	};
}
"""


class MacroScan(unittest.TestCase):
    def test_define_body_is_not_a_test_and_invocations_are(self):
        tests = L.scan_text(MACRO_SOURCE)
        names = [t["method"] for t in tests]
        self.assertNotIn("NAME", names)
        self.assertEqual(names, ["Row_Clip_Part1", "Row_Clip_Part2", "FileNameFormatStaysCpu"])
        by = {t["method"]: t for t in tests}
        self.assertEqual(by["Row_Clip_Part1"]["category"], "GpuHardware")
        self.assertEqual(by["Row_Clip_Part2"]["category"], "GpuHardware")
        self.assertEqual(by["Row_Clip_Part1"]["cls"], "RowTests")
        self.assertIsNone(by["FileNameFormatStaysCpu"]["category"])

    def test_positions_survive_the_blanking(self):
        stripped, wrappers = L.strip_defines(MACRO_SOURCE)
        self.assertEqual(len(stripped), len(MACRO_SOURCE))
        self.assertEqual(stripped.count("\n"), MACRO_SOURCE.count("\n"))
        self.assertNotIn("TEST_METHOD(NAME)", stripped)
        self.assertEqual(set(wrappers), {"ROW_METHOD"})

    def test_placeholder_name_fails_loudly(self):
        with self.assertRaises(L.ScanError) as cm:
            L.scan_text("TEST_CLASS(C)\n{\n\tTEST_METHOD(NAME)\n\t{\n\t}\n};\n", "x/CTests.cpp")
        self.assertIn("NAME", str(cm.exception))

    def test_real_mixed_case_names_pass(self):
        tests = L.scan_text("TEST_CLASS(C)\n{\n\tTEST_METHOD(D8_Rate24_Part1)\n\t{\n\t}\n\tTEST_METHOD(OnAMenuEnd)\n\t{\n\t}\n};\n")
        self.assertEqual([t["method"] for t in tests], ["D8_Rate24_Part1", "OnAMenuEnd"])

    def test_comments_and_literals_add_no_test(self):
        # Gate SHOULD 1 (gate-A20C5-rgc1-10a31bff6.md): the macro search skips comments and string/char literals.
        src = MACRO_SOURCE.replace(
            "\t\tTEST_METHOD(FileNameFormatStaysCpu)",
            "\t\t// ROW_METHOD(Phantom_LineComment, \"clip\", 1)\n"
            "\t\t/* ROW_METHOD(Phantom_BlockComment, \"clip\", 1)\n\t\t   TEST_METHOD(Phantom_BlockMethod) */\n"
            "\t\tconst char* s = \"TEST_METHOD(Phantom_String) ROW_METHOD(Phantom_StringRow, x, 1)\";\n"
            "\t\tconst char* r = R\"x(TEST_METHOD(Phantom_Raw) \" ROW_METHOD(Phantom_RawRow, x, 1))x\";\n"
            "\t\tconst char q = '(';\n"
            "\t\tconst int big = 1'000'000;\n"
            "\t\tTEST_METHOD(FileNameFormatStaysCpu)")
        tests = L.scan_text(src)
        self.assertEqual([t["method"] for t in tests], ["Row_Clip_Part1", "Row_Clip_Part2", "FileNameFormatStaysCpu"])
        self.assertEqual({t["method"]: t["category"] for t in tests}["Row_Clip_Part1"], "GpuHardware")

    def test_blanking_keeps_length_and_line_breaks(self):
        src = "a // c(\nb /* x\ny */ \"s\\\"t\" 'c' 1'000 R\"d(q)\")d\" z"
        out = L.blank_comments_and_strings(src)
        self.assertEqual(len(out), len(src))
        self.assertEqual(out.count("\n"), src.count("\n"))
        self.assertEqual(out.split(), ["a", "b", "1'000", "z"])


class RepositoryFilters(unittest.TestCase):
    """The generated filters of the repository itself."""

    def test_no_placeholder_clause_and_the_d8_class_is_excluded_from_cpu(self):
        manifest = L.load_manifest()
        cpu = G.cpu_filter(manifest).split("&")
        gpu = G.gpu_filter(manifest).split("|")
        for clause in cpu + gpu:
            value = clause.split("~", 1)[-1].split("=", 1)[-1]
            self.assertFalse(clause.startswith(("Name~", "Name!~", "Name=", "Name!=")) and L.PLACEHOLDER_RE.match(value), clause)
        self.assertIn("FullyQualifiedName!~D8SceneJudgeAgreementTests", cpu)
        self.assertNotIn("FullyQualifiedName~D8SceneJudgeAgreementTests", gpu)
        self.assertIn("FullyQualifiedName~D8SceneJudgeAgreementTests", G.gpu_filter(manifest, ["Footage"]).split("|"))

    def test_the_thirteen_d8_rows_are_scanned_as_footage_only(self):
        path = os.path.join(L.repo_root(), "src", "VP-V", "modules", "repair", "texture_restore", "tests",
                            "D8SceneJudgeAgreementTests.cpp")
        rows = [t for t in L.scan_file(path) if t["cls"] == "D8SceneJudgeAgreementTests"]
        self.assertEqual(len(rows), 13)
        d8_rows = [t for t in rows if t["method"].startswith("D8_")]
        self.assertEqual(len(d8_rows), 13)
        self.assertTrue(all(t.get("categories") == ["Footage"] for t in d8_rows),
                        f"D8 rows must carry Footage only (no GpuHardware dual-tag): {[(t['method'], t.get('categories')) for t in d8_rows]}")

    def test_generator_exits_non_zero_on_a_placeholder(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "BadTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write("TEST_CLASS(Bad)\n{\n\tTEST_METHOD(NAME)\n\t{\n\t}\n};\n")
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                with self.assertRaises(L.ScanError), contextlib.redirect_stdout(io.StringIO()):
                    G.cpu_filter(L.load_manifest())
            finally:
                L.test_sources = real


DEDICATED_SOURCE = r"""
TEST_CLASS(FootageTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(NeedsRealClip)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(NeedsRealClip) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(NeedsCorpus)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(NeedsCorpus) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(TimesTheWalk)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(TimesTheWalk) { }
	TEST_METHOD(PlainCpuTest) { }
};
"""


class DedicatedJobCategories(unittest.TestCase):
    """TQ-X2: Footage, Corpus and Bench are excluded categories that run only in a dedicated job."""

    KINDS = ("Footage", "Corpus", "Bench")

    def test_each_kind_is_excluded_from_the_cpu_run_and_known(self):
        manifest = L.load_manifest()
        cpu = G.cpu_filter(manifest).split("&")
        for kind in self.KINDS:
            self.assertIn(kind, L.EXCLUDED_FROM_CPU)
            self.assertIn(kind, L.KNOWN_CATEGORIES)
            self.assertIn("Category!=" + kind, cpu)

    def test_no_kind_is_in_the_default_gpu_set_or_the_warp_set(self):
        manifest = L.load_manifest()
        gpu = G.gpu_filter(manifest).split("|")
        warp = G.gpuwarp_filter(manifest).split("|")
        for kind in self.KINDS:
            self.assertNotIn(kind, L.GPU_DEFAULT_EXCLUDED)
            self.assertNotIn("Category=" + kind, gpu)
            self.assertNotIn("Category=" + kind, warp)

    def test_each_kind_has_its_own_selection(self):
        manifest = L.load_manifest()
        for kind in self.KINDS:
            self.assertEqual(G.gpu_filter(manifest, [kind]).split("|")[-1], "Category=" + kind)

    def test_attribute_only_methods_are_listed_by_name_for_their_kind(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "FootageTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(DEDICATED_SOURCE)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                manifest = {"entries": []}
                cpu = G.cpu_filter(manifest).split("&")
                self.assertEqual(G.attribute_names(manifest, ["Footage"]), ["NeedsRealClip"])
                self.assertEqual(G.attribute_names(manifest, ["Corpus"]), ["NeedsCorpus"])
                self.assertEqual(G.attribute_names(manifest, ["Bench"]), ["TimesTheWalk"])
                for name in ("NeedsRealClip", "NeedsCorpus", "TimesTheWalk"):
                    self.assertIn("Name!=" + name, cpu)
                self.assertNotIn("Name!=PlainCpuTest", cpu)
                self.assertEqual(G.gpu_filter(manifest, ["Footage"]).split("|"), ["Name=NeedsRealClip", "Category=Footage"])
            finally:
                L.test_sources = real

    def test_job_env_requires_the_kind_and_opts_the_bench_in(self):
        self.assertEqual(L.JOB_ENV["Footage"], {"VP_TEST_REQUIRE_FOOTAGE": "1"})
        self.assertEqual(L.JOB_ENV["Corpus"], {"VP_TEST_REQUIRE_CORPUS": "1"})
        self.assertEqual(L.JOB_ENV["Bench"], {"VP_TEST_BENCH": "1", "VP_TEST_REQUIRE_BENCH": "1"})
        self.assertEqual(sorted(L.JOB_ENV), sorted(self.KINDS))

    def _run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        real = sys.argv
        sys.argv = ["gen_test_filters.py", *argv]
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                try:
                    rc = G.main()
                except SystemExit as e:
                    rc = e.code
        finally:
            sys.argv = real
        return rc, out.getvalue().strip(), err.getvalue()

    def test_cli_prints_the_job_env_and_rejects_other_categories(self):
        self.assertEqual(self._run_main("--job-env", "Footage"), (0, "VP_TEST_REQUIRE_FOOTAGE=1", ""))
        self.assertEqual(self._run_main("--job-env", "Bench")[:2], (0, "VP_TEST_BENCH=1;VP_TEST_REQUIRE_BENCH=1"))
        rc, _out, err = self._run_main("--job-env", "Slow")
        self.assertEqual(rc, 2)
        self.assertIn("--job-env takes", err)

    def test_cli_selects_a_kind_with_gpu_categories(self):
        rc, out, _err = self._run_main("--gpu", "--categories", "Corpus")
        self.assertEqual(rc, 0)
        self.assertIn("Category=Corpus", out.split("|"))
        self.assertNotIn("Category=GpuHardware", out.split("|"))

    def test_names_only_drops_every_category_term_for_a_queue_line(self):
        self.assertEqual(G.names_only("Name~A|Category=X|FullyQualifiedName~B", "|"), "Name~A|FullyQualifiedName~B")
        self.assertEqual(G.names_only("Name!~A&Category!=X&FullyQualifiedName!~B", "&"), "Name!~A&FullyQualifiedName!~B")
        self.assertEqual(G.names_only("Category=Footage", "|"), "")

    def test_cli_names_only_has_no_category_term_in_any_selection(self):
        for argv, sep in ((("--cpu",), "&"), (("--gpu",), "|"), (("--gpuwarp",), "|"), (("--gpu", "--categories", "Bench"), "|")):
            with self.subTest(argv=argv):
                rc, out, _err = self._run_main(*argv, "--names-only")
                self.assertEqual(rc, 0)
                self.assertTrue(out)
                self.assertFalse([t for t in out.split(sep) if t.startswith("Category")], out)
        # Native Bench class entries keep their name clause so a Bench queue line can be coverage-checked;
        # Beta-host-only ProducerThroughputBench never leaks into native VideoProcessor-Test.dll filters.
        bench_names = self._run_main("--gpu", "--categories", "Bench", "--names-only")[1]
        self.assertIn("FullyQualifiedName~LongPairBenchDumpTests", bench_names)
        self.assertNotIn("ProducerThroughputBench", bench_names)

    def test_cli_names_only_fails_when_the_category_leaves_no_name_clause(self):
        real_sources, real_manifest = L.test_sources, L.load_manifest
        L.test_sources = lambda _root: iter([])
        L.load_manifest = lambda path=None: {"entries": []}
        try:
            rc, out, err = self._run_main("--gpu", "--categories", "Footage", "--names-only")
            self.assertEqual((rc, out), (2, ""))
            self.assertIn("no name clause", err)
            rc, out, _err = self._run_main("--gpu", "--categories", "Footage")   # without the flag the Category term remains
            self.assertEqual((rc, out), (0, "Category=Footage"))
        finally:
            L.test_sources, L.load_manifest = real_sources, real_manifest


WARP_SOURCE = r"""
TEST_CLASS(WarpTests)
{
public:
	TEST_METHOD(RendersOnWarp) { }
	TEST_METHOD(SlowMatrixCombos) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(TimesOnTheAdapter)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(TimesOnTheAdapter) { }
};
"""


class WarpSelectionExcludesOtherCategories(unittest.TestCase):
    """TQ-RG-C4: a test of a GpuWarp class that is Slow or GpuHardware leaves the GpuWarp selection."""

    def _manifest(self, order):
        entries = {"class": {"kind": "class", "value": "WarpTests", "category": "GpuWarp"},
                   "slow": {"kind": "methodPrefix", "value": "SlowMatrix", "category": "Slow"}}
        return {"entries": [entries[k] for k in order]}

    def _warp(self, manifest):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "WarpTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(WARP_SOURCE)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                return G.gpuwarp_filter(manifest), G.gpu_filter(manifest, ["Slow"]), G.cpu_filter(manifest)
            finally:
                L.test_sources = real

    def test_slow_and_gpu_hardware_methods_leave_the_warp_selection_in_either_order(self):
        for order in (["class", "slow"], ["slow", "class"]):
            with self.subTest(order=order):
                warp, slow, _cpu = self._warp(self._manifest(order))
                clauses = warp.split("|")
                self.assertIn("FullyQualifiedName~WarpTests&FullyQualifiedName!~WarpTests::SlowMatrixCombos"
                              "&FullyQualifiedName!~WarpTests::TimesOnTheAdapter", clauses)
                self.assertNotIn("FullyQualifiedName~WarpTests", clauses)
                self.assertNotIn("FullyQualifiedName!~WarpTests::RendersOnWarp", warp)

    def test_the_slow_tier_still_selects_the_slow_method_and_the_cpu_run_keeps_the_warp_class(self):
        _warp, slow, cpu = self._warp(self._manifest(["class", "slow"]))
        self.assertIn("Name~SlowMatrix", slow.split("|"))
        self.assertIn("Name!~SlowMatrix", cpu.split("&"))
        self.assertNotIn("FullyQualifiedName!~WarpTests", cpu.split("&"))

    def test_a_class_with_nothing_shadowed_keeps_the_plain_clause(self):
        warp, _slow, _cpu = self._warp({"entries": [{"kind": "class", "value": "OtherTests", "category": "GpuWarp"}]})
        self.assertIn("FullyQualifiedName~OtherTests", warp.split("|"))

    def test_repository_matrix_leaves_the_warp_run_but_stays_in_the_slow_tier(self):
        manifest = L.load_manifest()
        warp = G.gpuwarp_filter(manifest).split("|")
        self.assertIn("FullyQualifiedName~WholeHookChainHookTests&"
                      "FullyQualifiedName!~WholeHookChainHookTests::EfficiencyStageCostsOnThisGpu&"
                      "FullyQualifiedName!~WholeHookChainHookTests::Stage12PassCostsAt4K&"
                      "FullyQualifiedName!~WholeHookChainHookTests::WholeHookChainCombinationMatrix", warp)
        self.assertNotIn("FullyQualifiedName~WholeHookChainHookTests", warp)
        self.assertIn("Name~WholeHookChainCombinationMatrix", G.gpu_filter(manifest, ["Slow"]).split("|"))


class ScanEveryTestClassFile(unittest.TestCase):
    """TQ-RG-C2 / MISS-1: the scan reads every .cpp that declares a TEST_CLASS, not only *Tests.cpp."""

    def _tree(self, files):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        for rel, text in files.items():
            path = os.path.join(d.name, "src", *rel.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
        return d.name

    def test_a_cpp_without_the_tests_suffix_is_scanned_when_it_has_a_test_class(self):
        root = self._tree({
            "a/FooBench.cpp": "TEST_CLASS(FooBench)\n{\n\tTEST_METHOD(Runs) { }\n};\n",
            "a/NotATest.cpp": "int main() { return 0; }\n",
            "a/CommentOnly.cpp": "// TEST_CLASS(Phantom) lives in another file\nint x;\n",
            "a/FooTests.cpp": "TEST_CLASS(FooTests)\n{\n\tTEST_METHOD(Also) { }\n};\n",
            "a/header.h": "TEST_CLASS(InAHeader)\n",
        })
        names = sorted(os.path.basename(p) for p in L.test_sources(root))
        self.assertEqual(names, ["CommentOnly.cpp", "FooBench.cpp", "FooTests.cpp"])
        scanned = [t["method"] for p in L.test_sources(root) for t in L.scan_file(p)]
        self.assertEqual(sorted(scanned), ["Also", "Runs"])   # the comment-only file adds no test

    def test_the_repository_bench_classes_are_scanned_and_registered(self):
        by_class = {}
        for path in L.test_sources(L.repo_root()):
            for t in L.scan_file(path):
                by_class.setdefault(t["cls"], []).append(t)
        for cls in ("LongPairBenchDumpTests", "GrainSplitV3CostBench", "GrainLevelShiftBench", "ProducerThroughputBench"):
            self.assertIn(cls, by_class)
        self.assertEqual(len(by_class["GrainLevelShiftBench"]), 3)
        self.assertEqual(by_class["ProducerThroughputBench"][0]["category"], "Bench")
        cpu = G.cpu_filter(L.load_manifest()).split("&")
        for clause in ("FullyQualifiedName!~LongPairBenchDumpTests", "FullyQualifiedName!~GrainSplitV3CostBench"):
            self.assertIn(clause, cpu)
        # Beta-host-only ProducerThroughputBench is scanned/registered for check_test_categories,
        # but excluded from native VideoProcessor-Test.dll filters so check_trx_coverage never fails closed.
        self.assertNotIn("FullyQualifiedName!~ProducerThroughputBench", cpu)
        # the CPU methods of GrainLevelShiftBench stay in the CPU run
        self.assertNotIn("FullyQualifiedName!~GrainLevelShiftBench", cpu)
        self.assertNotIn("FullyQualifiedName~GrainSplitV3CostBench", G.gpu_filter(L.load_manifest()).split("|"))
        bench = G.gpu_filter(L.load_manifest(), ["Bench"]).split("|")
        self.assertIn("FullyQualifiedName~LongPairBenchDumpTests", bench)
        self.assertIn("FullyQualifiedName~GrainSplitV3CostBench", bench)
        self.assertNotIn("FullyQualifiedName~ProducerThroughputBench", bench)


class ExactMatchAndFix2AdversarialTests(unittest.TestCase):
    """W23-4u (TQ-GENFILTER-EXACT & FIX-2): exact Name=/Name!= boundary and gpuwarp exclusion of Bench/Footage/Corpus."""

    @staticmethod
    def _matches_vstest_clause(clause, method_name):
        if clause.startswith("Name!="):
            return method_name.lower() != clause[len("Name!="):].lower()
        if clause.startswith("Name="):
            return method_name.lower() == clause[len("Name="):].lower()
        if clause.startswith("Name!~"):
            return clause[len("Name!~"):].lower() not in method_name.lower()
        if clause.startswith("Name~"):
            return clause[len("Name~"):].lower() in method_name.lower()
        return True

    def test_exact_name_exclusion_does_not_drop_prefix_sibling_with_substring_negative_control(self):
        src = r"""
TEST_CLASS(CostTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(GpuCostLine)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(GpuCostLine) { }
	TEST_METHOD(GpuCostLineCases) { }
};
"""
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "CostTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(src)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                manifest = {"entries": []}
                cpu = G.cpu_filter(manifest).split("&")
                bench = G.gpu_filter(manifest, ["Bench"]).split("|")
                self.assertIn("Name!=GpuCostLine", cpu)
                self.assertNotIn("Name!~GpuCostLine", cpu)
                self.assertIn("Name=GpuCostLine", bench)
                self.assertNotIn("Name~GpuCostLine", bench)

                # In-test negative control: naive substring Name!~GpuCostLine falsely drops sibling GpuCostLineCases!
                self.assertFalse(self._matches_vstest_clause("Name!~GpuCostLine", "GpuCostLineCases"),
                                 "Negative control failed: substring Name!~ must falsely drop prefix-matching sibling")
                self.assertTrue(self._matches_vstest_clause("Name~GpuCostLine", "GpuCostLineCases"),
                                "Negative control failed: substring Name~ must falsely select prefix-matching sibling")

                # Exact-match clause excludes GpuCostLine while keeping GpuCostLineCases in CPU run.
                cpu_name_clauses = [c for c in cpu if c.startswith("Name")]
                self.assertFalse(all(self._matches_vstest_clause(c, "GpuCostLine") for c in cpu_name_clauses))
                self.assertTrue(all(self._matches_vstest_clause(c, "GpuCostLineCases") for c in cpu_name_clauses))
            finally:
                L.test_sources = real

    def test_gpuwarp_filter_excludes_bench_footage_and_corpus_methods_in_warp_class(self):
        src = r"""
TEST_CLASS(WarpMixedTests)
{
public:
	TEST_METHOD(WarpPlain) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(WarpBench)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(WarpBench) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(WarpFootage)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(WarpFootage) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(WarpCorpus)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(WarpCorpus) { }
};
"""
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "WarpMixedTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(src)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                manifest = {"entries": [{"kind": "class", "value": "WarpMixedTests", "category": "GpuWarp"}]}
                warp_clauses = G.gpuwarp_filter(manifest).split("|")
                expected = ("FullyQualifiedName~WarpMixedTests"
                            "&FullyQualifiedName!~WarpMixedTests::WarpBench"
                            "&FullyQualifiedName!~WarpMixedTests::WarpCorpus"
                            "&FullyQualifiedName!~WarpMixedTests::WarpFootage")
                self.assertIn(expected, warp_clauses)
                self.assertNotIn("FullyQualifiedName~WarpMixedTests", warp_clauses)
                self.assertNotIn("WarpPlain", expected)
            finally:
                L.test_sources = real

    def test_repository_dedicated_lanes_and_fix2_corpus_exclusion(self):
        manifest = L.load_manifest()
        warp = G.gpuwarp_filter(manifest)
        self.assertIn("GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus", warp)
        self.assertIn("!~", warp)
        # Verify Bench, Footage, Corpus each have non-empty --names-only filters with zero Category terms.
        for kind in ("Bench", "Footage", "Corpus"):
            text = G.names_only(G.gpu_filter(manifest, [kind]), "|")
            self.assertTrue(text, kind)
            self.assertNotIn("Category=", text)


class PlanTestShardsExactExclusionTests(unittest.TestCase):
    """CT-B1: tools/ci/plan_test_shards.ps1 must handle Name!= exact-method clauses without crashing
    and must exclude ONLY the exact method name while keeping prefix/suffix sibling tests."""

    def test_plan_test_shards_handles_exact_name_excludes_and_keeps_siblings(self):
        # Verify the live repository CPU filter emits exact Name!=GpuCostLine (and NOT substring Name!~GpuCostLine).
        cpu_clauses = G.cpu_filter(L.load_manifest()).split("&")
        self.assertIn("Name!=GpuCostLine", cpu_clauses)
        self.assertNotIn("Name!~GpuCostLine", cpu_clauses)

        exact_excluded = "Ns::ShardPlanClass::GpuCostLine"
        case_excluded = "Ns::ShardPlanClass::gpucostline"
        prefix_sibling = "Ns::ShardPlanClass::GpuCostLineCases"
        suffix_sibling = "Ns::ShardPlanClass::PrefixGpuCostLine"
        class_excluded = "Ns::D8SceneJudgeAgreementTests::D8_Rate24_Part1"
        plain_a = "Ns::ShardPlanClass::PlainCpuA"
        plain_b = "Ns::ShardPlanOtherClass::PlainCpuB"

        # In-test negative control: naive substring matching on "GpuCostLine" falsely drops BOTH siblings!
        for sibling in (prefix_sibling, suffix_sibling):
            sibling_method = sibling.rsplit("::", 1)[-1]
            self.assertIn("gpucostline", sibling_method.lower(),
                          "Negative control failed: sibling must contain exact-excluded method as a substring")

        planner = os.path.join(_dir, "ci", "plan_test_shards.ps1")
        with tempfile.TemporaryDirectory() as d:
            test_list = os.path.join(d, "tests.txt")
            out_json = os.path.join(d, "shards.json")
            weights_json = os.path.join(d, "weights.json")
            with open(test_list, "w", encoding="utf-8") as fh:
                fh.write("\n".join([
                    exact_excluded,
                    case_excluded,
                    prefix_sibling,
                    suffix_sibling,
                    class_excluded,
                    plain_a,
                    plain_b,
                ]) + "\n")
            with open(weights_json, "w", encoding="utf-8") as fh:
                fh.write("{}\n")

            env = os.environ.copy()
            py_dir = os.path.dirname(os.path.abspath(sys.executable))
            env["PATH"] = py_dir + os.pathsep + env.get("PATH", "")
            proc = subprocess.run(
                [
                    "powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                    "-File", planner,
                    "-TestList", test_list,
                    "-Shards", "2",
                    "-OutFile", out_json,
                    "-Weights", weights_json,
                ],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
            )
            self.assertEqual(
                proc.returncode, 0,
                "plan_test_shards.ps1 crashed on Name!= clause (CT-B1):\nSTDOUT:\n%s\nSTDERR:\n%s" % (
                    proc.stdout, proc.stderr),
            )
            with open(out_json, "r", encoding="utf-8-sig") as fh:
                plan = json.load(fh)
            included = set(plan["includedTests"])
            excluded = set(plan["excludedTests"])

            # Exact method (case-insensitive, matching vstest Name= semantics) and FQN-excluded class are excluded.
            self.assertIn(exact_excluded, excluded)
            self.assertNotIn(exact_excluded, included)
            self.assertIn(case_excluded, excluded)
            self.assertNotIn(case_excluded, included)
            self.assertIn(class_excluded, excluded)
            self.assertNotIn(class_excluded, included)

            # Prefix and suffix siblings MUST remain included (exact Name!=, not substring Name!~).
            self.assertIn(prefix_sibling, included)
            self.assertNotIn(prefix_sibling, excluded)
            self.assertIn(suffix_sibling, included)
            self.assertNotIn(suffix_sibling, excluded)
            self.assertIn(plain_a, included)
            self.assertIn(plain_b, included)


class ExplicitTestsListGeneratorTests(unittest.TestCase):
    """B11 M5: --emit-tests-list produces an explicit /Tests: name list where GpuHardware/dedicated tests never leak."""

    SYNTH_SRC = r"""
TEST_CLASS(PureCpuClassTests)
{
public:
	TEST_METHOD(CpuPlainMethod) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(AttrHardwareMethod)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(AttrHardwareMethod) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(AttrFootageMethod)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(AttrFootageMethod) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(AttrBenchMethod)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(AttrBenchMethod) { }
};
TEST_CLASS(WarpClassTests)
{
public:
	TEST_METHOD(WarpGoodMethod) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(WarpShadowedHardware)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(WarpShadowedHardware) { }
};
TEST_CLASS(ManifestHardwareTests)
{
public:
	TEST_METHOD(ManifestHardwareMethod) { }
};
"""

    def test_gpu_hardware_and_dedicated_tests_never_appear_in_cpu_or_warp_explicit_lists(self):
        manifest = {
            "entries": [
                {"kind": "class", "value": "WarpClassTests", "category": "GpuWarp"},
                {"kind": "class", "value": "ManifestHardwareTests", "category": "GpuHardware"},
            ]
        }
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "ExplicitTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(self.SYNTH_SRC)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                cpu = G.explicit_tests_list(manifest, mode="cpu")
                warp = G.explicit_tests_list(manifest, mode="gpuwarp")
                gpu = G.explicit_tests_list(manifest, mode="gpu")
                footage = G.explicit_tests_list(manifest, mode="gpu", cats=["Footage"])

                self.assertEqual(cpu, ["PureCpuClassTests::CpuPlainMethod", "WarpClassTests::WarpGoodMethod"])
                self.assertEqual(warp, ["WarpClassTests::WarpGoodMethod"])
                # Negative controls: hardware and dedicated tests appear ONLY in their own lanes, never in cpu/warp.
                for forbidden in ("PureCpuClassTests::AttrHardwareMethod", "WarpClassTests::WarpShadowedHardware",
                                  "ManifestHardwareTests::ManifestHardwareMethod",
                                  "PureCpuClassTests::AttrFootageMethod", "PureCpuClassTests::AttrBenchMethod"):
                    self.assertNotIn(forbidden, cpu)
                    self.assertNotIn(forbidden, warp)
                self.assertEqual(gpu, ["ManifestHardwareTests::ManifestHardwareMethod",
                                       "PureCpuClassTests::AttrHardwareMethod",
                                       "WarpClassTests::WarpShadowedHardware"])
                self.assertEqual(footage, ["PureCpuClassTests::AttrFootageMethod"])
            finally:
                L.test_sources = real

    def test_explicit_tests_list_rejects_substring_collision_with_excluded_test(self):
        # Negative control (CRITICAL #2): if an included Class::Method is a case-insensitive substring of an
        # excluded test's Class::Method, explicit_tests_list MUST fail closed with ScanError.
        colliding = r"""
TEST_CLASS(CollisionTests)
{
public:
	TEST_METHOD(Run) { }
	BEGIN_TEST_METHOD_ATTRIBUTE(RunHardware)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RunHardware) { }
};
"""
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "CollisionTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(colliding)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                with self.assertRaises(L.ScanError) as cm:
                    G.explicit_tests_list({"entries": []}, mode="cpu")
                self.assertIn("CollisionTests::Run", str(cm.exception))
                self.assertIn("CollisionTests::RunHardware", str(cm.exception))
            finally:
                L.test_sources = real

    def test_beta_host_only_suite_is_excluded_from_native_filters_and_explicit_lists(self):
        # CRIT-2: ALL src/VP-V/tests/beta_gpu/ sources and manifest entries (BetaSuite::RunBetaSuite,
        # ProducerPipelineIdentityGpuTests, ProducerThroughputBench) live only in VideoProcessor-BetaTestsHost.dll
        # and must never appear in native VideoProcessor-Test.dll default GPU, GpuWarp, Bench, or CPU filters.
        beta_host_src = (
            "TEST_CLASS(BetaSuite)\n{\npublic:\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(RunBetaSuite)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(RunBetaSuite) { }\n};\n"
        )
        beta_gpu_src = (
            "TEST_CLASS(ProducerPipelineIdentityGpuTests)\n{\npublic:\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(P2HashesSerialEqualsPipelined)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(P2HashesSerialEqualsPipelined) { }\n};\n"
        )
        beta_bench_src = (
            "TEST_CLASS(ProducerThroughputBench)\n{\npublic:\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(ProducerThroughputBefore)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"Bench")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(ProducerThroughputBefore) { }\n};\n"
        )
        native_src = (
            "TEST_CLASS(NativeMixedTests)\n{\npublic:\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(RunsOnNativeWarp)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(RunsOnNativeWarp) { }\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(RunsOnNativeGpu)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(RunsOnNativeGpu) { }\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(RunsOnNativeBench)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"Bench")\n'
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(RunsOnNativeBench) { }\n};\n"
        )
        with tempfile.TemporaryDirectory() as d:
            beta_dir = os.path.join(d, "src", "VP-V", "tests", "beta_gpu")
            os.makedirs(beta_dir)
            bp_host = os.path.join(beta_dir, "BetaTestHost.cpp")
            bp_gpu = os.path.join(beta_dir, "ProducerPipelineIdentityGpuTests.cpp")
            bp_bench = os.path.join(beta_dir, "ProducerThroughputBench.cpp")
            np = os.path.join(d, "src", "VP-V", "tests", "NativeMixedTests.cpp")
            for p, content in ((bp_host, beta_host_src), (bp_gpu, beta_gpu_src),
                               (bp_bench, beta_bench_src), (np, native_src)):
                with open(p, "w", encoding="utf-8") as f:
                    f.write(content)
            real = L.test_sources
            L.test_sources = lambda _root: iter([bp_host, bp_gpu, bp_bench, np])
            try:
                manifest = {
                    "entries": [
                        {
                            "kind": "class",
                            "value": "ProducerPipelineIdentityGpuTests",
                            "category": "GpuHardware",
                            "file": "src/VP-V/tests/beta_gpu/ProducerPipelineIdentityGpuTests.cpp",
                        },
                        {
                            "kind": "class",
                            "value": "ProducerThroughputBench",
                            "category": "Bench",
                            "file": "src/VP-V/tests/beta_gpu/ProducerThroughputBench.cpp",
                        },
                    ]
                }
                gpu_default = G.gpu_filter(manifest)
                gpu_warp = G.gpuwarp_filter(manifest)
                gpu_bench = G.gpu_filter(manifest, ["Bench"])
                cpu = G.cpu_filter(manifest)
                for beta_tok in ("RunBetaSuite", "BetaSuite", "ProducerPipelineIdentityGpuTests",
                                 "P2HashesSerialEqualsPipelined", "ProducerThroughputBench",
                                 "ProducerThroughputBefore"):
                    self.assertNotIn(beta_tok, gpu_default)
                    self.assertNotIn(beta_tok, gpu_warp)
                    self.assertNotIn(beta_tok, gpu_bench)
                    self.assertNotIn(beta_tok, cpu)
                # Positive controls: native tests stay selected in every lane.
                self.assertIn("Name=RunsOnNativeGpu", gpu_default.split("|"))
                self.assertIn("Name=RunsOnNativeWarp", gpu_warp.split("|"))
                self.assertIn("Name=RunsOnNativeBench", gpu_bench.split("|"))
                self.assertEqual(G.explicit_tests_list(manifest, mode="gpu"), ["NativeMixedTests::RunsOnNativeGpu"])
                self.assertEqual(G.explicit_tests_list(manifest, mode="gpuwarp"), ["NativeMixedTests::RunsOnNativeWarp"])
                self.assertEqual(G.explicit_tests_list(manifest, mode="gpu", cats=["Bench"]),
                                 ["NativeMixedTests::RunsOnNativeBench"])
                self.assertEqual(G.explicit_tests_list(manifest, mode="cpu"), ["NativeMixedTests::RunsOnNativeWarp"])
            finally:
                L.test_sources = real

        # Live repository verification across default GPU, -GpuWarp, -Bench, and CPU lanes.
        live_manifest = L.load_manifest()
        live_lanes = {
            "gpu_default": G.gpu_filter(live_manifest),
            "gpu_warp": G.gpuwarp_filter(live_manifest),
            "gpu_bench": G.gpu_filter(live_manifest, ["Bench"]),
            "cpu": G.cpu_filter(live_manifest),
        }
        for lane_name, flt in live_lanes.items():
            for forbidden in ("RunBetaSuite", "ProducerPipelineIdentityGpuTests", "ProducerThroughputBench"):
                self.assertNotIn(forbidden, flt, f"{forbidden} leaked into live {lane_name} filter")
        for mode, cats in (("cpu", None), ("gpu", None), ("gpuwarp", None)):
            explicit = G.explicit_tests_list(live_manifest, mode=mode, cats=cats)
            for forbidden in ("BetaSuite::RunBetaSuite", "ProducerPipelineIdentityGpuTests", "ProducerThroughputBench"):
                self.assertFalse(any(forbidden in tok for tok in explicit),
                                 f"{forbidden} leaked into live explicit list ({mode}, {cats})")
        # Live Bench uses /TestCaseFilter (exact Name=GpuCostLine) because /Tests: substring-matching
        # PhotometricRefineGpuTests::GpuCostLine would collide with excluded GpuCostLineCases; verify fail-closed.
        with self.assertRaises(L.ScanError) as cm:
            G.explicit_tests_list(live_manifest, mode="gpu", cats=["Bench"])
        self.assertIn("PhotometricRefineGpuTests::GpuCostLine", str(cm.exception))
        self.assertIn("PhotometricRefineGpuTests::GpuCostLineCases", str(cm.exception))

    def test_repository_cpu_and_gpu_explicit_lists_are_disjoint_and_collision_free(self):
        manifest = L.load_manifest()
        cpu = set(G.explicit_tests_list(manifest, mode="cpu"))
        gpu = set(G.explicit_tests_list(manifest, mode="gpu"))
        self.assertGreater(len(cpu), 100)
        self.assertGreater(len(gpu), 10)
        self.assertEqual(cpu & gpu, set(), "CPU and default GPU explicit test lists must be disjoint")
        self.assertTrue(all("::" in tok for tok in cpu), "explicit tokens must be Class::Method, not bare names")
        self.assertNotIn("D8SceneJudgeAgreementTests::D8_Rate24_Part1", cpu)
        self.assertNotIn("WholeHookChainHookTests::Stage12PassCostsAt4K", cpu)
        # Verify the two live substring traps caught in audit #596 are eliminated by Class::Method qualification.
        self.assertNotIn("KnownPan", cpu)
        self.assertIn("CameraFitTests::KnownPan", cpu)
        self.assertNotIn("NeverLocksOnVideoStillsTwosOrRandom", cpu)


class GpuFilterShadowedAndDualTagExclusionTests(unittest.TestCase):
    """10-NEW-01 & 03-MEDIUM-NEW-01/02: gpu_filter excludes shadowed Bench/Corpus/Footage/GpuOnScreen/Cpu
    methods from class/prefix entries AND blocks dual-tagged dedicated-job tests from leaking into default GPU."""

    SYNTH_SRC = r"""
TEST_CLASS(HarnessLikeTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(RegularGpuTest)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RegularGpuTest) { }

	BEGIN_TEST_METHOD_ATTRIBUTE(DualTaggedBench)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(DualTaggedBench) { }

	BEGIN_TEST_METHOD_ATTRIBUTE(DedicatedCorpus)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(DedicatedCorpus) { }

	BEGIN_TEST_METHOD_ATTRIBUTE(DedicatedFootage)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(DedicatedFootage) { }

	BEGIN_TEST_METHOD_ATTRIBUTE(OnScreenTimingTest)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(OnScreenTimingTest) { }

	TEST_METHOD(CpuHelperInsideHarness) { }
};

TEST_CLASS(AllFootageClassTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(FootageRow1)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(FootageRow1) { }
};

TEST_CLASS(StandaloneMixedTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(StandaloneDualBench)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(StandaloneDualBench) { }
};
"""

    @staticmethod
    def _eval_full_vstest_filter(filter_text, cls, method, attr_cats):
        """Evaluate a FULL unstripped vstest /TestCaseFilter (| looser than &, including Category=/!=)."""
        fqn = f"Tests::{cls}::{method}" if cls else method
        fqn_l = fqn.lower()
        meth_l = method.lower()
        cats_l = {c.lower() for c in attr_cats}

        def eval_leaf(term):
            for op in ("!=", "!~", "=", "~"):
                if op in term:
                    prop, val = term.split(op, 1)
                    pl, vl = prop.strip().lower(), val.strip().lower()
                    if pl == "fullyqualifiedname":
                        hit = vl in fqn_l if "~" in op else fqn_l == vl
                    elif pl == "name":
                        hit = vl in meth_l if "~" in op else meth_l == vl
                    elif pl == "category":
                        hit = vl in cats_l
                    else:
                        raise AssertionError(f"Unexpected filter property in {term!r}")
                    return (not hit) if op.startswith("!") else hit
            raise AssertionError(f"Unparseable leaf {term!r}")

        for or_part in filter_text.split("|"):
            or_part = or_part.strip()
            if not or_part:
                continue
            if all(eval_leaf(p.strip()) for p in or_part.split("&") if p.strip()):
                return True
        return False

    def test_gpu_filter_excludes_shadowed_and_dual_tagged_methods_and_drops_all_shadowed_class(self):
        manifest = {
            "entries": [
                {"kind": "class", "value": "HarnessLikeTests", "category": "GpuHardware"},
                {"kind": "method", "value": "HarnessLikeTests::CpuHelperInsideHarness", "category": "Cpu"},
                {"kind": "method", "value": "HarnessLikeTests::OnScreenTimingTest", "category": "GpuOnScreen"},
                {"kind": "class", "value": "AllFootageClassTests", "category": "GpuHardware"},
                {"kind": "method", "value": "StandaloneMixedTests::StandaloneDualBench", "category": "Bench"},
            ]
        }
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "ShadowedGpuTests.cpp")
            with open(p, "w", encoding="utf-8") as f:
                f.write(self.SYNTH_SRC)
            real = L.test_sources
            L.test_sources = lambda _root: iter([p])
            try:
                hw_full = G.gpu_filter(manifest, ["GpuHardware"])
                hw_only = hw_full.split("|")
                expected_clause = (
                    "FullyQualifiedName~HarnessLikeTests"
                    "&FullyQualifiedName!~HarnessLikeTests::CpuHelperInsideHarness"
                    "&FullyQualifiedName!~HarnessLikeTests::DedicatedCorpus"
                    "&FullyQualifiedName!~HarnessLikeTests::DedicatedFootage"
                    "&FullyQualifiedName!~HarnessLikeTests::DualTaggedBench"
                    "&FullyQualifiedName!~HarnessLikeTests::OnScreenTimingTest"
                )
                self.assertIn(expected_clause, hw_only)
                self.assertNotIn("FullyQualifiedName~HarnessLikeTests", hw_only)
                # HIGH-01: Category=GpuHardware must NEVER be emitted bare (must carry Category!= guards).
                self.assertNotIn("Category=GpuHardware", hw_only)
                self.assertIn(
                    "Category=GpuHardware&Category!=Bench&Category!=Corpus&Category!=Footage"
                    "&Category!=GpuOnScreen&Category!=LoopRig&Category!=ParkedNets",
                    hw_only,
                )
                # Negative control: bare Category=GpuHardware WOULD falsely match dual-tagged Bench/Footage tests.
                self.assertTrue(self._eval_full_vstest_filter("Category=GpuHardware", "StandaloneMixedTests",
                                                              "StandaloneDualBench", ["Bench", "GpuHardware"]))
                # Full unstripped filter evaluation: ONLY RegularGpuTest matches; every shadowed/dual-tagged test is rejected!
                self.assertTrue(self._eval_full_vstest_filter(hw_full, "HarnessLikeTests", "RegularGpuTest", ["GpuHardware"]))
                for cls, meth, attrs in (
                    ("HarnessLikeTests", "DualTaggedBench", ["GpuHardware", "Bench"]),
                    ("HarnessLikeTests", "DedicatedCorpus", ["Corpus"]),
                    ("HarnessLikeTests", "DedicatedFootage", ["Footage"]),
                    ("HarnessLikeTests", "OnScreenTimingTest", ["GpuOnScreen"]),
                    ("HarnessLikeTests", "CpuHelperInsideHarness", []),
                    ("AllFootageClassTests", "FootageRow1", ["GpuHardware", "Footage"]),
                    ("StandaloneMixedTests", "StandaloneDualBench", ["Bench", "GpuHardware"]),
                ):
                    self.assertFalse(
                        self._eval_full_vstest_filter(hw_full, cls, meth, attrs),
                        f"Full unstripped GpuHardware filter leaked {cls}::{meth} ({attrs}): {hw_full}",
                    )
                # Class where 100% of methods are Footage is dropped completely (no 0-executed term).
                self.assertFalse(any("AllFootageClassTests" in c for c in hw_only), hw_only)
                # Dual-tagged [Bench, GpuHardware] standalone method never leaks into GpuHardware or default GPU.
                self.assertFalse(any("StandaloneDualBench" in c for c in hw_only), hw_only)
                default_full = G.gpu_filter(manifest)
                self.assertFalse(self._eval_full_vstest_filter(default_full, "StandaloneMixedTests",
                                                               "StandaloneDualBench", ["Bench", "GpuHardware"]))
                # When GpuOnScreen IS requested alongside GpuHardware, OnScreenTimingTest matches while Bench stays out.
                hw_onscreen = G.gpu_filter(manifest, ["GpuHardware", "GpuOnScreen"])
                self.assertTrue(self._eval_full_vstest_filter(hw_onscreen, "HarnessLikeTests", "OnScreenTimingTest", ["GpuOnScreen"]))
                self.assertFalse(self._eval_full_vstest_filter(hw_onscreen, "HarnessLikeTests", "DualTaggedBench", ["GpuHardware", "Bench"]))
                # Dedicated lanes select their methods cleanly.
                self.assertIn("Name=DualTaggedBench", G.gpu_filter(manifest, ["Bench"]).split("|"))
                self.assertIn("Name=StandaloneDualBench", G.gpu_filter(manifest, ["Bench"]).split("|"))
                self.assertIn("Name=DedicatedCorpus", G.gpu_filter(manifest, ["Corpus"]).split("|"))
                self.assertIn("Name=FootageRow1", G.gpu_filter(manifest, ["Footage"]).split("|"))
                self.assertIn("Name=DedicatedFootage", G.gpu_filter(manifest, ["Footage"]).split("|"))
                # explicit_tests_list obeys the exact same rule.
                self.assertEqual(G.explicit_tests_list(manifest, mode="gpu", cats=["GpuHardware"]),
                                 ["HarnessLikeTests::RegularGpuTest"])
            finally:
                L.test_sources = real

    def test_live_repo_full_unstripped_gpu_and_names_filters_match_zero_dedicated_or_onscreen_tests(self):
        cov = _load("check_trx_coverage")
        manifest = L.load_manifest()
        entries = [e for e in manifest["entries"] if not G._is_beta_host_only_entry(e)]
        hw_full = G.gpu_filter(manifest, ["GpuHardware"])
        names_full = G.names_filter(
            manifest,
            ["ExtendedRange", "SigmaDelta", "Interpolator", "DolbyVision", "DelayGate", "CombinationRunner", "PipelineSkeletonTests"],
        )
        combined_full = hw_full + "|" + names_full
        combined_names = G.names_only(combined_full, "|")
        ast_cov, _leaves = cov.parse_filter(combined_names)
        leaked_full = []
        leaked_cov = []
        matched_regular = set()
        for path in G._native_test_sources(L.repo_root()):
            for t in L.scan_file(path):
                cls, method = t["cls"], t["method"]
                fqn = f"Tests::{cls}::{method}" if cls else method
                effective, _best, attr_cats = G._effective_categories(entries, t)
                bad_cats = [c for c in effective if c in L.DEDICATED_JOB_ONLY or c == "GpuOnScreen"]
                hit_full = self._eval_full_vstest_filter(combined_full, cls, method, attr_cats)
                hit_cov = cov.evaluate(ast_cov, {"name": method, "fqn": fqn, "fqn_dot": fqn.replace("::", ".")})
                if bad_cats:
                    if hit_full:
                        leaked_full.append((f"{cls}::{method}", sorted(bad_cats)))
                    if hit_cov:
                        leaked_cov.append((f"{cls}::{method}", sorted(bad_cats)))
                elif hit_full and hit_cov and method in ("DvFidelityDefaultsRenderTheBaseTunnelPicture",):
                    matched_regular.add(method)
        self.assertEqual(leaked_full, [], f"Dedicated/OnScreen tests leaked into FULL unstripped GPU+Names filter: {leaked_full}")
        self.assertEqual(leaked_cov, [], f"Dedicated/OnScreen tests leaked into names-only coverage filter: {leaked_cov}")
        self.assertIn("DvFidelityDefaultsRenderTheBaseTunnelPicture", matched_regular,
                      "Positive control: regular GpuHardware harness test must stay matched")
        # Explicit pins for the two CRITICAL-01 default-$Names leaks:
        self.assertIn("FullyQualifiedName!~ExtendedRangeHookTests::GemErSpeedupTimingBench", combined_full)
        self.assertIn("FullyQualifiedName!~DvTunnelUnpackHookTests::GpuDolbyVisionTunnelUnpackMatchesTheSyntheticCorpus", combined_full)


EXPECTED_RED_NAMES = sorted([
    "CaptureLayerAuditTests::DisplayModeConstructorFollowsRefreshPolicy",
    "CaptureLayerAuditTests::BitsPerPixelCoversEveryDeckLinkRgbPacking",
    "FileFrameFormatterTests::NoopFormatterDeclaresTheFileContracts",
    "DisplayRuleExpressionAuditTests::UnknownVariableIsConsistentAcrossNotEqualAndNegation",
    "DisplayRuleExpressionAuditTests::ExponentNumbersAreNotSplitAsRanges",
    "DisplayRuleExpressionAuditTests::SourceRateRoundsToTheNearestWholeRate",
    "BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard",
    "BugHunt2CaptureTests::TimingClockDiffKeepsSubMillisecondPrecision",
    "QueueTimingFixesTests::TimingClockDiffKeepsTheFraction",
])


def _class_method(token):
    """The Class::Method tail of a /Tests: token (a namespace prefix is dropped)."""
    parts = token.strip().split("::")
    return "::".join(parts[-2:])


def _run_generator(*args):
    proc = subprocess.run([sys.executable, os.path.join(_dir, "gen_test_filters.py")] + list(args),
                          capture_output=True, text=True, timeout=600)
    return proc.returncode, proc.stdout, proc.stderr


class ExpectedRedLane(unittest.TestCase):
    """P-LOST A15: the 9 tests asserting VP-V fixes on untouched Bill files run in a named expected-red lane."""

    def test_library_declares_the_lane_and_rejects_the_legacy_name(self):
        self.assertEqual(L.EXPECTED_RED, ["UpstreamPrExpectedRed"])
        self.assertEqual(L.LEGACY_REJECTED_CATEGORIES, ["UpstreamPrPending"])
        self.assertEqual(L.QUARANTINED, ["UpstreamStale"])
        self.assertIn("UpstreamPrExpectedRed", L.EXCLUDED_FROM_CPU)
        self.assertNotIn("UpstreamPrExpectedRed", L.GPU_DEFAULT_EXCLUDED)
        self.assertNotIn("UpstreamPrPending", L.KNOWN_CATEGORIES)
        # Contrast: the quarantine list keeps its one remaining member.
        self.assertIn("UpstreamStale", L.EXCLUDED_FROM_CPU)

    def test_manifest_lists_exactly_the_nine_under_the_new_category(self):
        entries = L.load_manifest()["entries"]
        red = sorted(e["value"] for e in entries if e["category"] in L.EXPECTED_RED)
        self.assertEqual(red, EXPECTED_RED_NAMES)
        legacy = [e["value"] for e in entries if e["category"] in L.LEGACY_REJECTED_CATEGORIES]
        self.assertEqual(legacy, [])

    def test_expected_red_selects_exactly_the_nine(self):
        rc, out, err = _run_generator("--expected-red")
        self.assertEqual(rc, 0, err)
        tokens = [t for t in out.strip().split(",") if t]
        self.assertEqual(sorted(_class_method(t) for t in tokens), EXPECTED_RED_NAMES)
        rc, out, err = _run_generator("--expected-red", "--per-line")
        self.assertEqual(rc, 0, err)
        lines = [t for t in out.splitlines() if t.strip()]
        self.assertEqual(sorted(_class_method(t) for t in lines), EXPECTED_RED_NAMES)

    def test_the_nine_are_in_neither_the_cpu_nor_the_default_gpu_selection(self):
        rc, cpu, err = _run_generator("--emit-tests-list", "--cpu", "--per-line")
        self.assertEqual(rc, 0, err)
        rc, gpu, err = _run_generator("--emit-tests-list", "--gpu", "--per-line")
        self.assertEqual(rc, 0, err)
        cpu_names = set(_class_method(t) for t in cpu.splitlines() if t.strip())
        gpu_names = set(_class_method(t) for t in gpu.splitlines() if t.strip())
        for name in EXPECTED_RED_NAMES:
            self.assertNotIn(name, cpu_names)
            self.assertNotIn(name, gpu_names)
        # Contrast: an ordinary CPU test of the same class is still in the CPU list.
        self.assertIn("CaptureLayerAuditTests::DeckLinkDci60IsInTheTable", cpu_names)
        rc, gpu_filter, err = _run_generator("--gpu")
        self.assertEqual(rc, 0, err)
        for name in EXPECTED_RED_NAMES:
            self.assertNotIn("Name=" + name.split("::")[-1], gpu_filter.split("|"))

    def test_legacy_category_name_is_rejected(self):
        rc, _out, err = _run_generator("--gpu", "--categories", "UpstreamPrPending")
        self.assertNotEqual(rc, 0)
        self.assertIn("UpstreamPrPending", err)
        # Contrast: the new name is not a GPU category either, but the lane switch selects it.
        rc, _out, err = _run_generator("--expected-red")
        self.assertEqual(rc, 0, err)

    def test_empty_expected_red_list_fails_closed(self):
        manifest = L.load_manifest()
        kept = [e for e in manifest["entries"] if e["category"] not in L.EXPECTED_RED]
        self.assertEqual(len(manifest["entries"]) - len(kept), 9)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "manifest.json")
            with open(path, "w", encoding="utf-8") as f:
                json.dump({"entries": kept}, f)
            real = L.load_manifest
            L.load_manifest = lambda p=None: real(path)
            err = io.StringIO()
            try:
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                    old_argv = sys.argv
                    sys.argv = ["gen_test_filters.py", "--expected-red"]
                    try:
                        rc = G.main()
                    except SystemExit as e:
                        rc = e.code
                    finally:
                        sys.argv = old_argv
            finally:
                L.load_manifest = real
        self.assertNotEqual(rc, 0, "an empty expected-red selection must not print an empty /Tests: list")


class ParkedCodeLane(unittest.TestCase):
    """P-LOST A11b: ParkedCode tests run in the CPU lane and are listed, never hidden."""

    def test_parked_code_is_known_and_stays_in_the_cpu_lane(self):
        self.assertIn("ParkedCode", L.KNOWN_CATEGORIES)
        self.assertNotIn("ParkedCode", L.EXCLUDED_FROM_CPU)
        self.assertNotIn("ParkedCode", L.GPU_DEFAULT_EXCLUDED)

    def test_list_parked_prints_the_parked_manifest_names(self):
        parked = sorted(e["value"] for e in L.load_manifest()["entries"] if e["category"] == "ParkedCode")
        self.assertGreaterEqual(len(parked), 30)
        rc, out, err = _run_generator("--list-parked")
        self.assertEqual(rc, 0, err)
        listed = sorted(set(_class_method(t) for t in out.replace(",", "\n").splitlines() if t.strip()))
        self.assertEqual(listed, parked)
        # Contrast: an expected-red test is not parked code.
        self.assertNotIn("BugHunt20261017CaptureTests::DeckLinkRec601MapsActiveLinesToTheStandard", listed)

    def test_parked_tests_are_selected_by_the_cpu_list(self):
        rc, cpu, err = _run_generator("--emit-tests-list", "--cpu", "--per-line")
        self.assertEqual(rc, 0, err)
        cpu_names = set(_class_method(t) for t in cpu.splitlines() if t.strip())
        parked = [e["value"] for e in L.load_manifest()["entries"] if e["category"] == "ParkedCode"]
        missing = [p for p in parked if p not in cpu_names]
        self.assertEqual(missing, [])

if __name__ == "__main__":
    unittest.main()
