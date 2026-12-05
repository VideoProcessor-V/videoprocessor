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
def run_checker_source(source, entries=()):
    """(rc, output) of check_test_categories.main on an arbitrary synthetic C++ test source."""
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "KindTests.cpp")
        with open(p, "w", encoding="utf-8") as f:
            f.write(source)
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


class RequireOrSkipTraitEnforcement(unittest.TestCase):
    """Pack 3: fail closed when RequireOrSkip(Kind::Footage|Corpus|Bench) lacks matching Category trait."""

    def test_direct_require_or_skip_missing_trait_fails_and_tagged_passes(self):
        for kind in ("Footage", "Corpus", "Bench"):
            with self.subTest(kind=kind):
                untagged = (
                    "TEST_CLASS(ReqTests)\n{\npublic:\n\tTEST_METHOD(Foo)\n\t{\n"
                    f"\t\tif (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::{kind}, \"Foo\", false, \"no\")) return;\n"
                    "\t}\n};\n"
                )
                rc_bad, out_bad = run_checker_source(untagged)
                self.assertEqual(rc_bad, 1, out_bad)
                self.assertIn(f"calls RequireOrSkip(Kind::{kind}) without", out_bad)

                tagged = (
                    "TEST_CLASS(ReqTests)\n{\npublic:\n"
                    "\tBEGIN_TEST_METHOD_ATTRIBUTE(Foo)\n"
                    f'\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"{kind}")\n'
                    "\tEND_TEST_METHOD_ATTRIBUTE()\n"
                    "\tTEST_METHOD(Foo)\n\t{\n"
                    f"\t\tif (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::{kind}, \"Foo\", false, \"no\")) return;\n"
                    "\t}\n};\n"
                )
                rc_ok, out_ok = run_checker_source(tagged)
                self.assertEqual(rc_ok, 0, out_ok)

    def test_gpu_hardware_only_with_corpus_fails_and_multi_attribute_passes(self):
        base = (
            "TEST_CLASS(GpuCorpusTests)\n{\npublic:\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(RunIt)\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")\n'
            "%s"
            "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            "\tTEST_METHOD(RunIt)\n\t{\n"
            '\t\tif (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "RunIt", false, "no")) return;\n'
            "\t}\n};\n"
        )
        rc_bad, out_bad = run_checker_source(base % "")
        self.assertEqual(rc_bad, 1, out_bad)
        self.assertIn("RequireOrSkip(Kind::Corpus)", out_bad)

        rc_ok, out_ok = run_checker_source(base % '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")\n')
        self.assertEqual(rc_ok, 0, out_ok)

    def test_one_hop_helper_propagation_fails_without_trait_and_passes_with_trait(self):
        helper = (
            "static void DvSynthAlignment()\n{\n"
            '\tif (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "x", false, "no")) return;\n'
            "}\n"
        )
        untagged = helper + "TEST_CLASS(HelperTests)\n{\npublic:\n\tTEST_METHOD(Caller) { DvSynthAlignment(); }\n};\n"
        rc_bad, out_bad = run_checker_source(untagged)
        self.assertEqual(rc_bad, 1, out_bad)
        self.assertIn("RequireOrSkip(Kind::Corpus)", out_bad)

        tagged = (
            helper
            + "TEST_CLASS(HelperTests)\n{\npublic:\n"
            + "\tBEGIN_TEST_METHOD_ATTRIBUTE(Caller)\n"
            + '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")\n'
            + "\tEND_TEST_METHOD_ATTRIBUTE()\n"
            + "\tTEST_METHOD(Caller) { DvSynthAlignment(); }\n};\n"
        )
        rc_ok, out_ok = run_checker_source(tagged)
        self.assertEqual(rc_ok, 0, out_ok)

    def test_wrapper_macro_calling_one_hop_helper_enforces_trait(self):
        tmpl = (
            "static void RunD8Row()\n{\n"
            '\tif (!HP::RequireOrSkip(HP::Kind::Footage, "x", false, "no")) return;\n'
            "}\n"
            "#define ROW_M(NAME) \\\n"
            "\tBEGIN_TEST_METHOD_ATTRIBUTE(NAME) \\\n"
            '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware") \\\n'
            "%s"
            "\tEND_TEST_METHOD_ATTRIBUTE() \\\n"
            "\tTEST_METHOD(NAME) { RunD8Row(); }\n"
            "TEST_CLASS(D8Tests)\n{\npublic:\n\tROW_M(RowOne)\n};\n"
        )
        rc_bad, out_bad = run_checker_source(tmpl % "")
        self.assertEqual(rc_bad, 1, out_bad)
        self.assertIn("RequireOrSkip(Kind::Footage)", out_bad)

        rc_ok, out_ok = run_checker_source(tmpl % '\t\tTEST_METHOD_ATTRIBUTE(L"Category", L"Footage") \\\n')
        self.assertEqual(rc_ok, 0, out_ok)

    def test_comment_and_string_negative_control_does_not_false_positive(self):
        src = (
            "TEST_CLASS(CommentNegTests)\n{\npublic:\n"
            "\tTEST_METHOD(PlainCpu)\n\t{\n"
            "\t\t// HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, ...)\n"
            '\t\tconst char* doc = "RequireOrSkip(Kind::Corpus)";\n'
            "\t\t(void)doc;\n"
            "\t}\n};\n"
        )
        rc, out = run_checker_source(src)
        self.assertEqual(rc, 0, out)


