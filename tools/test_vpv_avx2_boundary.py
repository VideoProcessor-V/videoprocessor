#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""VP-V AVX2 boundary regression tests (RG-SP5; complements Bill's untouched tools/test_avx2_boundary.py).

Checks src/VP-V/build/*.props and every baseline source compiled via src/VP-V/build/*.items.props
so AVX2 compiler flags and AVX2 intrinsics cannot slip into AVX1 baseline translation units.
"""

from pathlib import Path
import re
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
NS = {"m": "http://schemas.microsoft.com/developer/msbuild/2003"}
PROPS_DIR = ROOT / "src/VP-V/build"

# VideoProcessor-Lib baseline is /arch:AVX (AVX1); pure AVX1 float/double intrinsics guarded by
# #if defined(__AVX__) (or F16C/AVX1 inside a runtime __cpuid+_xgetbv __declspec(noinline) helper)
# are valid on AVX1/F16C CPUs, whereas any other _mm256_* intrinsic is AVX2-only.
AVX1_PS_PD_ALLOWLIST = re.compile(
    r"^_mm256_(?:loadu?|storeu?|set(?:1|zero|r)?|add|sub|mul|div|hadd|hsub|sqrt|rcp|rsqrt|"
    r"min|max|and|andnot|or|xor|cmp|blendv?|shuffle|permute(?:2f128)?|unpacklo|unpackhi|"
    r"movemask|testz|testc|testnzc|round|floor|ceil|dp|broadcast|extractf128|insertf128|cvtph)_p[sd]$"
)


def _project_dir_for_props(props_path: Path) -> Path:
    stem = props_path.name.replace(".vcxproj.items.props", "").replace(".items.props", "")
    mapping = {
        "VideoProcessor-Lib": ROOT / "src/VideoProcessor-Lib",
        "VideoProcessor-Test": ROOT / "src/VideoProcessor-Test",
        "VideoProcessor-VPRenderer": ROOT / "src/VideoProcessor-VPRenderer",
        "VideoProcessor-VPRendererBeta": ROOT / "src/VideoProcessor-VPRenderer",
        "VideoProcessor-BetaTests": ROOT / "src/VideoProcessor-BetaTests",
        "VideoProcessor-BetaTestsHost": ROOT / "src/VP-V/tests/beta_gpu",
        "VideoProcessor-Config": ROOT / "src/VideoProcessor-Config",
        "VideoProcessor-ConfigTests": ROOT / "src/VideoProcessor-ConfigTests",
        "VideoProcessor-GUI": ROOT / "src/VideoProcessor-GUI",
    }
    return mapping.get(stem, props_path.parent)


def _strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


def _in_runtime_cpuid_noinline(text: str, pos: int) -> bool:
    """True when `pos` sits inside a __declspec(noinline) function in a TU with __cpuid + _xgetbv gating."""
    if "__cpuid" not in text or "_xgetbv" not in text:
        return False
    for m in re.finditer(r"__declspec\s*\(\s*noinline\s*\)[^{;]*\{", text):
        if m.end() > pos:
            break
        depth = 0
        for i in range(m.end() - 1, len(text)):
            ch = text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    if m.end() <= pos < i:
                        return True
                    break
    return False


AVX_MACROS = r"__AVX(?:2|512\w*)?__"
_DEFINED_AVX = r"defined\s*(?:\(\s*" + AVX_MACROS + r"\s*\)|\s+" + AVX_MACROS + r"\b)"
_POSITIVE_TERM = re.compile(r"^\(?\s*" + _DEFINED_AVX + r"\s*\)?$")
_NEGATED_EXPR = re.compile(r"^\(?\s*!\s*" + _DEFINED_AVX + r"\s*\)?$")
_DIRECTIVE = re.compile(r"^[ \t]*#[ \t]*(if|ifdef|ifndef|elif|else|endif)\b([^\n]*)", flags=re.M)


def _implies_avx(kind: str, expr: str) -> bool:
    """True when the branch condition being TRUE implies an AVX build (conservative: `||` never does)."""
    expr = expr.strip()
    if kind == "ifdef":
        return re.fullmatch(AVX_MACROS, expr) is not None
    if kind == "ifndef" or "||" in expr:
        return False
    return any(_POSITIVE_TERM.match(term.strip()) for term in expr.split("&&"))


def _false_implies_avx(kind: str, expr: str) -> bool:
    """True when the branch condition being FALSE implies an AVX build (`!defined(__AVX__)`, `#ifndef __AVX__`)."""
    expr = expr.strip()
    if kind == "ifndef":
        return re.fullmatch(AVX_MACROS, expr) is not None
    if kind in ("if", "elif"):
        return _NEGATED_EXPR.match(expr) is not None
    return False


def _has_avx_guard(text: str, pos: int) -> bool:
    """True when `pos` lies in a preprocessor branch that can only be compiled for AVX, or in a runtime-gated helper.

    Each open #if level is a frame: whether its current branch is guarded, and whether reaching a later #elif/#else
    already implies AVX (a previous condition was `!defined(__AVX__)`). Any guarded frame on the stack guards pos."""
    stack: list[dict] = []
    for m in _DIRECTIVE.finditer(text[:pos]):
        kind, expr = m.group(1), m.group(2)
        if kind in ("if", "ifdef", "ifndef"):
            stack.append({"guarded": _implies_avx(kind, expr), "rest_avx": _false_implies_avx(kind, expr)})
        elif not stack:
            continue
        elif kind == "elif":
            frame = stack[-1]
            frame["guarded"] = frame["rest_avx"] or _implies_avx(kind, expr)
            frame["rest_avx"] = frame["rest_avx"] or _false_implies_avx(kind, expr)
        elif kind == "else":
            stack[-1]["guarded"] = stack[-1]["rest_avx"]
        else:
            stack.pop()
    return any(f["guarded"] for f in stack) or _in_runtime_cpuid_noinline(text, pos)


def check_props_file(path: Path) -> list[str]:
    """Return boundary violations for a single MSBuild .props file (fails closed on missing file)."""
    if not path.is_file():
        return [f"missing props file: {path}"]
    violations: list[str] = []
    root = ET.parse(path).getroot()
    for group in root.findall("m:ItemDefinitionGroup", NS):
        for setting in group.findall("m:ClCompile/m:EnableEnhancedInstructionSet", NS):
            if setting.text in ("AdvancedVectorExtensions2", "AdvancedVectorExtensions512"):
                violations.append(f"project-wide {setting.text} in {path}")
    for item in root.findall("m:ItemGroup/m:ClCompile", NS):
        inc = item.attrib.get("Include", "")
        if inc.endswith(".AVX2.cpp"):
            continue
        for setting in item.findall("m:EnableEnhancedInstructionSet", NS):
            if setting.text in ("AdvancedVectorExtensions2", "AdvancedVectorExtensions512"):
                violations.append(f"baseline {setting.text} on {inc} in {path}")
    return violations


def check_source_file(source: Path) -> list[str]:
    """Return AVX2/unguarded-AVX1 boundary violations for one source file (fails closed on missing file)."""
    if source.name.endswith(".AVX2.cpp"):
        return []
    if not source.is_file():
        return [f"missing source listed in props: {source}"]
    violations: list[str] = []
    text = _strip_comments(source.read_text(encoding="utf-8", errors="replace"))
    for m in re.finditer(r"\b(_mm256_\w+)\s*\(", text):
        name = m.group(1)
        if not AVX1_PS_PD_ALLOWLIST.match(name):
            violations.append(f"AVX2 intrinsic {name} in baseline source {source}")
        elif not _has_avx_guard(text, m.start()):
            violations.append(f"AVX1 intrinsic {name} without #if defined(__AVX__) guard in {source}")
    return violations


def check_sources_from_props(props_path: Path, proj_dir: Path | None = None) -> tuple[int, list[str]]:
    """Resolve and check every ClCompile source in props_path; returns (source_count, violations)."""
    if not props_path.is_file():
        return 0, [f"missing props file: {props_path}"]
    base_dir = proj_dir if proj_dir is not None else _project_dir_for_props(props_path)
    sources: list[Path] = []
    for item in ET.parse(props_path).getroot().findall("m:ItemGroup/m:ClCompile", NS):
        raw_inc = item.attrib.get("Include")
        if not raw_inc:
            continue
        if "$(MSBuildThisFileDirectory)" in raw_inc:
            inc = raw_inc.replace("$(MSBuildThisFileDirectory)", "").replace("\\", "/")
            sources.append((props_path.parent / inc).resolve())
        else:
            sources.append((base_dir / Path(raw_inc.replace("\\", "/"))).resolve())
    violations: list[str] = []
    for source in sources:
        violations.extend(check_source_file(source))
    return len(sources), violations


class VpvAvx2BoundaryTests(unittest.TestCase):
    def test_no_project_wide_or_baseline_avx2_in_vpv_props(self):
        props_files = sorted(PROPS_DIR.glob("*.props"))
        self.assertGreater(len(props_files), 0, "expected src/VP-V/build/*.props")
        violations = []
        for path in props_files:
            violations.extend(check_props_file(path))
        self.assertEqual(violations, [], "\n".join(violations))

    def test_no_avx2_intrinsics_in_vpv_lib_baseline_sources(self):
        props_files = sorted(PROPS_DIR.glob("*.items.props"))
        self.assertGreater(len(props_files), 0, "expected src/VP-V/build/*.items.props")
        total_scanned = 0
        violations: list[str] = []
        seen: set[Path] = set()
        for props in props_files:
            scanned, viols = check_sources_from_props(props)
            self.assertGreater(scanned, 0, str(props))
            total_scanned += scanned
            for v in viols:
                if v not in violations:
                    violations.append(v)
        # Also scan every VP-V header (.h / .inl) so AVX2 intrinsics cannot slip in via inline headers.
        vpv_root = ROOT / "src/VP-V"
        header_count = 0
        for ext in ("*.h", "*.inl"):
            for hdr in sorted(vpv_root.rglob(ext)):
                if hdr in seen:
                    continue
                seen.add(hdr)
                header_count += 1
                violations.extend(check_source_file(hdr))
        self.assertGreater(total_scanned, 0)
        self.assertGreater(header_count, 0)
        self.assertEqual(violations, [], "\n".join(violations))

    def test_positive_control_avx2_tu_and_guarded_avx1_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            avx2_tu = root / "Kernel.AVX2.cpp"
            avx2_tu.write_text("#include <immintrin.h>\n__m256i f() { return _mm256_setzero_si256(); }\n", encoding="utf-8")
            baseline = root / "Baseline.cpp"
            baseline.write_text(
                "#include <immintrin.h>\n"
                "#if defined(__AVX__)\n"
                "__m256 g(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }\n"
                "#endif\n",
                encoding="utf-8",
            )
            props = root / "Test.items.props"
            props.write_text(
                '<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">\n'
                '  <ItemGroup>\n'
                '    <ClCompile Include="$(MSBuildThisFileDirectory)Kernel.AVX2.cpp">\n'
                '      <EnableEnhancedInstructionSet>AdvancedVectorExtensions2</EnableEnhancedInstructionSet>\n'
                '    </ClCompile>\n'
                '    <ClCompile Include="$(MSBuildThisFileDirectory)Baseline.cpp" />\n'
                '  </ItemGroup>\n'
                '</Project>\n',
                encoding="utf-8",
            )
            self.assertEqual(check_props_file(props), [])
            scanned, violations = check_sources_from_props(props, proj_dir=root)
            self.assertEqual(scanned, 2)
            self.assertEqual(violations, [])

    def test_negative_control_avx2_intrinsic_in_baseline_source_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad = root / "BadAvx2.cpp"
            bad.write_text("#include <immintrin.h>\n__m256i f() { return _mm256_setzero_si256(); }\n", encoding="utf-8")
            violations = check_source_file(bad)
            self.assertEqual(len(violations), 1, violations)
            self.assertIn("AVX2 intrinsic _mm256_setzero_si256", violations[0])

            # Even behind #if defined(__AVX__), an AVX2-only integer intrinsic must be rejected.
            bad_guarded = root / "BadAvx2UnderAvx1.cpp"
            bad_guarded.write_text(
                "#if defined(__AVX__)\n__m256i f() { return _mm256_setzero_si256(); }\n#endif\n",
                encoding="utf-8",
            )
            violations_g = check_source_file(bad_guarded)
            self.assertEqual(len(violations_g), 1, violations_g)
            self.assertIn("AVX2 intrinsic _mm256_setzero_si256", violations_g[0])

            # AVX2 intrinsic inside an inline header (.h) must also be rejected.
            bad_hdr = root / "BadAvx2Header.h"
            bad_hdr.write_text("inline __m256i f() { return _mm256_setzero_si256(); }\n", encoding="utf-8")
            violations_h = check_source_file(bad_hdr)
            self.assertEqual(len(violations_h), 1, violations_h)
            self.assertIn("AVX2 intrinsic _mm256_setzero_si256", violations_h[0])

    def test_negative_control_unguarded_avx1_intrinsic_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad = root / "UnguardedAvx1.cpp"
            bad.write_text("#include <immintrin.h>\n__m256 g(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }\n", encoding="utf-8")
            violations = check_source_file(bad)
            self.assertEqual(len(violations), 1, violations)
            self.assertIn("without #if defined(__AVX__) guard", violations[0])

    # S07 P2: the guard tracker must know the polarity of each #if/#elif/#else branch, not just "__AVX__ appears".
    def _violations(self, body: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "Shape.cpp"
            src.write_text("#include <immintrin.h>\n" + body, encoding="utf-8")
            return check_source_file(src)

    AVX1_CALL = "__m256 g(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }\n"

    def test_negated_avx_if_is_not_a_guard(self):
        # `#if !defined(__AVX__)` is the NON-AVX branch: AVX code inside it runs on CPUs without AVX.
        for cond in ("#if !defined(__AVX__)\n", "#if !defined __AVX__\n", "#if ! defined( __AVX__ )\n", "#ifndef __AVX__\n"):
            with self.subTest(cond=cond):
                v = self._violations(cond + self.AVX1_CALL + "#endif\n")
                self.assertEqual(len(v), 1, v)
                self.assertIn("without #if defined(__AVX__) guard", v[0])

    def test_else_of_negated_avx_if_is_a_guard(self):
        for cond in ("#if !defined(__AVX__)\n", "#ifndef __AVX__\n"):
            with self.subTest(cond=cond):
                body = cond + "float g(float a, float b) { return a + b; }\n#else\n" + self.AVX1_CALL + "#endif\n"
                self.assertEqual(self._violations(body), [])

    def test_else_of_positive_avx_if_is_not_a_guard(self):
        # The #else of `#if defined(__AVX__)` is exactly the code that runs WITHOUT AVX.
        for cond in ("#if defined(__AVX__)\n", "#ifdef __AVX__\n"):
            with self.subTest(cond=cond):
                body = cond + "int x;\n#else\n" + self.AVX1_CALL + "#endif\n"
                v = self._violations(body)
                self.assertEqual(len(v), 1, v)
                self.assertIn("without #if defined(__AVX__) guard", v[0])

    def test_elif_defined_avx2_is_a_guard(self):
        body = "#if defined(VP_SCALAR_ONLY)\nint x;\n#elif defined(__AVX2__)\n" + self.AVX1_CALL + "#endif\n"
        self.assertEqual(self._violations(body), [])

    def test_elif_after_positive_avx_if_is_not_a_guard(self):
        body = "#if defined(__AVX2__)\nint x;\n#elif defined(VP_OTHER)\n" + self.AVX1_CALL + "#endif\n"
        v = self._violations(body)
        self.assertEqual(len(v), 1, v)
        self.assertIn("without #if defined(__AVX__) guard", v[0])

    def test_elif_after_negated_avx_if_is_a_guard(self):
        # Reaching the #elif means `!defined(__AVX__)` was false, so AVX is defined there.
        body = "#if !defined(__AVX__)\nint x;\n#elif defined(VP_WIDE)\n" + self.AVX1_CALL + "#endif\n"
        self.assertEqual(self._violations(body), [])

    def test_nested_unrelated_if_inside_guard_stays_guarded_and_code_after_endif_is_not(self):
        inside = "#if defined(__AVX__)\n#if defined(VP_FAST)\n" + self.AVX1_CALL + "#endif\n#endif\n"
        self.assertEqual(self._violations(inside), [])
        after = "#if defined(__AVX__)\nint x;\n#endif\n" + self.AVX1_CALL
        v = self._violations(after)
        self.assertEqual(len(v), 1, v)

    def test_or_with_non_avx_condition_is_not_a_guard(self):
        # `defined(__AVX__) || defined(X)` is true on a non-AVX build that defines X.
        body = "#if defined(__AVX__) || defined(VP_FORCE)\n" + self.AVX1_CALL + "#endif\n"
        v = self._violations(body)
        self.assertEqual(len(v), 1, v)

    def test_and_with_avx_condition_is_a_guard(self):
        body = "#if defined(__AVX__) && defined(VP_FAST)\n" + self.AVX1_CALL + "#endif\n"
        self.assertEqual(self._violations(body), [])

    def test_negative_control_props_avx2_and_missing_source_fail_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad_props = root / "Bad.items.props"
            bad_props.write_text(
                '<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">\n'
                '  <ItemDefinitionGroup><ClCompile>\n'
                '    <EnableEnhancedInstructionSet>AdvancedVectorExtensions2</EnableEnhancedInstructionSet>\n'
                '  </ClCompile></ItemDefinitionGroup>\n'
                '  <ItemGroup>\n'
                '    <ClCompile Include="$(MSBuildThisFileDirectory)MissingBaseline.cpp">\n'
                '      <EnableEnhancedInstructionSet>AdvancedVectorExtensions2</EnableEnhancedInstructionSet>\n'
                '    </ClCompile>\n'
                '  </ItemGroup>\n'
                '</Project>\n',
                encoding="utf-8",
            )
            prop_viols = check_props_file(bad_props)
            self.assertEqual(len(prop_viols), 2, prop_viols)
            scanned, src_viols = check_sources_from_props(bad_props, proj_dir=root)
            self.assertEqual(scanned, 1)
            self.assertEqual(len(src_viols), 1, src_viols)
            self.assertIn("missing source listed in props", src_viols[0])


if __name__ == "__main__":
    unittest.main()
