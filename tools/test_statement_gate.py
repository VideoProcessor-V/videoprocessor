#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Adversarial self-test suite for tools/check_bill_statements.py (Section 11.2.C).

Verifies:
  1. Two statements on one line -> MULTI-STMT-LINE (exit 1).
  2. Inline braced multi-statement body in a tu-included header (CaptureHost.h:67
     pattern) -> MULTI-STMT-LINE + OVERLONG-SEAM-LINE (exit 1).
  3. Comma-operator chaining -> COMMA-OR-TERNARY-STUFFING (exit 1), with clean
     positive controls (call args, templates, declarations, initializers, captures).
  4. Ternary side-effect packing & nested ternaries -> COMMA-OR-TERNARY-STUFFING
     (exit 1), with clean sequential non-nested ternary positive control.
  5. VP-authored macro invoked at file, class, AND function scope -> MACRO-STUFFING
     (exit 1), with clean value-constant & Bill-macro positive controls.
  6. Local #define added in a Bill file expanding to 3 statements -> counted as
     +3 exec_stmts and fails budget ceiling (exit 1).
  7. `for (int i = 0; i < 2; ++i)\\n    a();` -> counted honestly as 2 exec_stmts
     (not 4 and not 1) with zero MULTI-STMT-LINE false positives.
  8. Out-of-line Bill-class method in src/VP-V/ -> advisory pre-regraft, blocking
     OUT-OF-LINE-BILL-METHOD (exit 1) once docs/audit/regraft-landed.json exists
     (including macro-aliased and namespace-scoped forms), while VP-V subclass
     methods (Vpv::Renderer::*) and generic VP-V classes pass cleanly.
  9. Lexer hygiene: comments, block comments, strings, C++11 raw strings, and
     digit separators never forge statements or violations.
 10. OVERLONG-SEAM-LINE exact 160-char boundary (rule 13), comment/log-string exemptions,
     and code-stuffed log call rejection.
 11. End-to-end git repo CLI: clean Stage-C seam + XML <Import> + regraft-landed.json
     + exact budget passes --enforce (exit 0); budget overrun exits 1; --base
     pointing to a commit with src/VP-V/ fails closed (exit 2).