class GpuPatternsAndDeadZoneClosure(unittest.TestCase):
    """B3 + B3-H1: GPU patterns read comment-free code in the method body AND all non-method class spans.

    Comments and post-class namespace helpers do not mark a CPU method as GPU, while trailing private: helpers,
    member fixtures, and TEST_*_INITIALIZE blocks inside TEST_CLASS { ... } still mark the class GPU (closing
    the _method_end intra-class dead zone).
    """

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
private:
	// pl_d3d11_create in a trailing private comment is still only a comment
	static int PureHelper() { return 42; }
};
namespace
{
	void PostClassHelper() { TargetLutGpuFixture fixture; }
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
	TEST_METHOD(PureCpuSiblingInMixedClass)
	{
		Assert::IsTrue(true);
	}
};
"""

    def scan(self, src=None):
        return {t["method"]: t["gpu"] for t in L.scan_text(self.SRC if src is None else src)}

    def test_comments_and_post_class_helpers_do_not_make_cpu_methods_gpu(self):
        got = self.scan()
        self.assertFalse(got["CpuBeforeAComment"])
        self.assertFalse(got["CpuLastInTheClass"])
        self.assertFalse(got["CpuWithABlockComment"])

    def test_negative_controls_method_body_code_and_literals_still_count_without_bleeding_to_siblings(self):
        got = self.scan()
        self.assertTrue(got["ReadsTheEnvironment"], "string literal naming VP_TEST_GPU is GPU use")
        self.assertTrue(got["MakesADevice"], "device call in body is GPU use")
        self.assertFalse(got["PureCpuSiblingInMixedClass"], "GPU code inside one TEST_METHOD must not leak to CPU siblings")

    def test_trailing_private_gpu_helper_inside_class_is_caught_and_fails_uncategorized(self):
        src = (
            "TEST_CLASS(InnocentTests)\n{\npublic:\n"
            "\tTEST_METHOD(RunsOnRealDevice)\n\t{\n\t\tRunHelper();\n\t}\n"
            "private:\n"
            "\tstatic void RunHelper() { pl_d3d11_create(log, &params); }\n"
            "};\n"
        )
        self.assertTrue(self.scan(src)["RunsOnRealDevice"])
        rc, out = run_checker_source(src)
        self.assertEqual(rc, 1, out)
        self.assertIn("InnocentTests::RunsOnRealDevice uses the GPU and has no category", out)

    def test_trailing_class_initialize_and_member_fixture_after_first_method_are_caught(self):
        src_init = (
            "TEST_CLASS(InitAfterMethodTests)\n{\npublic:\n"
            "\tTEST_METHOD(UsesInit) { Assert::IsTrue(true); }\n"
            "\tTEST_CLASS_INITIALIZE(Init) { D3D11CreateDevice(nullptr); }\n"
            "};\n"
        )
        self.assertTrue(self.scan(src_init)["UsesInit"])
        rc_init, out_init = run_checker_source(src_init)
        self.assertEqual(rc_init, 1, out_init)

        src_member = (
            "TEST_CLASS(MemberAfterMethodTests)\n{\npublic:\n"
            "\tTEST_METHOD(UsesMember) { Assert::IsTrue(true); }\n"
            "private:\n"
            "\tTargetLutGpuFixture m_fixture;\n"
            "};\n"
        )
        self.assertTrue(self.scan(src_member)["UsesMember"])
        rc_mem, out_mem = run_checker_source(src_member)
        self.assertEqual(rc_mem, 1, out_mem)

    def test_between_method_private_helper_marks_only_callers_including_transitive_helpers(self):
        src = (
            "TEST_CLASS(BetweenHelperTests)\n{\npublic:\n"
            "\tTEST_METHOD(PureCpuDoesNotCallHelper) { Assert::IsTrue(true); }\n"
            "private:\n"
            "\tstatic void SharedDevice() { TestDeviceParams(); }\n"
            "\tstatic void WrapperHelper() { SharedDevice(); }\n"
            "public:\n"
            "\tTEST_METHOD(DirectCaller) { SharedDevice(); }\n"
            "\tTEST_METHOD(TransitiveCaller) { WrapperHelper(); }\n"
            "};\n"
        )
        got = self.scan(src)
        self.assertFalse(got["PureCpuDoesNotCallHelper"])
        self.assertTrue(got["DirectCaller"])
        self.assertTrue(got["TransitiveCaller"])
        rc, out = run_checker_source(src)
        self.assertEqual(rc, 1, out)
        self.assertIn("DirectCaller uses the GPU", out)
        self.assertIn("TransitiveCaller uses the GPU", out)
        self.assertNotIn("PureCpuDoesNotCallHelper uses the GPU", out)


PARKED_SOURCE = r"""
TEST_CLASS(KindTests)
{
public:
	TEST_METHOD(TheTest) { }
};
"""


def parked_entry(note):
    return {"kind": "method", "value": "KindTests::TheTest", "category": "ParkedCode", "note": note}


class ParkedCodeNotes(unittest.TestCase):
    """P-LOST A11b: a ParkedCode entry names its unit (unit=) and its register row (register=)."""

    def test_parked_entry_with_unit_and_register_passes(self):
        rc, out = run_checker_source(PARKED_SOURCE, [parked_entry("unit=FakePolicy.cpp; register=DIV-CAP-99.")])
        self.assertEqual(rc, 0, out)

    def test_parked_entry_without_unit_fails(self):
        rc, out = run_checker_source(PARKED_SOURCE, [parked_entry("register=DIV-CAP-99.")])
        self.assertEqual(rc, 1, out)
        self.assertIn("KindTests::TheTest", out)

    def test_parked_entry_without_register_fails(self):
        rc, out = run_checker_source(PARKED_SOURCE, [parked_entry("unit=FakePolicy.cpp.")])
        self.assertEqual(rc, 1, out)
        self.assertIn("KindTests::TheTest", out)

    def test_parked_entry_without_note_fails(self):
        entry = parked_entry("")
        del entry["note"]
        rc, out = run_checker_source(PARKED_SOURCE, [entry])
        self.assertEqual(rc, 1, out)

    def test_other_categories_need_no_unit_or_register(self):
        entry = {"kind": "method", "value": "KindTests::TheTest", "category": "Cpu", "note": "plain"}
        rc, out = run_checker_source(PARKED_SOURCE, [entry])
        self.assertEqual(rc, 0, out)

    def test_parked_attribute_is_a_known_category(self):
        rc, out = run_checker("ParkedCode", [parked_entry("unit=FakePolicy.cpp; register=DIV-CAP-99.")])
        self.assertEqual(rc, 0, out)

    def test_real_manifest_parked_and_expected_red_notes_carry_their_fields(self):
        entries = L.load_manifest()["entries"]
        parked = [e for e in entries if e["category"] == "ParkedCode"]
        self.assertGreaterEqual(len(parked), 30)
        for e in parked:
            with self.subTest(value=e["value"]):
                self.assertIn("unit=", e.get("note", ""))
                self.assertIn("register=", e.get("note", ""))
        red = [e for e in entries if e["category"] in ("UpstreamPrExpectedRed", "UpstreamPrPending")]
        self.assertEqual(len(red), 9)
        for e in red:
            with self.subTest(value=e["value"]):
                self.assertIn("upstreamPr=", e.get("note", ""))
                self.assertIn("register=DIV-", e.get("note", ""))


class LegacyUpstreamPrPendingRejected(unittest.TestCase):
    """P-LOST A15: a stale manifest entry under the legacy category name fails the checker."""

    def test_legacy_category_entry_fails(self):
        entry = {"kind": "method", "value": "KindTests::TheTest", "category": "UpstreamPrPending", "note": "stale"}
        rc, out = run_checker_source(PARKED_SOURCE, [entry])
        self.assertEqual(rc, 1, out)
        self.assertIn("UpstreamPrPending", out)

    def test_new_category_entry_passes(self):
        entry = {"kind": "method", "value": "KindTests::TheTest", "category": "UpstreamPrExpectedRed",
                 "note": "upstreamPr=Bill Fake.cpp; register=DIV-CAP-99."}
        rc, out = run_checker_source(PARKED_SOURCE, [entry])
        self.assertEqual(rc, 0, out)

TEST_PROPS = "src/VP-V/build/VideoProcessor-Test.vcxproj.items.props"
LIB_PROPS = "src/VP-V/build/VideoProcessor-Lib.items.props"
UNIT = "src/VP-V/fake/FakeRecoveryPolicy.cpp"
CALLER = "src/VP-V/fake/RecoveryCaller.cpp"
SYMBOLS_NOTE = "unit=FakeRecoveryPolicy.cpp; register=DIV-CAP-99; symbols=SetRecoverFaults,SetFaultRecoveryDisabled."


def props(paths):
    items = "".join('    <ClCompile Include="..\\%s" />\r\n' % p.replace("src/", "", 1).replace("/", "\\") for p in paths)
    return '<?xml version="1.0" encoding="utf-8"?>\r\n<Project>\r\n  <ItemGroup>\r\n%s  </ItemGroup>\r\n</Project>\r\n' % items


def run_checker_tree(files, entries):
    """(rc, output) of check_test_categories.main with the repository root at a synthetic tree (relative path -> text)."""
    with tempfile.TemporaryDirectory() as d:
        for rel, text in files.items():
            path = os.path.join(d, *rel.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(text)
        test_path = os.path.join(d, "src", "VP-V", "fake", "tests", "KindTests.cpp")
        os.makedirs(os.path.dirname(test_path), exist_ok=True)
        with open(test_path, "w", encoding="utf-8") as f:
            f.write(PARKED_SOURCE)
        real_sources, real_manifest, real_root = L.test_sources, L.load_manifest, L.repo_root
        L.repo_root = lambda: d
        L.test_sources = lambda _root: iter([test_path])
        L.load_manifest = lambda path=None: {"entries": list(entries)}
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                rc = C.main()
        finally:
            L.test_sources, L.load_manifest, L.repo_root = real_sources, real_manifest, real_root
        return rc, out.getvalue()


def tree(test_only, shipping):
    """The unit (Test project only) plus a caller of SetRecoverFaults listed in the given projects."""
    files = {
        UNIT: "void SetRecoverFaults(bool on) { g_on = on; }\r\nvoid SetFaultRecoveryDisabled(bool off) { g_off = off; }\r\n",
        CALLER: "void Startup()\r\n{\r\n\tMagewellBackend::SetRecoverFaults(true);\r\n}\r\n",
    }
    files[TEST_PROPS] = props([UNIT] + ([CALLER] if test_only else []))
    files[LIB_PROPS] = props([CALLER] if shipping else [])
    return files


class ParkedCodeStaleBySymbols(unittest.TestCase):
    """P-LOST A11b/A14 (integrator contract extension): an optional symbols= field makes the stale-park check look
    for calls of those names in shipping files; a caller compiled only into the Test project is not a production caller."""

    def test_symbols_without_a_shipping_caller_pass(self):
        files = tree(test_only=False, shipping=False)
        rc, out = run_checker_tree(files, [parked_entry(SYMBOLS_NOTE)])
        self.assertEqual(rc, 0, out)

    def test_symbol_called_from_a_shipping_file_is_a_stale_park(self):
        files = tree(test_only=False, shipping=True)
        rc, out = run_checker_tree(files, [parked_entry(SYMBOLS_NOTE)])
        self.assertEqual(rc, 1, out)
        self.assertIn("KindTests::TheTest", out)
        self.assertIn("SetRecoverFaults", out)

    def test_caller_compiled_only_into_the_test_project_is_not_production(self):
        files = tree(test_only=True, shipping=False)
        rc, out = run_checker_tree(files, [parked_entry(SYMBOLS_NOTE)])
        self.assertEqual(rc, 0, out)

    def test_same_caller_also_listed_in_a_shipping_project_is_stale(self):
        # Negative control for the test-only rule: the identical caller, now also in the Lib items.props.
        files = tree(test_only=True, shipping=True)
        rc, out = run_checker_tree(files, [parked_entry(SYMBOLS_NOTE)])
        self.assertEqual(rc, 1, out)
        self.assertIn("KindTests::TheTest", out)

    def test_shipping_caller_of_a_symbol_not_listed_is_no_problem(self):
        # Contrast: symbols= names only SetFaultRecoveryDisabled; the shipping file calls SetRecoverFaults.
        files = tree(test_only=False, shipping=True)
        note = "unit=FakeRecoveryPolicy.cpp; register=DIV-CAP-99; symbols=SetFaultRecoveryDisabled."
        rc, out = run_checker_tree(files, [parked_entry(note)])
        self.assertEqual(rc, 0, out)

    def test_real_magewell_parked_notes_name_their_symbols(self):
        entries = L.load_manifest()["entries"]
        mw = [e for e in entries if e["category"] == "ParkedCode" and "MagewellRecoverFaults" in e["value"]]
        self.assertEqual(len(mw), 2)
        for e in mw:
            with self.subTest(value=e["value"]):
                self.assertIn("symbols=SetRecoverFaults,RecoverFaults,SetFaultRecoveryDisabled,IsFaultRecoveryDisabled,SetOriginalPathway",
                              e["note"])

if __name__ == "__main__":
    unittest.main()