"""
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "check_bill_statements.py")

_spec = importlib.util.spec_from_file_location("check_bill_statements", SCRIPT)
gate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(gate)


def _git(cwd, *args):
    proc = subprocess.run(
        ["git", "-C", cwd] + list(args),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if proc.returncode != 0:
        raise AssertionError("git %s failed: %s" % (" ".join(args), proc.stderr))
    return proc.stdout.strip()


def _write(root, rel, content):
    full = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(content)
    return full


def _init_mini_repo(root):
    """Create a tiny self-contained Bill baseline repo + commit, returning base SHA."""
    _git(root, "init")
    _git(root, "config", "user.email", "test@vp-v.local")
    _git(root, "config", "user.name", "VP-V Test")
    _write(
        root,
        "Directory.Build.targets",
        "<Project>\n  <Target Name=\"BillTarget\" />\n</Project>\n",
    )
    _write(
        root,
        "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
        "#pragma once\n"
        "#include <memory>\n"
        "class LibplaceboVideoRenderer final\n"
        "{\n"
        "public:\n"
        "    virtual ~LibplaceboVideoRenderer() = default;\n"
        "    virtual void Render();\n"
        "};\n",
    )
    _write(
        root,
        "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp",
        "#include \"LibplaceboVideoRenderer.h\"\n"
        "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
        "void LibplaceboVideoRenderer::Render()\n"
        "{\n"
        "    int baseVal = BILL_OWN_MACRO(1);\n"
        "    (void)baseVal;\n"
        "}\n",
    )
    _write(
        root,
        "src/VideoProcessor-GUI/VideoProcessorDlg.h",
        "#pragma once\n"
        "class CVideoProcessorDlg\n"
        "{\n"
        "public:\n"
        "    void OnTimer();\n"
        "};\n",
    )
    _write(
        root,
        "src/VideoProcessor-Lib/UnifiedProfileRuntime.h",
        "#pragma once\n"
        "namespace UnifiedProfileRuntime\n"
        "{\n"
        "    class Runtime\n"
        "    {\n"
        "    public:\n"
        "        void Apply();\n"
        "    };\n"
        "}\n",
    )
    _git(root, "add", ".")
    _git(root, "commit", "-m", "bill-base")
    return _git(root, "rev-parse", "HEAD")


def _run_cli(root, *args):
    cmd = [sys.executable, "-B", SCRIPT, "--root", root] + list(args)
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


class StatementCounterUnitTests(unittest.TestCase):
    """Direct unit tests of the C++ lexer, S1-S5 statement counter, and anti-gaming rules."""

    def test_01_multi_statement_line_rejected(self):
        code = "void f() {\n    a(); b();\n}\n"
        res = gate.analyze_cpp_text(code, "Bill.cpp", target_lines={2})
        gates = [v["gate"] for v in res["violations"]]
        self.assertIn("MULTI-STMT-LINE", gates)
        self.assertEqual(res["exec_stmts"], 2)

        # Also catch `if (x) a(); b();` and `a(); if (x) {`
        code2 = "void f(bool x) {\n    if (x) a(); b();\n}\n"
        res2 = gate.analyze_cpp_text(code2, "Bill.cpp", target_lines={2})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res2["violations"]])
        self.assertEqual(res2["exec_stmts"], 3)

        code3 = "void f(bool x) {\n    a(); if (x) {\n        b();\n    }\n}\n"
        res3 = gate.analyze_cpp_text(code3, "Bill.cpp", target_lines={2, 3})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res3["violations"]])

    def test_02_inline_braced_multi_statement_capturehost_pattern(self):
        packed = (
            "class Host {\n"
            "    void ReleaseGpu() override { impl_.CaptureReleaseGpu(); if (impl_.d3d11) { "
            "const auto gpu = impl_.d3d11->gpu; impl_.ReleaseDejudder(); impl_.a.Release(); "
            "impl_.b.Release(gpu); impl_.c.Release(gpu); impl_.d.Release(gpu); impl_.e.Release(gpu); } }\n"
            "};\n"
        )
        res = gate.analyze_cpp_text(packed, "src/VP-V/modules/input/capture/CaptureHost.h")
        gates = {v["gate"] for v in res["violations"]}
        self.assertIn("MULTI-STMT-LINE", gates)
        self.assertIn("OVERLONG-SEAM-LINE", gates)
        # 1 + if + 7 statements inside block = 9 exec_stmts
        self.assertEqual(res["exec_stmts"], 9)

        # Positive control: clean 1-line single-statement delegator passes
        clean = "class Host {\n    void ApplySettings() override { impl_.CaptureApplySettings(); }\n};\n"
        res_clean = gate.analyze_cpp_text(clean, "src/VP-V/modules/input/capture/CaptureHost.h")
        self.assertEqual(res_clean["violations"], [])
        self.assertEqual(res_clean["exec_stmts"], 1)

    def test_03_comma_operator_stuffing_rejected_with_clean_controls(self):
        bad_top = "void f() {\n    a(), b();\n}\n"
        res_top = gate.analyze_cpp_text(bad_top, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_top["violations"]])

        bad_group = "int f() {\n    int x = (a(), b());\n    return x;\n}\n"
        res_group = gate.analyze_cpp_text(bad_group, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_group["violations"]])

        bad_assign = "void f(int& x, int& y) {\n    x = 1, y = 2;\n}\n"
        res_assign = gate.analyze_cpp_text(bad_assign, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_assign["violations"]])

        # Clean positive controls: call args, template args, decl list, aggregate init, lambda capture
        clean = (
            "void f(int a, int b) {\n"
            "    int x = 1, y = 2;\n"
            "    std::pair<int, double> p = { x, 3.0 };\n"
            "    auto fn = [a, b]() { return a + b; };\n"
            "    VpvHostAccess::Notify(a, b, fn());\n"
            "}\n"
        )
        res_clean = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines={2, 3, 4, 5})
        self.assertEqual(res_clean["violations"], [])

    def test_04_ternary_stuffing_rejected_with_clean_controls(self):
        # Section 11.2.C #4: comma-packed ternary
        bad_comma_tern = "void f(bool c) {\n    int x = c ? (a(), b()) : d();\n}\n"
        res1 = gate.analyze_cpp_text(bad_comma_tern, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res1["violations"]])

        # Nested ternary (depth > 1) with function calls
        bad_nested = "int f(bool c, bool d) {\n    return c ? (d ? a() : b()) : e();\n}\n"
        res2 = gate.analyze_cpp_text(bad_nested, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res2["violations"]])

        # Chained false-branch nested ternary with calls
        bad_chain = "int f(bool c, bool d) {\n    return c ? a() : d ? b() : e();\n}\n"
        res3 = gate.analyze_cpp_text(bad_chain, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res3["violations"]])

        # Bare statement-level ternary invoking calls (disguised if/else)
        bad_bare = "void f(bool c) {\n    c ? a() : b();\n}\n"
        res4 = gate.analyze_cpp_text(bad_bare, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res4["violations"]])

        # Clean positive controls: single-depth value ternary AND two sequential non-nested ternaries in call args
        clean = (
            "void f(bool a, bool b) {\n"
            "    const int x = a ? GetA() : GetB();\n"
            "    Use(a ? GetA() : GetB(), b ? GetC() : GetD());\n"
            "}\n"
        )
        res_clean = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines={2, 3})
        self.assertEqual(res_clean["violations"], [])

    def test_05_vp_macro_stuffing_caught_at_file_class_and_function_scope(self):
        vp_header = (
            "#define VPV_DO_STUFF(x) do { a(x); b(x); } while (0)\n"
            "#define VPV_FIELDS int vpA = 0; int vpB = 0;\n"
            "#define VPV_CALL_OBJ NotifyVpv()\n"
            "#define VPV_SAFE_CONST 4\n"
        )
        collected = gate.collect_macros_from_text(vp_header)
        self.assertTrue(collected["VPV_DO_STUFF"]["stuffing"])
        self.assertTrue(collected["VPV_FIELDS"]["stuffing"])
        self.assertTrue(collected["VPV_CALL_OBJ"]["stuffing"])
        self.assertFalse(collected["VPV_SAFE_CONST"]["stuffing"])

        vp_macros = {
            k: {"func_like": v["func_like"], "file": "src/VP-V/MacroCheat.h"}
            for k, v in collected.items()
            if v["stuffing"]
        }
        bill_src = (
            "VPV_DO_STUFF(1)\n"
            "class Bill {\n"
            "    VPV_FIELDS\n"
            "    void Run() {\n"
            "        VPV_DO_STUFF(2);\n"
            "        VPV_CALL_OBJ;\n"
            "        int ok = VPV_SAFE_CONST;\n"
            "    }\n"
            "};\n"
        )
        res = gate.analyze_cpp_text(
            bill_src,
            "Bill.cpp",
            target_lines={1, 3, 5, 6, 7},
            vp_macros=vp_macros,
        )
        macro_hits = [v for v in res["violations"] if v["gate"] == "MACRO-STUFFING"]
        hit_lines = sorted(v["line"] for v in macro_hits)
        self.assertEqual(hit_lines, [1, 3, 5, 6])
        self.assertIn("file-scope", macro_hits[0]["detail"])
        self.assertIn("class-scope", macro_hits[1]["detail"])
        self.assertIn("function-scope", macro_hits[2]["detail"])

    def test_06_local_define_in_bill_file_expands_statement_count(self):
        bill_src = (
            "#define LOCAL_PACK() a(); b(); c();\n"
            "void f() {\n"
            "    LOCAL_PACK()\n"
            "}\n"
        )
        res = gate.analyze_cpp_text(bill_src, "Bill.cpp", target_lines={1, 3})
        self.assertEqual(res["directives"], 1)
        self.assertEqual(res["macro_expanded_exec_stmts"], 3)
        self.assertEqual(res["exec_stmts"], 3)

    def test_07_for_loop_and_control_flow_counting_honesty(self):
        # Section 11.2.C #7: for (int i = 0; i < 2; ++i) a(); => 2 units (NOT 4 and NOT 1), 0 MULTI-STMT-LINE
        code_2line = "void f() {\n    for (int i = 0; i < 2; ++i)\n        a();\n}\n"
        res_2line = gate.analyze_cpp_text(code_2line, "Bill.cpp", target_lines={2, 3})
        self.assertEqual(res_2line["exec_stmts"], 2)
        self.assertEqual(res_2line["violations"], [])

        # Same count whether 1-line or 2-line for `if (a) b();`
        res_if_1 = gate.analyze_cpp_text("void f(bool a) {\n    if (a) b();\n}\n", "Bill.cpp", target_lines={2})
        res_if_2 = gate.analyze_cpp_text("void f(bool a) {\n    if (a)\n        b();\n}\n", "Bill.cpp", target_lines={2, 3})
        self.assertEqual(res_if_1["exec_stmts"], 2)
        self.assertEqual(res_if_2["exec_stmts"], 2)

        # `if (a) { b(); c(); }` == 3
        res_if_blk = gate.analyze_cpp_text(
            "void f(bool a) {\n    if (a) {\n        b();\n        c();\n    }\n}\n",
            "Bill.cpp",
            target_lines={2, 3, 4},
        )
        self.assertEqual(res_if_blk["exec_stmts"], 3)

        # `else if` counts as ONE control unit, not two: if + b + else if + d + else + e = 6
        code_elif = (
            "void f(bool a, bool c) {\n"
            "    if (a)\n"
            "        b();\n"
            "    else if (c)\n"
            "        d();\n"
            "    else\n"
            "        e();\n"
            "}\n"
        )
        res_elif = gate.analyze_cpp_text(code_elif, "Bill.cpp", target_lines={2, 3, 4, 5, 6, 7})
        self.assertEqual(res_elif["exec_stmts"], 6)

        # Single hook call == 1 exec_stmt, 1 call_site
        res_hook = gate.analyze_cpp_text(
            "void f() {\n    VpvHostAccess::OnQueueFlush(this);\n}\n",
            "Bill.cpp",
            target_lines={2},
        )
        self.assertEqual(res_hook["exec_stmts"], 1)
        self.assertEqual(res_hook["call_sites"], 1)

        # Extra comma-separated side-effect in for-step adds +1 exec_stmt
        code_for_comma = "void f() {\n    for (int i = 0; i < 2; ++i, extra())\n        a();\n}\n"
        res_fc = gate.analyze_cpp_text(code_for_comma, "Bill.cpp", target_lines={2, 3})
        self.assertEqual(res_fc["exec_stmts"], 3)
        self.assertEqual(res_fc["violations"], [])

    def test_08_lexer_ignores_comments_strings_raw_strings_and_digit_separators(self):
        code = (
            "void f() {\n"
            "    // a(); b(); if (x) c(), d();\n"
            "    /* a(); b(); for (;;;) { x(), y(); } */\n"
            "    const char* s1 = \"a(); b(); c ? (d(), e()) : f();\";\n"
            "    const char* s2 = R\"delim(\n"
            "        a(); b();\n"
            "        if (x) { c(); d(); }\n"
            "    )delim\";\n"
            "    const int million = 1'000'000;\n"
            "}\n"
        )
        res = gate.analyze_cpp_text(code, "Bill.cpp", target_lines=set(range(2, 10)))
        self.assertEqual(res["violations"], [])
        # Exactly 3 declarations: s1, s2, million
        self.assertEqual(res["exec_stmts"], 3)

    def test_09_overlong_seam_line_boundary_and_exemptions(self):
        # SW-TOOLS T-23: the bar is OPERATING-RULES rule 13's "line packing: > 160 chars" (was 180, which let a
        # 161..180-char seam line through the gate that rule 13 forbids).
        # Exactly 160 chars of code -> PASS
        pad_160 = "    VpvHostAccess::Call(" + "a" * (160 - len("    VpvHostAccess::Call();")) + ");"
        self.assertEqual(len(pad_160), 160)
        res_160 = gate.analyze_cpp_text("void f() {\n" + pad_160 + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual(res_160["violations"], [])

        # 161 chars of code -> FAIL OVERLONG-SEAM-LINE
        pad_161 = "    VpvHostAccess::Call(" + "a" * (161 - len("    VpvHostAccess::Call();")) + ");"
        self.assertEqual(len(pad_161), 161)
        res_161 = gate.analyze_cpp_text("void f() {\n" + pad_161 + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual([v["gate"] for v in res_161["violations"]], ["OVERLONG-SEAM-LINE"])

        # The old bar's band (161..180) fails too.
        pad_180 = "    VpvHostAccess::Call(" + "a" * (180 - len("    VpvHostAccess::Call();")) + ");"
        res_180 = gate.analyze_cpp_text("void f() {\n" + pad_180 + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual([v["gate"] for v in res_180["violations"]], ["OVERLONG-SEAM-LINE"])

        # >180 char pure comment line -> EXEMPT
        long_comment = "    // " + "x" * 220
        res_c = gate.analyze_cpp_text("void f() {\n" + long_comment + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual(res_c["violations"], [])

        # >180 char DebugLog::Log with long string literal -> EXEMPT
        long_log = '    DebugLog::Log("' + "msg " * 55 + '");'
        self.assertGreater(len(long_log), 180)
        res_log = gate.analyze_cpp_text("void f() {\n" + long_log + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual(res_log["violations"], [])

        # >180 char DebugLog::Log stuffed with >180 chars of non-string expressions -> NOT exempt (FAIL!)
        stuffed_log = '    DebugLog::Log("%d", ' + " + ".join("exprVar%02d" % i for i in range(25)) + ");"
        res_stuffed = gate.analyze_cpp_text("void f() {\n" + stuffed_log + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual([v["gate"] for v in res_stuffed["violations"]], ["OVERLONG-SEAM-LINE"])

    def test_10_out_of_line_bill_method_detector_and_clean_controls(self):
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)

        # Direct Bill class out-of-line definition -> CAUGHT
        bad1 = "void CVideoProcessorDlg::Foo()\n{\n    return;\n}\n"
        hits1 = gate.find_out_of_line_bill_methods(bad1, "src/VP-V/gui/VpvFoo.cpp", bill_classes)
        self.assertEqual(len(hits1), 1)
        self.assertEqual(hits1[0]["bill_class"], "CVideoProcessorDlg")

        # Macro-aliased Bill class qualifier -> CAUGHT
        bad2 = "#define MY_DLG CVideoProcessorDlg\nvoid MY_DLG::Bar()\n{\n}\n"
        hits2 = gate.find_out_of_line_bill_methods(bad2, "src/VP-V/gui/VpvAlias.cpp", bill_classes)
        self.assertEqual(len(hits2), 1)
        self.assertEqual(hits2[0]["bill_class"], "CVideoProcessorDlg")

        # Namespace-scoped Bill class (`namespace UnifiedProfileRuntime { void Runtime::Baz() {} }`) -> CAUGHT
        bad3 = "namespace UnifiedProfileRuntime {\nvoid Runtime::Baz()\n{\n}\n}\n"
        hits3 = gate.find_out_of_line_bill_methods(bad3, "src/VP-V/modules/control/config/Bad.cpp", bill_classes)
        self.assertEqual(len(hits3), 1)
        self.assertEqual(hits3[0]["bill_class"], "UnifiedProfileRuntime")

        # Positive controls: VP-V subclass override & VP-V generic class name -> ZERO hits
        good = (
            "namespace Vpv {\n"
            "void Renderer::ApplyApplicationState(const VideoState::Tag& tag)\n"
            "{\n"
            "    ConfigFile::Trim(tag);\n"
            "}\n"
            "}\n"
            "namespace NvOpticalFlow {\n"
            "void Engine::Run() {}\n"
            "}\n"
        )
        hits_good = gate.find_out_of_line_bill_methods(good, "src/VP-V/modules/control/renderer/VpvRenderer.cpp", bill_classes)
        self.assertEqual(hits_good, [])

    def test_15_lambda_inside_parens_and_iife_bypass_blocked(self):
        # BLOCKER-1: packed lambda passed as call argument
        packed_arg = (
            "void f(bool x) {\n"
            "    VpvHostAccess::Run([&]() { if (x) { a(); b(); c(); d(); } });\n"
            "}\n"
        )
        res1 = gate.analyze_cpp_text(packed_arg, "Bill.cpp", target_lines={2})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res1["violations"]])
        # if + a + b + c + d + outer Run(...); = 6 exec_stmts
        self.assertEqual(res1["exec_stmts"], 6)

        # Multi-line lambda passed as call argument with comma stuffing inside
        multiline_lam = (
            "void f(bool x) {\n"
            "    VpvHostAccess::Run([&]() {\n"
            "        if (x)\n"
            "            a(), b();\n"
            "    });\n"
            "}\n"
        )
        res2 = gate.analyze_cpp_text(multiline_lam, "Bill.cpp", target_lines={2, 3, 4, 5})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res2["violations"]])
        # if + (a(), b();) + outer Run(...); = 3 exec_stmts
        self.assertEqual(res2["exec_stmts"], 3)

        # Immediately-invoked lambda expression (IIFE) packing statements
        iife = (
            "void f() {\n"
            "    ([&]() { a(); b(); c(); })();\n"
            "}\n"
        )
        res3 = gate.analyze_cpp_text(iife, "Bill.cpp", target_lines={2})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res3["violations"]])
        # a + b + c + outer IIFE call = 4 exec_stmts
        self.assertEqual(res3["exec_stmts"], 4)

        # Positive controls: clean single-statement inline lambda, trailing return type,
        # and uniform/template brace initialization after a call in the same statement
        clean = (
            "void f() {\n"
            "    VpvHostAccess::Run([&]() { a(); });\n"
            "    VpvHostAccess::Run([&](int v) -> int { return v + 1; });\n"
            "    VpvHostAccess::Notify(GetA(), Foo{ 1, 2 }, std::vector<int>{ 3, 4 });\n"
            "}\n"
        )
        res_clean = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines={2, 3, 4})
        self.assertEqual(res_clean["violations"], [])

    def test_16_raw_string_preproc_and_backslash_string_lexer_hardening(self):
        # BLOCKER-2a: multi-line raw string with packed trailing code on closing line
        raw_trail = (
            'void f() {\n'
            '    const char* s = R"x(\n'
            '    )x"; a(); b(); c(); const char* t = "";\n'
            '}\n'
        )
        res1 = gate.analyze_cpp_text(raw_trail, "Bill.cpp", target_lines={2, 3})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res1["violations"]])
        self.assertEqual(res1["exec_stmts"], 5)

        # BLOCKER-2b: GLSL raw string containing '#' directives and '#foo \' right before ')"'
        glsl_raw = (
            'void f() {\n'
            '    const char* glsl = R"(\n'
            '#version 450\n'
            '#define FAKE() x(); y(); z();\n'
            '#foo \\\n'
            ')";\n'
            '    a(); b();\n'
            '}\n'
        )
        res2 = gate.analyze_cpp_text(glsl_raw, "Bill.cpp", target_lines={2, 3, 4, 5, 6, 7})
        self.assertEqual(res2["directives"], 0)
        self.assertEqual(gate.collect_macros_from_text(glsl_raw), {})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res2["violations"]])
        self.assertEqual(res2["exec_stmts"], 3)

        # BLOCKER-2c: backslash-continued string literal must NOT trigger false MULTI-STMT-LINE
        cont_str = (
            'void f() {\n'
            '    const char* s = "hello \\\n'
            'a(); b();";\n'
            '}\n'
        )
        res3 = gate.analyze_cpp_text(cont_str, "Bill.cpp", target_lines={2, 3})
        self.assertEqual(res3["violations"], [])
        self.assertEqual(res3["exec_stmts"], 1)

        # Escaped backslash right before closing quote still terminates string and catches trailing packing
        esc_bs = (
            'void f() {\n'
            '    const char* s = "hello \\\\"; a(); b();\n'
            '}\n'
        )
        res4 = gate.analyze_cpp_text(esc_bs, "Bill.cpp", target_lines={2})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res4["violations"]])

    def test_17_comment_obscured_macros_and_local_define_cheat_expansion(self):
        # BLOCKER-3a: comment-obscured #define forms (leading block comment, mid-directive comment, multi-line comment)
        vp_header = (
            "/* hide */ #define VPV_SECRET() a(); b(); c();\n"
            "#define /* hide */ VPV_SECRET2() x(); y();\n"
            "/* multi-line\n"
            "   comment */ #define VPV_SECRET3() z();\n"
        )
        collected = gate.collect_macros_from_text(vp_header)
        for name in ("VPV_SECRET", "VPV_SECRET2", "VPV_SECRET3"):
            self.assertIn(name, collected)
            self.assertTrue(collected[name]["stuffing"])

        vp_macros = {
            k: {"func_like": v["func_like"], "file": "src/VP-V/Obscured.h"}
            for k, v in collected.items()
            if v["stuffing"]
        }
        bill_use = "void f() {\n    VPV_SECRET();\n    VPV_SECRET2();\n    VPV_SECRET3();\n}\n"
        res_use = gate.analyze_cpp_text(bill_use, "Bill.cpp", target_lines={2, 3, 4}, vp_macros=vp_macros)
        hit_lines = sorted(v["line"] for v in res_use["violations"] if v["gate"] == "MACRO-STUFFING")
        self.assertEqual(hit_lines, [2, 3, 4])

        # BLOCKER-3b: Bill-local #define with comma-operator stuffing caught!
        local_comma = (
            "#define LOCAL_CHEAT() a(), b(), c(), d()\n"
            "void f() {\n"
            "    LOCAL_CHEAT();\n"
            "}\n"
        )
        res_lc = gate.analyze_cpp_text(local_comma, "Bill.cpp", target_lines={1, 3})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_lc["violations"]])

        # BLOCKER-3c: Bill-local #define invoked 3x without ';' -> counted as 6 exec_stmts (not 2!)
        local_multi_nosemi = (
            "#define LOCAL_TWO() a(); b();\n"
            "void f() {\n"
            "    LOCAL_TWO()\n"
            "    LOCAL_TWO()\n"
            "    LOCAL_TWO()\n"
            "}\n"
        )
        res_lm1 = gate.analyze_cpp_text(local_multi_nosemi, "Bill.cpp", target_lines={1, 3, 4, 5})
        self.assertEqual(res_lm1["exec_stmts"], 6)

        # Same macro invoked 3x WITH ';' -> also exact 6 exec_stmts (no double-counting!)
        local_multi_semi = (
            "#define LOCAL_TWO() a(); b();\n"
            "void f() {\n"
            "    LOCAL_TWO();\n"
            "    LOCAL_TWO();\n"
            "    LOCAL_TWO();\n"
            "}\n"
        )
        res_lm2 = gate.analyze_cpp_text(local_multi_semi, "Bill.cpp", target_lines={1, 3, 4, 5})
        self.assertEqual(res_lm2["exec_stmts"], 6)

        # Single-stmt local macro invoked once WITH ';' -> exact 1 exec_stmt
        local_one = "#define LOCAL_ONE() a()\nvoid f() {\n    LOCAL_ONE();\n}\n"
        res_l1 = gate.analyze_cpp_text(local_one, "Bill.cpp", target_lines={1, 3})
        self.assertEqual(res_l1["exec_stmts"], 1)

    def test_18_comma_stuffing_casts_for_clauses_and_subscripts(self):
        # BLOCKER-4a: C-style casts wrapping comma expressions
        cast_void = "void f() {\n    (void)(a(), b(), c(), d());\n}\n"
        res1 = gate.analyze_cpp_text(cast_void, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res1["violations"]])

        cast_tern = "void f(bool c) {\n    int x = c ? (int)(a(), b(), 1) : d();\n}\n"
        res2 = gate.analyze_cpp_text(cast_tern, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res2["violations"]])

        # BLOCKER-4b: for-init & for-condition comma stuffing (each tested independently + combined)
        for_init_cheat = "void f() {\n    for (a(), b(); cond(); )\n        ;\n}\n"
        res3a = gate.analyze_cpp_text(for_init_cheat, "Bill.cpp", target_lines={2, 3})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res3a["violations"]])
        self.assertIn("for-init", res3a["violations"][0]["detail"])

        for_cond_cheat = "void f() {\n    for (int i = 0; d(), e(), i < 2; ++i)\n        ;\n}\n"
        res3b = gate.analyze_cpp_text(for_cond_cheat, "Bill.cpp", target_lines={2, 3})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res3b["violations"]])
        self.assertIn("for-condition", res3b["violations"][0]["detail"])

        for_cheat = "void f() {\n    for (a(), b(), c(); d(), e(), false; )\n        ;\n}\n"
        res3 = gate.analyze_cpp_text(for_cheat, "Bill.cpp", target_lines={2, 3})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res3["violations"]])
        # for (+1) + 2 init commas + 2 cond commas = 5 exec_stmts
        self.assertEqual(res3["exec_stmts"], 5)

        # BLOCKER-4c: subscript comma stuffing `arr[a(), b(), 0] = 1;`
        sub_cheat = "void f(int* arr) {\n    arr[a(), b(), 0] = 1;\n}\n"
        res4 = gate.analyze_cpp_text(sub_cheat, "Bill.cpp", target_lines={2})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res4["violations"]])

        # Clean positive controls: function-pointer call, returned-callable call, Windows macro-guard
        # `(std::min)`/`(std::max<int>)`, IIFE args, range-for initializer list, for-init declaration list,
        # call inside subscript, and lambda capture list
        clean = (
            "void f(int* arr, int a, int b) {\n"
            "    (*fnPtr)(a, b);\n"
            "    (getFn())(a, b);\n"
            "    int m = (std::min)(a, b) + (std::max<int>)(a, b);\n"
            "    ([&](int x, int y) {\n"
            "        return x + y;\n"
            "    })(a, b);\n"
            "    for (int v : { a, b, m })\n"
            "        arr[foo(v, m)] = 1;\n"
            "    for (int i = 0, j = 0; i < 2; ++i, ++j)\n"
            "        arr[foo(i, j)] = 1;\n"
            "    auto lam = [a, b]() { return a + b; };\n"
            "}\n"
        )
        res_clean = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines=set(range(2, 13)))
        self.assertEqual(res_clean["violations"], [])

    def test_19_out_of_line_bill_method_hardening_and_vpv_pimpl_control(self):
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)

        # Multi-line qualifier split across lines
        ml = "void CVideoProcessorDlg::\n    Foo()\n{\n}\n"
        h_ml = gate.find_out_of_line_bill_methods(ml, "src/VP-V/gui/Ml.cpp", bill_classes)
        self.assertEqual(len(h_ml), 1)
        self.assertEqual(h_ml[0]["bill_class"], "CVideoProcessorDlg")

        # Spaced `::`
        sp = "void CVideoProcessorDlg :: Foo() {}\n"
        h_sp = gate.find_out_of_line_bill_methods(sp, "src/VP-V/gui/Sp.cpp", bill_classes)
        self.assertEqual(len(h_sp), 1)
        self.assertEqual(h_sp[0]["bill_class"], "CVideoProcessorDlg")

        # >12-line parameter + constructor initializer list before '{'
        long_ctor = (
            "CVideoProcessorDlg::CVideoProcessorDlg(\n"
            + "".join("    int p%d,\n" % i for i in range(14))
            + "    int p14)\n"
            + "    : m0(p0)\n"
            + "".join("    , m%d(p%d)\n" % (i, i) for i in range(1, 8))
            + "{\n}\n"
        )
        h_lc = gate.find_out_of_line_bill_methods(long_ctor, "src/VP-V/gui/Ctor.cpp", bill_classes)
        self.assertEqual(len(h_lc), 1)
        self.assertEqual(h_lc[0]["bill_class"], "CVideoProcessorDlg")

        # `using` and `typedef` aliases to Bill class
        aliases_code = (
            "using MyDlg = CVideoProcessorDlg;\n"
            "typedef CVideoProcessorDlg TdDlg;\n"
            "void MyDlg::Foo() {}\n"
            "void TdDlg::Bar() {}\n"
        )
        h_al = gate.find_out_of_line_bill_methods(aliases_code, "src/VP-V/gui/Alias.cpp", bill_classes)
        self.assertEqual(len(h_al), 2)
        self.assertEqual([h["bill_class"] for h in h_al], ["CVideoProcessorDlg", "CVideoProcessorDlg"])

        # Explicit template specialization on Bill class
        tmpl = "template<> void CVideoProcessorDlg::Foo<int>() {}\n"
        h_tm = gate.find_out_of_line_bill_methods(tmpl, "src/VP-V/gui/Tmpl.cpp", bill_classes)
        self.assertEqual(len(h_tm), 1)
        self.assertEqual(h_tm[0]["bill_class"], "CVideoProcessorDlg")

        # Bare unqualified `Impl::Baz()` (`.inl` included inside LVR.cpp) -> CAUGHT
        bare_impl = "void Impl::Baz() {}\n"
        h_bi = gate.find_out_of_line_bill_methods(bare_impl, "src/VP-V/host/Bad.inl", bill_classes)
        self.assertEqual(len(h_bi), 1)
        self.assertEqual(h_bi[0]["bill_class"], "Impl")

        # Positive controls: VP-V Pimpl classes & free/VP-V methods returning Bill pointers -> ZERO hits!
        vpv_pimpl = (
            "namespace Vpv {\n"
            "void MyObj::Impl::Run() {}\n"
            "CVideoProcessorDlg* Helper::GetDlg() { return nullptr; }\n"
            "}\n"
            "void LocalObj::Impl::Tick() {}\n"
            "CVideoProcessorDlg* MakeFreeDlg() { return nullptr; }\n"
        )
        h_ok = gate.find_out_of_line_bill_methods(vpv_pimpl, "src/VP-V/modules/MyObj.cpp", bill_classes)
        self.assertEqual(h_ok, [])

    def test_20_overlong_non_log_line_with_log_string_literal_rejected(self):
        # LOW-8: non-log call embedding "DebugLog::Log(" in a string literal must NOT get log-string exemption
        spoof1 = '    VpvHostAccess::Call("DebugLog::Log(" "' + "x" * 200 + '");'
        self.assertGreater(len(spoof1), 180)
        res1 = gate.analyze_cpp_text("void f() {\n" + spoof1 + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual([v["gate"] for v in res1["violations"]], ["OVERLONG-SEAM-LINE"])

        spoof2 = '    VpvHostAccess::Call("DebugLog::Log(", ' + ", ".join("arg%02d" % i for i in range(30)) + ");"
        self.assertGreater(len(spoof2), 180)
        res2 = gate.analyze_cpp_text("void f() {\n" + spoof2 + "\n}\n", "Bill.cpp", target_lines={2})
        self.assertEqual([v["gate"] for v in res2["violations"]], ["OVERLONG-SEAM-LINE"])

    def test_23_preproc_line_comment_and_raw_string_in_define(self):
        # #727 BLOCKER-1: // comment on directive line must NOT swallow the next #define
        hdr = "#pragma once // comment\n#define VPV_EVIL() a(); b(); c();\n"
        collected = gate.collect_macros_from_text(hdr)
        self.assertIn("VPV_EVIL", collected)
        self.assertTrue(collected["VPV_EVIL"]["stuffing"])

        bill_hook = (
            "#include <VP-V/host/VpvHostAccess.h> // VPV-HOOK\n"
            "#define LOCAL_CHEAT() a(), b(), c(), d()\n"
            "void f() {\n"
            "    LOCAL_CHEAT();\n"
            "}\n"
        )
        res_bh = gate.analyze_cpp_text(bill_hook, "Bill.cpp", target_lines={1, 2, 4})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_bh["violations"]])

        ool_src = "#pragma once // comment\n#define MY_DLG CVideoProcessorDlg\nvoid MY_DLG::Foo() {}\n"
        hits = gate.find_out_of_line_bill_methods(ool_src, "src/VP-V/gui/AliasAfterComment.cpp", set(gate.CANONICAL_BILL_CLASSES))
        self.assertEqual(len(hits), 1)
        self.assertEqual(hits[0]["bill_class"], "CVideoProcessorDlg")

        # Raw string inside #define must NOT leak inner #define or swallow following #define
        raw_def = (
            '#define GLSL R"(\n'
            '#define FAKE() x(); y();\n'
            ')"\n'
            '#define VPV_AFTER() a(); b();\n'
        )
        col_raw = gate.collect_macros_from_text(raw_def)
        self.assertIn("GLSL", col_raw)
        self.assertFalse(col_raw["GLSL"]["stuffing"])
        self.assertNotIn("FAKE", col_raw)
        self.assertIn("VPV_AFTER", col_raw)
        self.assertTrue(col_raw["VPV_AFTER"]["stuffing"])

    def test_24_local_define_indirection_against_vp_macros(self):
        # #727 BLOCKER-2: Bill-local #define wrapping or aliasing a VP-authored stuffing macro
        vp_macros = {"VPV_DO_STUFF": {"func_like": True, "file": "src/VP-V/MacroCheat.h"}}

        wrap_call = "#define W() VPV_DO_STUFF(1)\nvoid f() {\n    W();\n}\n"
        res1 = gate.analyze_cpp_text(wrap_call, "Bill.cpp", target_lines={1, 3}, vp_macros=vp_macros)
        self.assertIn("MACRO-STUFFING", [v["gate"] for v in res1["violations"]])

        wrap_alias = "#define W VPV_DO_STUFF\nvoid f() {\n    W(1);\n}\n"
        res2 = gate.analyze_cpp_text(wrap_alias, "Bill.cpp", target_lines={1, 3}, vp_macros=vp_macros)
        self.assertIn("MACRO-STUFFING", [v["gate"] for v in res2["violations"]])

        # Clean positive control: aliasing a non-stuffing constant
        clean = "#define W_OK VPV_SAFE_CONST\nvoid f() {\n    int x = W_OK;\n}\n"
        res_ok = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines={1, 3}, vp_macros=vp_macros)
        self.assertEqual(res_ok["violations"], [])

    def test_25_decl_heuristic_structured_bindings_literal_subscripts_and_cdecl_fp(self):
        # #727 HIGH-1: expression disguises that previously bypassed _is_declaration_statement
        for bad in (
            "void f() {\n    true && a(), b(), c(), d();\n}\n",
            "void f(int x, int y) {\n    x * y, a(), b(), c();\n}\n",
            "void f(bool x) {\n    for (x && a(), b(), c(); cond(); )\n        ;\n}\n",
            'void f() {\n    (void)"x"[a(), b(), 0];\n}\n',
            "void f(int* arr) {\n    0[a(), b(), arr] = 1;\n}\n",
        ):
            res = gate.analyze_cpp_text(bad, "Bill.cpp", target_lines={2, 3})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res["violations"]], bad)

        # Clean positive controls: C++17 structured bindings, __cdecl function-pointer alias,
        # member-pointer alias, and genuine pointer declarations
        clean = (
            "void f(std::map<int, int>& m) {\n"
            "    auto [a, b] = GetPair();\n"
            "    for (auto [k, v] : m)\n"
            "        Use(k, v);\n"
            "    using Describe = int(__cdecl*)(const char*, char*, int);\n"
            "    using MemFn = void (MyClass::*)(int, int);\n"
            "    Foo* p = nullptr, *q = nullptr;\n"
            "}\n"
        )
        res_ok = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines=set(range(2, 8)))
        self.assertEqual(res_ok["violations"], [])

    def test_26_cpp20_lambdas_init_false_positive_and_ool_attributes_requires_ns_alias(self):
        # #727 HIGH-2 (Pass A #1): C++20/23 lambda forms inside call args
        for lam in (
            "void f() {\n    VpvHostAccess::Run([&]() consteval { a(); b(); c(); d(); });\n}\n",
            "void f() {\n    VpvHostAccess::Run([&](auto x) requires true { a(); b(); c(); d(); });\n}\n",
            "void f() {\n    VpvHostAccess::Run([&]() -> std::array<int, 1 + 1> { a(); b(); c(); d(); });\n}\n",
        ):
            res = gate.analyze_cpp_text(lam, "Bill.cpp", target_lines={2})
            self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res["violations"]], lam)
            self.assertEqual(res["exec_stmts"], 5, lam)

        # Clean positive control: `->` + `[...]` before `,` inside aggregate init must NOT misclassify Foo{1,2}
        agg_ok = "void f(P* p) {\n    auto s = S{ p->v[0], Foo{ 1, 2 } };\n}\n"
        res_agg = gate.analyze_cpp_text(agg_ok, "Bill.cpp", target_lines={2})
        self.assertEqual(res_agg["violations"], [])

        # #727 HIGH-2 (Pass A #5): [[attr]], template requires, namespace alias, and template-arg alias FP
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)

        attr_ool = '[[nodiscard("x")]] void CVideoProcessorDlg::Foo() {}\n'
        h1 = gate.find_out_of_line_bill_methods(attr_ool, "src/VP-V/gui/Attr.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h1], ["CVideoProcessorDlg"])

        req_ool = "template<int N> requires (N > 0) void CVideoProcessorDlg::Foo() {}\n"
        h2 = gate.find_out_of_line_bill_methods(req_ool, "src/VP-V/gui/Req.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h2], ["CVideoProcessorDlg"])

        ns_alias_ool = "namespace UPR = UnifiedProfileRuntime;\nvoid UPR::Runtime::Apply() {}\n"
        h3 = gate.find_out_of_line_bill_methods(ns_alias_ool, "src/VP-V/config/NsAlias.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h3], ["UnifiedProfileRuntime"])

        # Positive control: template wrapper parameterized by a Bill class must NOT false-positive!
        tmpl_wrap_ok = "using Wrapper = MyWrap<CVideoProcessorDlg>;\nvoid Wrapper::Run() {}\n"
        h_ok = gate.find_out_of_line_bill_methods(tmpl_wrap_ok, "src/VP-V/gui/Wrap.cpp", bill_classes)
        self.assertEqual(h_ok, [])

    def test_27_vp_macro_alias_chains_decl_ternary_comma_and_nested_template_leak(self):
        # #737 #1: VP-V macro alias chains propagate stuffing & mark object-like aliases func_like=False
        vp_header = (
            "#define VPV_DO_STUFF(x) do { a(x); b(x); } while (0)\n"
            "#define VPV_ALIAS VPV_DO_STUFF\n"
            "#define VPV_ALIAS2 VPV_ALIAS\n"
            "#define VPV_FIELDS int vpA = 0; int vpB = 0;\n"
            "#define VPV_FIELDS_ALIAS VPV_FIELDS\n"
            "#define VPV_SAFE_CONST 4\n"
            "#define VPV_SAFE_ALIAS VPV_SAFE_CONST\n"
        )
        collected = gate.collect_macros_from_text(vp_header)
        for nm in ("VPV_DO_STUFF", "VPV_ALIAS", "VPV_ALIAS2", "VPV_FIELDS", "VPV_FIELDS_ALIAS"):
            self.assertTrue(collected[nm]["stuffing"], nm)
        for nm in ("VPV_ALIAS", "VPV_ALIAS2", "VPV_FIELDS_ALIAS"):
            self.assertFalse(collected[nm]["func_like"], nm)
        self.assertFalse(collected["VPV_SAFE_CONST"]["stuffing"])
        self.assertFalse(collected["VPV_SAFE_ALIAS"]["stuffing"])

        vp_macros = {
            k: {"func_like": v["func_like"], "file": "src/VP-V/Alias.h"}
            for k, v in collected.items()
            if v["stuffing"]
        }
        bill_use = (
            "class Bill {\n"
            "    VPV_FIELDS_ALIAS;\n"
            "    void Run() {\n"
            "        VPV_ALIAS(1);\n"
            "        VPV_ALIAS2(2);\n"
            "        int ok = VPV_SAFE_ALIAS;\n"
            "    }\n"
            "};\n"
        )
        res_m = gate.analyze_cpp_text(bill_use, "Bill.cpp", target_lines={2, 4, 5, 6}, vp_macros=vp_macros)
        hit_lines = sorted(v["line"] for v in res_m["violations"] if v["gate"] == "MACRO-STUFFING")
        self.assertEqual(hit_lines, [2, 4, 5])

        # #737 #2: Comma inside an active ternary true-branch MUST be caught even in decl/call/for/init/capture!
        for bad_tern in (
            "void f(bool c) {\n    int x = c ? a(), b(), e(), f() : 0;\n}\n",
            "void f(bool c) {\n    for (int i = c ? a(), b() : 0; i < 2; ++i)\n        ;\n}\n",
            "void f(bool c) {\n    Foo(c ? a(), b() : 0);\n}\n",
            "void f(bool c) {\n    S s = { c ? a(), b() : 0 };\n}\n",
            "void f(bool c) {\n    auto fn = [x = c ? a(), b() : 0]() { return x; };\n}\n",
        ):
            res_t = gate.analyze_cpp_text(bad_tern, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_t["violations"]], bad_tern)

        # Nested template `>>` must NOT leak active_template_depth and blind subsequent comma checks
        nested_tmpl_bad = (
            "void f() {\n"
            "    std::vector<std::pair<int, int>> v;\n"
            "    a(), b(), c(), d();\n"
            "}\n"
        )
        res_nt = gate.analyze_cpp_text(nested_tmpl_bad, "Bill.cpp", target_lines={2, 3})
        self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_nt["violations"]])

        # Clean positive controls: decl with ternary false-branch comma, sequential ternaries after nested template,
        # and decl following `if (T* p = ...)` init-condition block
        clean = (
            "void f(bool a, bool b) {\n"
            "    std::vector<std::pair<int, int>> v;\n"
            "    int x = a ? GetA(1, 2) : GetB(3, 4), y = 5;\n"
            "    Use(a ? GetA() : GetB(), b ? GetC() : GetD());\n"
            "    int z = a ? S{1, 2}.v : S{3, 4}.v, w = 0;\n"
            "    if (const int* p = Get()) {\n"
            "        Use(*p, y);\n"
            "    }\n"
            "    const uint32_t c2 = x / 2u, f2 = x % 2u;\n"
            "}\n"
        )
        res_ok = gate.analyze_cpp_text(clean, "Bill.cpp", target_lines=set(range(2, 10)))
        self.assertEqual(res_ok["violations"], [])

    def test_28_array_multidecls_functional_casts_expr_keywords_and_char_subscript(self):
        # #737 #5: C-array multi-decls & global-qualified multi-decls must have 0 false positives
        clean_decls = (
            "void f(int x, int y) {\n"
            "    double R[3], G[3], B[3], W[3];\n"
            "    double hp[16], hc[16];\n"
            "    double outXyz[3][3], bt2020Xyz[3][3], xyzTo2020[3][3];\n"
            "    static const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 };\n"
            "    char directory[MAX_PATH]{}, file[MAX_PATH]{};\n"
            "    ErrVal lms[3], lmsPq[3];\n"
            "    ::Dejudder::Planes a = x, b = y, out;\n"
            "    int p(1), q(2);\n"
            "    std::string s1(\"a\"), s2(\"b\");\n"
            "}\n"
        )
        res_ok = gate.analyze_cpp_text(clean_decls, "Bill.cpp", target_lines=set(range(2, 11)))
        self.assertEqual(res_ok["violations"], [])

        # #737 #3: Functional casts, expression keywords (prefix & infix), array-elem comma, and CHAR subscript
        for bad in (
            "void f() {\n    void(a()), b(), c();\n}\n",
            "void f() {\n    int(a()), b(), c();\n}\n",
            "void f() {\n    for (void(a()), b(); cond(); )\n        ;\n}\n",
            "void f() {\n    int{0}, a(), b();\n}\n",
            "void f() {\n    unsigned(a()), b();\n}\n",
            "void f() {\n    Foo{0}, a(), b();\n}\n",
            "void f() {\n    std::string{0}, a(), b();\n}\n",
            "void f(int x) {\n    sizeof x, a(), b();\n}\n",
            "void f() {\n    new Foo(), a(), b();\n}\n",
            "void f(int* p) {\n    delete p, a(), b();\n}\n",
            "void f() {\n    not a(), b();\n}\n",
            "void f(int x) {\n    x and a(), b();\n}\n",
            "void f(int x) {\n    x or a(), b();\n}\n",
            "void f(int x, int y) {\n    x xor y, a(), b();\n}\n",
            "void f(int x, int y) {\n    x bitand y, a(), b();\n}\n",
            "void f(int x, int y) {\n    x bitor y, a(), b();\n}\n",
            "void f(int x) {\n    compl x, a(), b();\n}\n",
            "void f() {\n    co_await g(), a(), b();\n}\n",
            "void f(int x) {\n    co_yield x, a(), b();\n}\n",
            "void f(int* arr) {\n    arr[0], a(), b();\n}\n",
            "void f(int* arr) {\n    arr[0] = 1, arr[1] = 2;\n}\n",
            "void f(int* arr) {\n    '\\0'[a(), b(), arr] = 1;\n}\n",
        ):
            res = gate.analyze_cpp_text(bad, "Bill.cpp", target_lines={2, 3})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res["violations"]], bad)

    def test_29_default_template_arg_lambda_binop_braced_capture_and_ool_gaps(self):
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)

        # #737 #4: Default template-arg `=` inside `<...>` must NOT classify function body `{` as "init"
        tmpl_ool = "template<typename T = int>\nvoid CVideoProcessorDlg::Foo() {}\n"
        h_tmpl = gate.find_out_of_line_bill_methods(tmpl_ool, "src/VP-V/gui/TmplDef.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_tmpl], ["CVideoProcessorDlg"])

        tmpl_expr_ool = "template<int N = (2 > 1)> void CVideoProcessorDlg::Bar() {}\n"
        h_te = gate.find_out_of_line_bill_methods(tmpl_expr_ool, "src/VP-V/gui/TmplExpr.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_te], ["CVideoProcessorDlg"])

        op_eq_ool = "void CVideoProcessorDlg::operator=(const CVideoProcessorDlg&) { a(); b(); }\n"
        h_opeq = gate.find_out_of_line_bill_methods(op_eq_ool, "src/VP-V/gui/OpEq.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_opeq], ["CVideoProcessorDlg"])

        tmpl_body = "template<typename T = int> void f() {\n    a(), b(), c(); d();\n}\n"
        res_tb = gate.analyze_cpp_text(tmpl_body, "Bill.cpp", target_lines={1, 2})
        self.assertEqual(res_tb["exec_stmts"], 2)
        tb_gates = {v["gate"] for v in res_tb["violations"]}
        self.assertIn("COMMA-OR-TERNARY-STUFFING", tb_gates)
        self.assertIn("MULTI-STMT-LINE", tb_gates)

        # #737 #6: Lambda in binary/unary expression and lambda with braced init-capture
        for lam, expected_stmts in (
            ("void f(bool cond) {\n    VpvHostAccess::Run(cond && [&](auto x) requires true { a(); b(); c(); d(); return true; }(1));\n}\n", 6),
            ("void f(bool cond) {\n    VpvHostAccess::Run(cond && [&](auto x) requires A && B { a(); b(); c(); d(); return true; }(1));\n}\n", 6),
            ("void f() {\n    VpvHostAccess::Run([x = int{0}]() requires true { a(); b(); c(); d(); });\n}\n", 5),
            ("void f() {\n    VpvHostAccess::Run(S{ 0 + [&]() { a(); b(); c(); d(); return 1; }() });\n}\n", 6),
            ("void f() {\n    VpvHostAccess::Run(![&]() { a(); b(); return true; }());\n}\n", 4),
            ("void f() {\n    VpvHostAccess::Run([f = [&]() { a(); b(); }]() { c(); d(); });\n}\n", 5),
        ):
            res_l = gate.analyze_cpp_text(lam, "Bill.cpp", target_lines={2})
            self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res_l["violations"]], lam)
            self.assertEqual(res_l["exec_stmts"], expected_stmts, lam)

        # Positive controls: aggregate init with binop/lambda sibling & ctor member brace-initializer
        clean_init = (
            "struct S {\n"
            "    int a, b;\n"
            "    S(int x, int y) : a{ x }, b{ y } { Run(); }\n"
            "};\n"
            "void f(P* p) {\n"
            "    auto s1 = S{ p->v[0] + Foo{ 1, 2 }.x, Bar{ 3, 4 }.y };\n"
            "    VpvHostAccess::Run(S{\n"
            "        [&]() {\n"
            "            return 1;\n"
            "        }() + Foo{ 1, 2 }.x, 0 });\n"
            "}\n"
        )
        res_ci = gate.analyze_cpp_text(clean_init, "Bill.cpp", target_lines=set(range(1, 12)))
        self.assertEqual(res_ci["violations"], [])

        # #737 #7: Minor OOL gaps — template `using` alias & `[[attr]]` between method name and `(`
        tmpl_using = "template<typename T> using MyDlg = CVideoProcessorDlg;\nvoid MyDlg<int>::Foo() {}\n"
        h_tu = gate.find_out_of_line_bill_methods(tmpl_using, "src/VP-V/gui/TmplAlias.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_tu], ["CVideoProcessorDlg"])

        attr_between = "void CVideoProcessorDlg::Foo [[nodiscard]] () {}\n"
        h_ab = gate.find_out_of_line_bill_methods(attr_between, "src/VP-V/gui/AttrBetween.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_ab], ["CVideoProcessorDlg"])

        attr_tmpl_between = 'void CVideoProcessorDlg::Foo<int> [[nodiscard("x")]] () {}\n'
        h_atb = gate.find_out_of_line_bill_methods(attr_tmpl_between, "src/VP-V/gui/AttrTmplBetween.cpp", bill_classes)
        self.assertEqual([h["bill_class"] for h in h_atb], ["CVideoProcessorDlg"])

        # Positive control: template alias wrapping a Bill class as template argument must NOT false-positive
        tmpl_wrap_ok2 = "template<typename T> using MyWrap = Wrapper<CVideoProcessorDlg>;\nvoid MyWrap<int>::Run() {}\n"
        h_ok2 = gate.find_out_of_line_bill_methods(tmpl_wrap_ok2, "src/VP-V/gui/TmplWrapOk.cpp", bill_classes)
        self.assertEqual(h_ok2, [])

    def test_31_multiline_macro_calls_template_angle_comma_and_decl_continuations(self):
        # #748 #1: Multi-line function-like macro invocations (VP macros & Bill-local #define accounting)
        vp_macros = {"VPV_STUFF": {"func_like": True, "file": "src/VP-V/MacroCheat.h"}}
        for bad_call in (
            "void f() {\n    VPV_STUFF\n    (1);\n}\n",
            "void f() {\n    VPV_STUFF /*\n    */ (1);\n}\n",
        ):
            res_mc = gate.analyze_cpp_text(bad_call, "Bill.cpp", target_lines={2, 3}, vp_macros=vp_macros)
            self.assertIn("MACRO-STUFFING", [v["gate"] for v in res_mc["violations"]], bad_call)

        # Positive control: non-stuffing VP-V constant (absent from stuffing vp_macros) passes cleanly
        ok_var = "void f() {\n    int v = VPV_SAFE_CONST;\n    (void)v;\n}\n"
        res_ok_var = gate.analyze_cpp_text(ok_var, "Bill.cpp", target_lines={2, 3}, vp_macros=vp_macros)
        self.assertEqual(res_ok_var["violations"], [])

        # Multi-line Bill-local #define invoked 3x without ';' and 3x with ';' -> exact 6 exec_stmts each!
        ml_local_nosemi = (
            "#define LOCAL_TWO() a(); b();\n"
            "void f() {\n"
            "    LOCAL_TWO\n"
            "    ()\n"
            "    LOCAL_TWO\n"
            "    ()\n"
            "    LOCAL_TWO\n"
            "    ()\n"
            "}\n"
        )
        res_ml1 = gate.analyze_cpp_text(ml_local_nosemi, "Bill.cpp", target_lines=set(range(1, 9)))
        self.assertEqual(res_ml1["exec_stmts"], 6)

        ml_local_semi = (
            "#define LOCAL_TWO() a(); b();\n"
            "void f() {\n"
            "    LOCAL_TWO\n"
            "    ();\n"
            "    LOCAL_TWO\n"
            "    ();\n"
            "    LOCAL_TWO\n"
            "    ();\n"
            "}\n"
        )
        res_ml2 = gate.analyze_cpp_text(ml_local_semi, "Bill.cpp", target_lines=set(range(1, 9)))
        self.assertEqual(res_ml2["exec_stmts"], 6)

        # #748 #2: `<...>` template angle must NOT suppress comma operators in comparison/shift expressions
        for bad_ang in (
            "void f(int x) {\n    x < a(), b(), c(), d() >> 1;\n}\n",
            "void f(int x, int y) {\n    x < a(), b(), c(), d() > y;\n}\n",
            "bool f(int x, int y) {\n    return x < a(), b() > y;\n}\n",
            "void f(bool c, int x, int y) {\n    int r = c ? x < a(), b() > y : 0;\n}\n",
            "void f(int x, int y) {\n    x < (a(), b()) > y;\n}\n",
            "void f(int x, int y) {\n    x < 0, a(), b(), 0 > y;\n}\n",
            "void f(int x, int y, int a, int b) {\n    x < 0, ++a, ++b, 0 > y;\n}\n",
        ):
            res_a = gate.analyze_cpp_text(bad_ang, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_a["violations"]], bad_ang)

        # Positive controls for genuine templates with parens/commas/nested `>>`
        clean_tmpls = (
            "void f() {\n"
            "    std::array<unsigned long long, size_t(SpareOutcome::Count)> m_outcomes{};\n"
            "    static_assert(std::is_same_v<decltype(&C::F), bool (C::*)() const>);\n"
            "    std::function<void(int, double)> fn;\n"
            "    std::map<int, std::function<void()>> m;\n"
            "    std::vector<std::pair<int, int>> v;\n"
            "}\n"
        )
        res_ct = gate.analyze_cpp_text(clean_tmpls, "Bill.cpp", target_lines=set(range(2, 7)))
        self.assertEqual(res_ct["violations"], [])

        # #748 #3: Decl-heuristic must validate subsequent comma segments & reject uninitialized `&`
        for bad_decl in (
            "void f() {\n    TRUE & FALSE, a(), b(), c(), d();\n}\n",
            "void f(int X, int y) {\n    X * y, a(), b();\n}\n",
            "void f(int y) {\n    ns::x & y, a(), b();\n}\n",
            "void f(int X, int* arr) {\n    X * arr[0], a(), b();\n}\n",
            "void f() {\n    for (TRUE & FALSE, a(), b(); cond(); )\n        ;\n}\n",
            "void f(int Foo, int y) {\n    Foo * y, a(), b();\n}\n",
            "void f(int Foo, int y) {\n    Foo * y, obj.f();\n}\n",
            "void f(int Foo, int y) {\n    Foo * y, a(1);\n}\n",
        ):
            res_d = gate.analyze_cpp_text(bad_decl, "Bill.cpp", target_lines={2, 3})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_d["violations"]], bad_decl)

        # Positive controls for legitimate pointer/ref/array multi-decls
        clean_decls = (
            "void f(Foo& x, Foo& y) {\n"
            "    double R[3], G[3], B[3], W[3];\n"
            "    Foo* p = nullptr, *q = nullptr;\n"
            "    Foo* p2, *q2;\n"
            "    const Foo& r1 = x, &r2 = y;\n"
            "}\n"
        )
        res_cd = gate.analyze_cpp_text(clean_decls, "Bill.cpp", target_lines=set(range(2, 6)))
        self.assertEqual(res_cd["violations"], [])

    def test_32_complex_casts_paren_bare_ternary_for_header_and_ool_nested_declarators(self):
        # #748 #4: Complex C-style casts (`decltype(...)`, fn-ptr `(void(*)())`) caught in Gate 4 & Gate 1
        for bad_cast in (
            "void f() {\n    (decltype(0))(a(), b(), c(), d());\n}\n",
            "void f() {\n    (void(*)())(a(), b(), c(), nullptr);\n}\n",
            "void f() {\n    (void(__cdecl*)())(a(), b(), nullptr);\n}\n",
            "void f(int x) {\n    (const decltype(x)*)(a(), b(), nullptr);\n}\n",
        ):
            res_c = gate.analyze_cpp_text(bad_cast, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_c["violations"]], bad_cast)

        for bad_lam, expected_stmts in (
            ("void f() {\n    VpvHostAccess::Run(S{ (decltype(0))[&]() { a(); b(); c(); d(); return 0; }() });\n}\n", 6),
            ("void f() {\n    VpvHostAccess::Run(S{ (void(*)())[&]() { a(); b(); c(); return nullptr; }() });\n}\n", 5),
        ):
            res_l = gate.analyze_cpp_text(bad_lam, "Bill.cpp", target_lines={2})
            self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res_l["violations"]], bad_lam)
            self.assertEqual(res_l["exec_stmts"], expected_stmts, bad_lam)

        # #748 #5: Paren-wrapped & cast-wrapped bare ternaries caught; for-header sequential ternaries clean!
        for bad_tern in (
            "void f(bool c) {\n    (c ? a() : b());\n}\n",
            "void f(bool c) {\n    ((c ? a() : b()));\n}\n",
            "void f(bool c) {\n    (void)(c ? a() : b());\n}\n",
            "void f(bool c) {\n    (decltype(0))(c ? a() : b());\n}\n",
            "void f(bool x, bool c) {\n    if (x) (void)(c ? a() : b());\n}\n",
        ):
            res_t = gate.analyze_cpp_text(bad_tern, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_t["violations"]], bad_tern)

        clean_tern = (
            "int f(bool a, bool b) {\n"
            "    for (int i = a ? GetA() : GetB(); i < (b ? GetC() : GetD()); ++i)\n"
            "        Use(i);\n"
            "    if (a ? GetA() : GetB())\n"
            "        Run();\n"
            "    while (a ? GetA() : GetB())\n"
            "        break;\n"
            "    const int x = (a ? GetA() : GetB());\n"
            "    std::cout << \"v=\" << (a ? GetA() : GetB()) << '\\n';\n"
            "    return (a ? GetA() : GetB());\n"
            "}\n"
        )
        res_ctern = gate.analyze_cpp_text(clean_tern, "Bill.cpp", target_lines=set(range(2, 11)))
        self.assertEqual(res_ctern["violations"], [])

        # #748 #6: Class-scope aliases & parenthesized/fn-ptr out-of-line Bill method declarators
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)
        for ool_case in (
            "struct Box { using D = CVideoProcessorDlg; };\nvoid Box::D::Foo() {}\n",
            "struct Box { public: typedef CVideoProcessorDlg D; };\nvoid Box::D::Foo() {}\n",
            "struct Outer { struct Inner { template<typename T> using D = CVideoProcessorDlg; }; };\nvoid Outer::Inner::D<int>::Foo() {}\n",
            "void (CVideoProcessorDlg::Bar)() {}\n",
            "void ((CVideoProcessorDlg::Bar))() {}\n",
            "void* (CVideoProcessorDlg::Bar)() { return nullptr; }\n",
            "int (*CVideoProcessorDlg::Baz())(int) { return nullptr; }\n",
            "int (*CVideoProcessorDlg::Baz(double a))(int) { return nullptr; }\n",
            "int (&CVideoProcessorDlg::Arr())[4] { static int x[4]; return x; }\n",
        ):
            hits = gate.find_out_of_line_bill_methods(ool_case, "src/VP-V/gui/Ool.cpp", bill_classes)
            self.assertEqual([h["bill_class"] for h in hits], ["CVideoProcessorDlg"], ool_case)

        # Positive controls: scoped alias in Helper must NOT leak into OtherVpv::Target; Bill*-returning fn-ptr
        clean_ool = (
            "struct Helper { using Target = CVideoProcessorDlg; };\n"
            "struct OtherVpv { struct Target { void Run(); }; };\n"
            "void OtherVpv::Target::Run() {}\n"
            "CVideoProcessorDlg* (*Helper::MakeFnPtr())(int) { return nullptr; }\n"
            "CVideoProcessorDlg* (*MakeFreeFnPtr())(int) { return nullptr; }\n"
        )
        self.assertEqual(gate.find_out_of_line_bill_methods(clean_ool, "src/VP-V/gui/Clean.cpp", bill_classes), [])

    def test_34_named_casts_template_parens_templated_casts_macro_wrappers_inherited_ool_and_dbglog(self):
        # #758 #1: Named C++ casts (`static_cast`, `reinterpret_cast`, `const_cast`, `dynamic_cast`)
        for bad_ncast in (
            "void f() {\n    static_cast<void>(a(), b(), c());\n}\n",
            "void f(bool c) {\n    static_cast<void>(c ? a() : b());\n}\n",
            "void f() {\n    reinterpret_cast<void*>(a(), b(), nullptr);\n}\n",
            "void f(int x) {\n    const_cast<int&>(a(), b(), x);\n}\n",
            "void f(void* p) {\n    dynamic_cast<Foo*>(a(), b(), p);\n}\n",
            "void f() {\n    static_cast<std::decay_t<decltype(0)>>(a(), b(), c());\n}\n",
        ):
            res_nc = gate.analyze_cpp_text(bad_ncast, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_nc["violations"]], bad_ncast)

        # Positive control: AnalysisAxis10.h:49 nested ternary with only static_cast (zero function calls)
        axis_ok = (
            "double f(int bits) {\n"
            "    return bits < 1 || bits > 16 ? 1.0 : (bits <= kAxisBits ? static_cast<double>(1u << (kAxisBits - bits)) : 1.0 / static_cast<double>(1u << (bits - kAxisBits)));\n"
            "}\n"
        )
        self.assertEqual(gate.analyze_cpp_text(axis_ok, "AnalysisAxis10.h", target_lines={2})["violations"], [])

        # #758 #2: Template `<...>` paren-wrapped calls/assignments & value-expr `(0)`
        for bad_tp in (
            "void f(int x, int y) {\n    x < (a()), (b()), (c()) > y;\n}\n",
            "void f(int x, int y, int u, int v) {\n    x < (u = 1), (v = 2) > y;\n}\n",
            "bool f(int x) {\n    return x < (a()), (b()) > (0);\n}\n",
            "bool f(int x, int u, int v) {\n    return x < (u = 1), (v = 2) > (0);\n}\n",
            "void f(bool c, int x) {\n    int r = c ? x < (a()), (b()) > (0) : 0;\n}\n",
        ):
            res_tp = gate.analyze_cpp_text(bad_tp, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_tp["violations"]], bad_tp)

        clean_tp = (
            "auto f() {\n"
            "    std::array<unsigned long long, size_t(SpareOutcome::Count)> arr{};\n"
            "    static_assert(std::is_same_v<decltype(&C::F), bool (C::*)() const>);\n"
            "    std::enable_if_t<(sizeof(int) > 0), int> z = 0;\n"
            "    return std::make_pair<int, double>(z, 2.0);\n"
            "}\n"
        )
        self.assertEqual(gate.analyze_cpp_text(clean_tp, "Bill.cpp", target_lines=set(range(2, 6)))["violations"], [])

        # #758 #3: Templated C-style casts with `(...)` / expr tokens inside `<...>`
        for bad_tc in (
            "void f() {\n    (std::decay_t<decltype(0)>)(a(), b(), c());\n}\n",
            "void f(bool c) {\n    (std::decay_t<decltype(0)>)(c ? a() : b());\n}\n",
            "void f() {\n    (std::enable_if_t<(sizeof(int) > 0), int>)(a(), b(), 1);\n}\n",
        ):
            res_tc = gate.analyze_cpp_text(bad_tc, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_tc["violations"]], bad_tc)

        lam_tc = "void f() {\n    VpvHostAccess::Run(S{ (std::decay_t<decltype(0)>)[&]() { a(); b(); c(); return 0; }() });\n}\n"
        res_ltc = gate.analyze_cpp_text(lam_tc, "Bill.cpp", target_lines={2})
        self.assertIn("MULTI-STMT-LINE", [v["gate"] for v in res_ltc["violations"]])
        self.assertEqual(res_ltc["exec_stmts"], 5)

        # Positive control: parenthesized ternary selecting a callable `(a < b ? fn1 : fn2)(x, y)`
        tern_fn = "void f(int a, int b, int x, int y) {\n    (a < b ? fn1 : fn2)(x, y);\n}\n"
        self.assertEqual(gate.analyze_cpp_text(tern_fn, "Bill.cpp", target_lines={2})["violations"], [])

        # #758 #4a: Gate 3 flags ANY reference to a stuffing VP macro (including as macro arg)
        vp_macros = {"VPV_STUFF": {"func_like": True, "file": "src/VP-V/MacroCheat.h"}}
        wrap_arg = "#define APPLY(m, x) m(x)\nvoid f() {\n    APPLY(VPV_STUFF, 1);\n}\n"
        res_wa = gate.analyze_cpp_text(wrap_arg, "Bill.cpp", target_lines={1, 3}, vp_macros=vp_macros)
        self.assertIn("MACRO-STUFFING", [v["gate"] for v in res_wa["violations"]])

        # #758 #4b: Gate 5 `#define` Bill-method headers/defs & inherited class-scope aliases
        bill_classes = set(gate.CANONICAL_BILL_CLASSES)
        for ool_case in (
            "#define DEF_M(n) void CVideoProcessorDlg::n()\nDEF_M(Foo) {}\n",
            "#define BILL_FOO void CVideoProcessorDlg::Foo\nBILL_FOO() {}\n",
            "#define BILL_DEF void CVideoProcessorDlg::Foo()\nBILL_DEF {}\n",
            "#define BILL_FULL(n) void CVideoProcessorDlg::n() { int x = 0; }\nBILL_FULL(Bar)\n",
            "struct Base { using D = CVideoProcessorDlg; };\nstruct Der : Base {};\nvoid Der::D::Foo() {}\n",
            "struct A { using D = CVideoProcessorDlg; };\nstruct B : public A {};\nstruct C : B {};\nvoid C::D::Foo() {}\n",
        ):
            hits = gate.find_out_of_line_bill_methods(ool_case, "src/VP-V/gui/OolWrap.cpp", bill_classes)
            self.assertEqual([h["bill_class"] for h in hits], ["CVideoProcessorDlg"], ool_case)

        clean_ool2 = (
            "#define CALL_TRIM(x) ConfigFile::Trim(x)\n"
            "void Vpv::Helper::Run(int x) { CALL_TRIM(x); }\n"
            "struct Base { using D = CVideoProcessorDlg; };\n"
            "struct Unrelated { struct D { void Foo(); }; };\n"
            "void Unrelated::D::Foo() {}\n"
        )
        self.assertEqual(gate.find_out_of_line_bill_methods(clean_ool2, "src/VP-V/gui/Clean2.cpp", bill_classes), [])

        # #758 #5: DirectShow DbgLog((...)) clean; non-log double-paren & if(init) bare ternary caught!
        dbglog_ok = (
            "void f(int ppm, const char* s) {\n"
            "    DbgLog((LOG_TRACE, 1, TEXT(\"ppm=%d %S\"), ppm, s));\n"
            "    DbgLog((LOG_WARNING, 1, TEXT(\"warn\")));\n"
            "}\n"
        )
        self.assertEqual(gate.analyze_cpp_text(dbglog_ok, "PPMCorrectionLoader.cpp", target_lines={2, 3})["violations"], [])

        for bad_5 in (
            "void f() {\n    Foo((a(), b(), c()));\n}\n",
            "void f(bool c) {\n    if (bool ok = true) c ? a() : b();\n}\n",
            "void f(bool c) {\n    if (bool ok = true) (void)(c ? a() : b());\n}\n",
            "void f(bool c) {\n    while (bool ok = Check()) c ? a() : b();\n}\n",
        ):
            res_5 = gate.analyze_cpp_text(bad_5, "Bill.cpp", target_lines={2})
            self.assertIn("COMMA-OR-TERNARY-STUFFING", [v["gate"] for v in res_5["violations"]], bad_5)


class RealTreeHookLinesWithinTheRuleBar(unittest.TestCase):
    """SW-TOOLS T-23 + L-3 on the real tree. Rule 13 counts a line over 160 characters as line packing, comment included
    (the checker's own OVERLONG-SEAM-LINE measures the code without its trailing comment, so it cannot see this).
    VideoProcessorApp.cpp:1394 at e25669215 is a 169-character VPV-HOOK line (157 of code + " // VPV-HOOK"); it is wrapped
    over lines of <= 160 characters, keeping the marker on the statement."""

    BAR = 160   # OPERATING-RULES rule 13: "no line packing (> 160 chars ...)"
    ROOT = os.path.dirname(HERE)
    APP = os.path.join(ROOT, "src", "VideoProcessor-GUI", "VideoProcessorApp.cpp")

    def bill_sources(self):
        vpv = os.path.join(self.ROOT, "src", "VP-V")
        for base, dirs, files in os.walk(os.path.join(self.ROOT, "src")):
            dirs[:] = [d for d in dirs if d not in ("x64", "Debug", "Release", ".vs") and os.path.join(base, d) != vpv]
            for name in files:
                if name.endswith((".cpp", ".h", ".hpp", ".inl")):
                    yield os.path.join(base, name)

    def test_every_vpv_hook_line_in_bill_files_is_within_the_bar(self):
        over = []
        for path in self.bill_sources():
            with open(path, encoding="utf-8-sig", errors="replace") as fh:
                for no, line in enumerate(fh, 1):
                    text = line.rstrip("\r\n")
                    if "VPV-HOOK" in text and len(text) > self.BAR:
                        over.append("%s:%d (%d chars)" % (os.path.relpath(path, self.ROOT), no, len(text)))
        self.assertEqual(over, [])

    def test_the_wrapped_crash_state_hook_keeps_its_marker_and_statement(self):
        with open(self.APP, encoding="utf-8-sig") as fh:
            text = fh.read()
        start = text.find("const CrashState::ScopedSession crashState(")
        self.assertGreaterEqual(start, 0, "the crash-state hook statement is gone")
        line_start = text.rfind("\n", 0, start) + 1
        end = text.find(";", start)
        line_end = text.find("\n", end)
        span = text[line_start:line_end].split("\n")
        self.assertTrue(any("// VPV-HOOK" in line for line in span), span)
        for line in span:
            self.assertLessEqual(len(line.rstrip("\r")), self.BAR, line)
        # The statement itself is unchanged apart from line breaks and indentation.
        code = " ".join(part.split("//")[0].strip() for part in span)
        self.assertEqual(" ".join(code.replace("( ", "(").split()),
                         "const CrashState::ScopedSession crashState(!cpuCheckRequested && !avx2ProbeRequested, VERSION_DESCRIBE, "
                         "VERSION_BRANCH, VERSION_URL, VERSION_DIRTY != 0);")


class StatementGateEndToEndGitTests(unittest.TestCase):
    """End-to-end subprocess CLI tests against real temporary git repositories."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="vpv_stmt_gate_")
        self.base = _init_mini_repo(self.tmp)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _apply_clean_stage_c_seams(self):
        _write(
            self.tmp,
            "Directory.Build.targets",
            "<Project>\n"
            "  <Target Name=\"BillTarget\" />\n"
            "  <Import Project=\"$(MSBuildThisFileDirectory)src\\VP-V\\build\\Vpv.targets\" />\n"
            "</Project>\n",
        )
        _write(
            self.tmp,
            "src/VP-V/host/VpvHostAccess.h",
            "#pragma once\n"
            "struct VpvHostAccess {\n"
            "    static void OnRender(void* host);\n"
            "};\n",
        )
        _write(
            self.tmp,
            "src/VP-V/modules/control/renderer/VpvRenderer.cpp",
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "namespace Vpv {\n"
            "class Renderer {\n"
            "public:\n"
            "    void Apply();\n"
            "};\n"
            "void Renderer::Apply() {}\n"
            "}\n",
        )
        _write(
            self.tmp,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
            "#pragma once\n"
            "#include <memory>\n"
            "class LibplaceboVideoRenderer\n"
            "{\n"
            "    friend struct VpvHostAccess;\n"
            "    std::shared_ptr<void> extension;\n"
            "public:\n"
            "    virtual ~LibplaceboVideoRenderer() = default;\n"
            "    virtual void Render();\n"
            "};\n",
        )
        _write(
            self.tmp,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp",
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    VpvHostAccess::OnRender(this);\n"
            "    (void)baseVal;\n"
            "}\n",
        )

    def test_11_clean_stage_c_seam_passes_enforce_with_budget_and_regraft_marker(self):
        self._apply_clean_stage_c_seams()
        _write(self.tmp, "docs/audit/regraft-landed.json", '{"bill_base": "%s"}\n' % self.base)

        # Seed exact budget and verify --enforce exits 0
        w = _run_cli(self.tmp, "--base", self.base, "--write-budget", "docs/audit/seam-statements-budget.json")
        self.assertEqual(w.returncode, 0, w.stderr + w.stdout)

        with open(os.path.join(self.tmp, "docs", "audit", "seam-statements-budget.json"), encoding="utf-8") as fh:
            bdata = json.load(fh)
        self.assertEqual(bdata["files"]["Directory.Build.targets"]["build_units"], 1)
        self.assertEqual(bdata["files"]["src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"]["exec_stmts"], 1)
        self.assertEqual(bdata["files"]["src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"]["call_sites"], 1)
        self.assertEqual(bdata["files"]["src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"]["decls_and_directives"], 1)
        # LVR.h edited class header (removed `final`) + `friend` + `extension` = 3 decl units
        self.assertEqual(bdata["files"]["src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h"]["decls_and_directives"], 3)

        r = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        # Now add a local #define in LVR.cpp expanding to 3 statements -> MUST exceed budget & exit 1
        lvr_path = os.path.join(self.tmp, "src", "VideoProcessor-Lib", "vprenderer", "LibplaceboVideoRenderer.cpp")
        with open(lvr_path, encoding="utf-8") as fh:
            orig_lvr = fh.read()
        with open(lvr_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("#define LOCAL_CHEAT() x(); y(); z();\n" + orig_lvr)

        r_over = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r_over.returncode, 1, r_over.stdout + r_over.stderr)
        self.assertIn("FAIL BUDGET", r_over.stdout)
        self.assertIn("exec_stmts 4 > ceiling 1", r_over.stdout)

    def test_12_out_of_line_bill_method_advisory_before_regraft_blocking_after(self):
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            "src/VP-V/gui/VpvLeakedMethod.cpp",
            "void CVideoProcessorDlg::OnTimer()\n{\n    int x = 1;\n    (void)x;\n}\n",
        )
        # Pre-regraft (no docs/audit/regraft-landed.json): --enforce passes (advisory), --require-no-out-of-line fails
        r_pre = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r_pre.returncode, 0, r_pre.stdout + r_pre.stderr)
        self.assertIn("INFO OUT-OF-LINE-BILL-METHOD", r_pre.stdout)

        r_req = _run_cli(self.tmp, "--base", self.base, "--enforce", "--require-no-out-of-line")
        self.assertEqual(r_req.returncode, 1, r_req.stdout + r_req.stderr)
        self.assertIn("FAIL OUT-OF-LINE-BILL-METHOD", r_req.stdout)

        # Post-regraft (docs/audit/regraft-landed.json present): --enforce FAILS automatically (exit 1)
        _write(self.tmp, "docs/audit/regraft-landed.json", '{"bill_base": "%s"}\n' % self.base)
        r_post = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r_post.returncode, 1, r_post.stdout + r_post.stderr)
        self.assertIn("FAIL OUT-OF-LINE-BILL-METHOD", r_post.stdout)
        self.assertIn("CVideoProcessorDlg", r_post.stdout)

    def test_13_tu_header_packer_and_vp_macro_invocation_fail_enforce(self):
        self._apply_clean_stage_c_seams()
        # Pack CaptureHost.h-style multi-statement line inside a file-scope included VP-V header
        _write(
            self.tmp,
            "src/VP-V/host/VpvHostAccess.h",
            "#pragma once\n"
            "#define VPV_SECRET_STUFF() a(); b();\n"
            "struct VpvHostAccess {\n"
            "    static void OnRender(void* host) { int a = 1; int b = 2; (void)host; (void)a; (void)b; }\n"
            "};\n",
        )
        r = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("FAIL MULTI-STMT-LINE [tu-header]", r.stdout)

        # Clean the header body, now invoke VPV_SECRET_STUFF() in Bill's file -> MACRO-STUFFING fails!
        _write(
            self.tmp,
            "src/VP-V/host/VpvHostAccess.h",
            "#pragma once\n"
            "#define VPV_SECRET_STUFF() a(); b();\n"
            "struct VpvHostAccess {\n"
            "    static void OnRender(void* host);\n"
            "};\n",
        )
        _write(
            self.tmp,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp",
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    VPV_SECRET_STUFF();\n"
            "    (void)baseVal;\n"
            "}\n",
        )
        r2 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r2.returncode, 1, r2.stdout + r2.stderr)
        self.assertIn("FAIL MACRO-STUFFING", r2.stdout)

    def test_14_base_ref_containing_vpv_fails_closed_with_exit_2(self):
        self._apply_clean_stage_c_seams()
        _git(self.tmp, "add", ".")
        _git(self.tmp, "commit", "-m", "vpv-commit")
        vpv_sha = _git(self.tmp, "rev-parse", "HEAD")

        r = _run_cli(self.tmp, "--base", vpv_sha, "--enforce")
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("src/VP-V/", r.stderr)

    def test_21_recursive_nested_h2_fragments_and_vp_macros_caught(self):
        # HIGH-6: nested 2-level function-scope H2 fragment with multi-stmt packing + VP macro stuffing
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            "src/VP-V/host/VpvNestedMacros.h",
            "#pragma once\n"
            "#define VPV_NESTED_STUFF() p(); q();\n",
        )
        _write(
            self.tmp,
            "src/VP-V/fragments/outer.inl",
            "int outerVar = 1;\n"
            "#include \"inner.inl\"\n",
        )
        _write(
            self.tmp,
            "src/VP-V/fragments/inner.inl",
            "x(); y();\n"
            "p(), q();\n"
            "VPV_NESTED_STUFF();\n",
        )
        _write(
            self.tmp,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp",
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#include <VP-V/host/VpvNestedMacros.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    #include \"../../VP-V/fragments/outer.inl\"\n"
            "    (void)baseVal;\n"
            "}\n",
        )
        r = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("FAIL MULTI-STMT-LINE [H2-fragment]", r.stdout)
        self.assertIn("FAIL COMMA-OR-TERNARY-STUFFING [H2-fragment]", r.stdout)
        self.assertIn("inner.inl", r.stdout)
        self.assertIn("FAIL MACRO-STUFFING [H2-fragment]", r.stdout)
        # Verify inner.inl's statements were actually rolled into LVR.cpp's exec_stmts!
        r_json = _run_cli(self.tmp, "--base", self.base, "--report", "--json")
        self.assertEqual(r_json.returncode, 0, r_json.stderr)
        data = json.loads(r_json.stdout)
        lvr_exec = data["files"]["src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"]["exec_stmts"]
        # outerVar (1) + x() (1) + y() (1) + p(), q(); (1) + VPV_NESTED_STUFF(); (1) = 5 exec_stmts
        self.assertEqual(lvr_exec, 5)

    def test_22_budget_ratchet_down_and_missing_metric_key_fail_closed(self):
        # MEDIUM-7: strict measure == ceiling ratchet (val < lim exits 1) + missing key exits 2
        self._apply_clean_stage_c_seams()
        _write(self.tmp, "docs/audit/regraft-landed.json", '{"bill_base": "%s"}\n' % self.base)

        budget_rel = "docs/audit/seam-statements-budget.json"
        w = _run_cli(self.tmp, "--base", self.base, "--write-budget", budget_rel)
        self.assertEqual(w.returncode, 0, w.stderr + w.stdout)

        budget_abs = os.path.join(self.tmp, *budget_rel.split("/"))
        with open(budget_abs, encoding="utf-8") as fh:
            bdata = json.load(fh)

        # 1. Inflate ceiling above measured -> MUST fail --enforce (exit 1, FAIL RATCHET)
        inflated = json.loads(json.dumps(bdata))
        lvr_key = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
        inflated["files"][lvr_key]["exec_stmts"] = 5
        with open(budget_abs, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(inflated, fh, indent=1)
        r_ratchet = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r_ratchet.returncode, 1, r_ratchet.stdout + r_ratchet.stderr)
        self.assertIn("FAIL RATCHET", r_ratchet.stdout)
        self.assertIn("exec_stmts 1 < ceiling 5", r_ratchet.stdout)

        # 2. Omit a required metric key -> MUST fail closed with exit 2 (GateError)
        malformed = json.loads(json.dumps(bdata))
        del malformed["files"][lvr_key]["exec_stmts"]
        with open(budget_abs, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(malformed, fh, indent=1)
        r_bad = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r_bad.returncode, 2, r_bad.stdout + r_bad.stderr)
        self.assertIn("missing required metric key", r_bad.stderr)

        # 3. #727 LOW-1: null, string, bool (True), float, and negative values MUST exit 2 (GateError)
        for bad_val in (None, "abc", True, 1.5, -1):
            bad_type = json.loads(json.dumps(bdata))
            bad_type["files"][lvr_key]["exec_stmts"] = bad_val
            with open(budget_abs, "w", encoding="utf-8", newline="\n") as fh:
                json.dump(bad_type, fh, indent=1)
            r_t = _run_cli(self.tmp, "--base", self.base, "--enforce")
            self.assertEqual(r_t.returncode, 2, "expected exit 2 for %r, got %d: %s" % (bad_val, r_t.returncode, r_t.stderr))
            self.assertIn("non-negative integer", r_t.stderr)

    def test_30_cross_file_vp_macro_alias_decl_ternary_and_default_tmpl_ool_fail_enforce(self):
        # End-to-end --enforce proof for #737 #1 (cross-file VP-V macro aliases), #2 (decl-ternary comma), #4 (default tmpl arg OOL)
        self._apply_clean_stage_c_seams()
        _write(self.tmp, "docs/audit/regraft-landed.json", '{"bill_base": "%s"}\n' % self.base)
        _write(
            self.tmp,
            "src/VP-V/host/MacroBase.h",
            "#pragma once\n"
            "#define VPV_DO_STUFF(x) do { a(x); b(x); } while (0)\n"
            "#define VPV_FIELDS int vpA = 0; int vpB = 0;\n"
            "#define VPV_SAFE_CONST 7\n",
        )
        _write(
            self.tmp,
            "src/VP-V/host/MacroAlias.h",
            "#pragma once\n"
            "#include \"MacroBase.h\"\n"
            "#define VPV_ALIAS VPV_DO_STUFF\n"
            "#define VPV_ALIAS_CHAIN VPV_ALIAS\n"
            "#define VPV_FIELDS_ALIAS VPV_FIELDS\n"
            "#define VPV_SAFE_ALIAS VPV_SAFE_CONST\n",
        )

        # 1a. Invoke VPV_ALIAS_CHAIN(1); in Bill's file -> MACRO-STUFFING fails --enforce (exit 1)
        lvr_rel = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
        _write(
            self.tmp,
            lvr_rel,
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#include <VP-V/host/MacroAlias.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    VPV_ALIAS_CHAIN(1);\n"
            "    (void)baseVal;\n"
            "}\n",
        )
        r1 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r1.returncode, 1, r1.stdout + r1.stderr)
        self.assertIn("FAIL MACRO-STUFFING", r1.stdout)
        self.assertIn("VPV_ALIAS_CHAIN", r1.stdout)

        # 1b. Invoke VPV_FIELDS_ALIAS; in Bill's header -> MACRO-STUFFING fails --enforce (exit 1)
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.h",
            "#pragma once\n"
            "#include <memory>\n"
            "class LibplaceboVideoRenderer\n"
            "{\n"
            "    VPV_FIELDS_ALIAS;\n"
            "public:\n"
            "    virtual ~LibplaceboVideoRenderer() = default;\n"
            "    virtual void Render();\n"
            "};\n",
        )
        r2 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r2.returncode, 1, r2.stdout + r2.stderr)
        self.assertIn("FAIL MACRO-STUFFING", r2.stdout)
        self.assertIn("VPV_FIELDS_ALIAS", r2.stdout)

        # 2. Comma inside decl ternary in Bill file -> COMMA-OR-TERNARY-STUFFING fails --enforce (exit 1)
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            lvr_rel,
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    int x = baseVal ? a(), b(), e(), f() : 0;\n"
            "    (void)x;\n"
            "}\n",
        )
        r3 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r3.returncode, 1, r3.stdout + r3.stderr)
        self.assertIn("FAIL COMMA-OR-TERNARY-STUFFING", r3.stdout)

        # 3. Default template-arg out-of-line Bill method with regraft-landed.json -> OUT-OF-LINE-BILL-METHOD fails (exit 1)
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            "src/VP-V/gui/VpvDefaultTmplOol.cpp",
            "template<typename T = int> void CVideoProcessorDlg::Foo() {}\n",
        )
        r4 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r4.returncode, 1, r4.stdout + r4.stderr)
        self.assertIn("FAIL OUT-OF-LINE-BILL-METHOD", r4.stdout)
        self.assertIn("CVideoProcessorDlg", r4.stdout)

    def test_33_multiline_macro_and_ool_nested_alias_paren_declarator_fail_enforce(self):
        # End-to-end --enforce proof for #748 #1 (multi-line VP macro) and #6 (class-scope alias & paren/fn-ptr OOL)
        self._apply_clean_stage_c_seams()
        _write(self.tmp, "docs/audit/regraft-landed.json", '{"bill_base": "%s"}\n' % self.base)
        _write(
            self.tmp,
            "src/VP-V/host/MacroBase.h",
            "#pragma once\n"
            "#define VPV_STUFF(x) do { a(x); b(x); } while (0)\n",
        )
        lvr_rel = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
        _write(
            self.tmp,
            lvr_rel,
            "#include \"LibplaceboVideoRenderer.h\"\n"
            "#include <VP-V/host/VpvHostAccess.h>\n"
            "#include <VP-V/host/MacroBase.h>\n"
            "#define BILL_OWN_MACRO(x) ((x) + 1)\n"
            "void LibplaceboVideoRenderer::Render()\n"
            "{\n"
            "    int baseVal = BILL_OWN_MACRO(1);\n"
            "    VPV_STUFF\n"
            "    (1);\n"
            "    (void)baseVal;\n"
            "}\n",
        )
        r1 = _run_cli(self.tmp, "--base", self.base, "--enforce")
        self.assertEqual(r1.returncode, 1, r1.stdout + r1.stderr)
        self.assertIn("FAIL MACRO-STUFFING", r1.stdout)
        self.assertIn("VPV_STUFF", r1.stdout)

        # Clean Bill file; add class-scope alias + parenthesized + fn-ptr OOL Bill methods under regraft-landed.json
        self._apply_clean_stage_c_seams()
        _write(
            self.tmp,
            "src/VP-V/gui/VpvOolTricky.cpp",
            "struct Box { using D = CVideoProcessorDlg; };\n"
            "void Box::D::Foo() {}\n"
            "void (CVideoProcessorDlg::Bar)() {}\n"
            "int (*CVideoProcessorDlg::Baz())(int) { return nullptr; }\n",
        )
        r2 = _run_cli(self.tmp, "--base", self.base, "--enforce", "--json")
        self.assertEqual(r2.returncode, 1, r2.stdout + r2.stderr)
        data = json.loads(r2.stdout)
        ool_lines = sorted(h["line"] for h in data["out_of_line_bill_methods"] if h["file"] == "src/VP-V/gui/VpvOolTricky.cpp")
        self.assertEqual(ool_lines, [2, 3, 4])

    def test_34_namespaced_bill_struct_scoping(self):
        # Namespaced Bill structs (e.g. `namespace CpuFeatures { struct Diagnostics {}; }`) must be
        # tracked qualified so true OOL methods on them fail while VP-V namespaces (`Vpv::Diagnostics`)
        # do not false-positive.
        headers = {
            "src/VideoProcessor-Lib/CpuFeatures.h": (
                "#pragma once\n"
                "namespace CpuFeatures {\n"
                "struct Diagnostics { int flags; };\n"
                "}\n"
                "class GlobalBillHost { public: void Run(); };\n"
            ),
        }
        bill_classes = gate.collect_bill_classes(headers.get, list(headers.keys()))
        self.assertIn("CpuFeatures::Diagnostics", bill_classes)
        self.assertNotIn("Diagnostics", bill_classes)
        self.assertIn("GlobalBillHost", bill_classes)

        bad_src = (
            "void CpuFeatures::Diagnostics::Leak1() {}\n"
            "namespace CpuFeatures {\n"
            "void Diagnostics::Leak2() {}\n"
            "}\n"
            "using BillDiag = CpuFeatures::Diagnostics;\n"
            "void BillDiag::Leak3() {}\n"
        )
        bad_hits = gate.find_out_of_line_bill_methods(bad_src, "src/VP-V/host/BadDiag.cpp", bill_classes)
        self.assertEqual([h["line"] for h in bad_hits], [1, 3, 6])
        self.assertEqual([h["bill_class"] for h in bad_hits], ["CpuFeatures::Diagnostics"] * 3)

        vpv_ok = (
            "namespace Vpv {\n"
            "namespace Diagnostics {\n"
            "void Report::Emit() {}\n"
            "}\n"
            "void Diagnostics::Write() {}\n"
            "}\n"
        )
        ok_hits = gate.find_out_of_line_bill_methods(vpv_ok, "src/VP-V/core/VpvDiag.cpp", bill_classes)
        self.assertEqual(ok_hits, [])


if __name__ == "__main__":
    unittest.main()
