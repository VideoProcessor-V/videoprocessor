# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
import importlib.util
import io
import json
import os
import tempfile
import unittest
from contextlib import redirect_stdout

_p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_precision.py")
_s = importlib.util.spec_from_file_location("check_precision", _p)
N2 = importlib.util.module_from_spec(_s)
_s.loader.exec_module(N2)


def _w(root, rel, text):
    full = os.path.join(root, rel)
    os.makedirs(os.path.dirname(full), exist_ok=True)
    with open(full, "w", newline="\n") as fh:
        fh.write(text)


def _run(root, *args):
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = N2.main(["--root", root] + list(args))
    return rc, buf.getvalue()


class ClassifyTests(unittest.TestCase):
    def test_formats(self):
        for t in ("DXGI_FORMAT_R8G8B8A8_UNORM", "DXGI_FORMAT_R16_FLOAT", "TexFormat::R8", "x = \"rgba16hf\";", "RG16F"):
            self.assertEqual(N2.classify_line(t), ["fmt"], t)
        self.assertEqual(N2.classify_line("DXGI_FORMAT_R16_UNORM"), [])
        self.assertEqual(N2.classify_line("DXGI_FORMAT_R32_FLOAT"), [])

    def test_shifts_need_sample_context(self):
        self.assertEqual(N2.classify_line("auto y = lumaWord >> 6;"), ["shift"])
        self.assertEqual(N2.classify_line("int n = flags >> 4;"), [])
        self.assertEqual(N2.classify_line("x = luma >> 3;"), [])

    def test_named_shift_constant_counts_like_the_literal(self):
        # the 11-14 evasion: `>> 6` renamed to a constant equal to 6 must still be a hit
        src = "constexpr int kAxisFractionBits = 6;\nauto y = luma_word >> kAxisFractionBits;\n"
        hits = N2.scan_text("a.cpp", src, {})
        self.assertEqual([h["pattern"] for h in hits], ["shift"])
        self.assertEqual(N2.classify_line("v = luma >> kQ", {"kQ"}), ["shift"])
        self.assertEqual(N2.classify_line("v = luma >> ns::kQ", {"kQ"}), ["shift"])
        self.assertEqual(N2.classify_line("v = luma >> kQuad", {"kQ"}), [])

    def test_named_constant_defined_in_another_file(self):
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/a/Axis.h", "constexpr int kAxisFractionBits = 6;\n")
            _w(r, "src/VP-V/a/B.cpp", "auto y = luma;\n")
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            _w(r, "src/VP-V/a/B.cpp", "auto y = luma >> kAxisFractionBits;\n")
            rc, out = _run(r)
            self.assertEqual(rc, 1)
            self.assertIn("GREW src/VP-V/a/B.cpp", out)

    def test_named_constants_of_other_values_or_context_are_not_hits(self):
        src = "constexpr int kMode = 3;\nconstexpr int kBits = 6;\nauto a = luma >> kMode;\nauto b = flags >> kBits;\n"
        self.assertEqual(N2.scan_text("a.cpp", src, {}), [])

    def test_code_word_is_shift_context(self):
        # the context pattern once held a backspace byte, so "code" never matched
        self.assertEqual(N2.classify_line("v = (code >> 2) & 1;"), ["shift"])
        self.assertEqual(N2.classify_line("v = evenCode >> 6;"), ["shift"])
        self.assertEqual(N2.classify_line("v = flags >> 2;"), [])
        self.assertNotIn(bytes([8]), open(N2.__file__, "rb").read())

    def test_axis_fraction_shift_on_a_q6_sample_is_a_hit(self):
        # CHK-SHIFT-AXISFRAC (lead17 c4-s2a-fix G6): the S-2a floor `q6 >> kAxisFractionBits` was invisible because
        # neither `q6` nor the axis constant was a sample word
        src = ("constexpr int kAxisFractionBits = 6;\n"
               "inline uint32_t Floor10FromQ6(uint32_t q6) { return q6 >> kAxisFractionBits; }\n"
               "inline uint32_t Bin(uint32_t s) { const uint32_t bin = s >> kAxisFractionBits; return bin; }\n"
               "inline uint32_t Ns(uint32_t s) { return s >> AnalysisDomain::kAxisFractionBits; }\n")
        hits = N2.scan_text("a.h", src, {})
        self.assertEqual([(h["line"], h["pattern"]) for h in hits], [(2, "shift"), (3, "shift"), (4, "shift")])
        self.assertEqual(N2.classify_line("v = q6 >> 6;"), ["shift"])
        self.assertEqual(N2.classify_line("v = valueQ6 >> 4;"), ["shift"])
        self.assertEqual(N2.classify_line("v = axisCode >> 2;"), ["shift"])
        # the other widths and the left shift stay quiet; a plain flag shift is still not a sample
        self.assertEqual(N2.classify_line("v = q6 >> 3;"), [])
        self.assertEqual(N2.classify_line("v = q6 << kAxisFractionBits;", {"kAxisFractionBits"}), [])
        self.assertEqual(N2.classify_line("v = flags >> 4;"), [])

    def test_axis_fraction_shift_planted_in_a_tree_grows_the_file(self):
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/a/AnalysisAxis10.h", "constexpr int kAxisFractionBits = 6;\n")
            _w(r, "src/VP-V/a/Use.h", "inline uint32_t F(uint32_t q6) { return q6; }\n")
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            _w(r, "src/VP-V/a/Use.h", "inline uint32_t F(uint32_t q6) { return q6 >> kAxisFractionBits; }\n")
            rc, out = _run(r)
            self.assertEqual(rc, 1)
            self.assertIn("GREW src/VP-V/a/Use.h", out)

    def test_u8(self):
        self.assertEqual(N2.classify_line("std::vector<uint8_t> pixelBuf;"), ["u8"])
        self.assertEqual(N2.classify_line("std::vector<uint8_t> blob;"), [])

    def test_waiver_tag_needs_row_and_reason(self):
        self.assertEqual(N2.scan_text("a.h", "// PRECISION-OK 119#7: overlay\nx = \"r8\";\n", {}), [])
        self.assertEqual(len(N2.scan_text("a.h", "// PRECISION-OK\nx = \"r8\";\n", {})), 1)

    def test_comments_ignored(self):
        self.assertEqual(N2.scan_text("a.h", "// DXGI_FORMAT_R8_UNORM\n", {}), [])

    def test_static_and_inline_constexpr_shift_constants_are_detected(self):
        src = (
            "static constexpr int kShiftSix = 6;\n"
            "static const uint32_t kShiftFour = 4;\n"
            "inline static constexpr int kShiftTwo = 2;\n"
            "static constexpr int kNotShift = 5;\n"
            "auto a = luma >> kShiftSix;\n"
            "auto b = chroma >> kShiftFour;\n"
            "auto c = sample >> kShiftTwo;\n"
            "auto d = luma >> kNotShift;\n"
            "auto e = flags >> kShiftSix;\n"
        )
        hits = N2.scan_text("a.h", src, {})
        self.assertEqual([(h["line"], h["pattern"]) for h in hits], [(5, "shift"), (6, "shift"), (7, "shift")])

    def test_named_shift_does_not_self_trigger_on_axis_substring(self):
        # B11 #1a: generic named shift constants (like kAxisShift) must obey the same sample-word rule as literals.
        self.assertEqual(N2.classify_line("v = a >> kAxisShift;", {"kAxisShift"}), [])
        # Negative control: with an actual sample word on the line, kAxisShift IS still flagged.
        self.assertEqual(N2.classify_line("v = luma >> kAxisShift;", {"kAxisShift"}), ["shift"])

    def test_multiline_shift_dodge_caught_with_negative_controls(self):
        # B11: splitting `luma >> 4` or `luma >> kShift` across physical lines cannot evade the checker.
        self.assertEqual([h["pattern"] for h in N2.scan_text("a.h", "auto v = luma\n    >> 4;\n", {})], ["shift"])
        self.assertEqual([h["pattern"] for h in N2.scan_text("a.h", "auto v = luma >>\n    4;\n", {})], ["shift"])
        self.assertEqual(
            [h["pattern"] for h in N2.scan_text("a.h", "static constexpr int kS = 6;\nauto v = chroma\n    >> kS;\n", {})],
            ["shift"],
        )
        self.assertEqual(
            [h["pattern"] for h in N2.scan_text("a.h", "static constexpr int kS = 6;\nauto v = chroma >>\n    kS;\n", {})],
            ["shift"],
        )
        # Negative controls: separate statements across ';' do NOT cross-contaminate, and PRECISION-OK still waives.
        self.assertEqual(N2.scan_text("a.h", "int luma = 10;\nint x = y >> 6;\n", {}), [])
        self.assertEqual(N2.scan_text("a.h", "auto v = flags\n    >> 4;\n", {}), [])
        self.assertEqual(N2.scan_text("a.h", "// PRECISION-OK 119#7: bin\nauto v = luma\n    >> 4;\n", {}), [])


REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIGMA_DELTA = "shaders/Temporal sigma-delta.glsl"


def texture_formats(text):
    """{TEXTURE name: FORMAT operand} of a libplacebo hook file: the //! directive lines after each //!TEXTURE, up to the
    first line that is not a directive."""
    out, current = {}, None
    for line in text.splitlines():
        if not line.startswith("//!"):
            current = None
            continue
        words = line[3:].split()
        if len(words) >= 2 and words[0] == "TEXTURE":
            current = words[1]
        elif len(words) >= 2 and words[0] == "FORMAT" and current:
            out[current] = words[1]
    return out


class SigmaDeltaStateTests(unittest.TestCase):
    """P-CAMERA-ACQUIRE part 3 (spec p3-audit/p-camera-acquire-spec.md "Textures"): PREV, PREV_NEXT and LQPREV hold
    pre-quantisation values compared against 0 / 0.1-code floors, which fp16 rounds (derivation:
    SigmaDeltaStatePrecisionTests.Fp16StateBreaksTheZeroThresholdGate); they become rgba32f. At 6d216ca55 the ratchet fails
    with GREW shaders/Temporal sigma-delta.glsl: 3 > ceiling 0 and GREW class U: 61 > ceiling 58."""

    def test_real_tree_passes(self):
        rc, out = _run(REPO)
        self.assertEqual(rc, 0, out)

    def test_sigma_delta_state_formats(self):
        with open(os.path.join(REPO, SIGMA_DELTA), encoding="utf-8") as f:
            fmt = texture_formats(f.read())
        want = {"PREV": "rgba32f", "PREV_NEXT": "rgba32f", "LQPREV": "rgba32f",
                "RESID": "rgba16f", "RESID_NEXT": "rgba16f", "MVPREV": "rgba16f"}
        self.assertEqual({k: fmt.get(k) for k in want}, want)

    def test_rgba16f_still_detected(self):
        # Negative control: the ratchet still catches a NEW //!FORMAT rgba16f texture in a shader (rgba32f stays quiet).
        shader = ("//!TEXTURE STATE\n//!SIZE 16 16\n//!FORMAT rgba32f\n//!STORAGE\n\n"
                  "//!HOOK OUTPUT\n//!BIND HOOKED\n//!BIND STATE\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\n")
        with tempfile.TemporaryDirectory() as r:
            _w(r, "shaders/state.glsl", shader)
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            self.assertEqual(_run(r)[0], 0, "control: an rgba32f state texture is not a sub-12-bit format")
            _w(r, "shaders/state.glsl", shader.replace("//!HOOK OUTPUT", "//!TEXTURE NEWSTATE\n//!SIZE 16 16\n//!FORMAT rgba16f\n"
                                                                         "//!STORAGE\n\n//!HOOK OUTPUT", 1))
            rc, out = _run(r)
            self.assertEqual(rc, 1, out)
            self.assertIn("GREW shaders/state.glsl", out)

    def test_no_baseline_or_allow_room_for_the_state_textures(self):
        # Guard (passes at base): the fix is the format, not a ceiling edit or an allow row. The shader has no baseline ceiling,
        # class U keeps its 58, and the shader's rgba16f allow rows are exactly the three base ones (RESID, RESID_NEXT, MVPREV).
        with open(os.path.join(REPO, "tools/precision-baseline.json"), encoding="utf-8") as f:
            base = json.load(f)
        self.assertNotIn(SIGMA_DELTA, base.get("files", {}))
        self.assertNotIn(SIGMA_DELTA, base.get("sites", {}))
        self.assertLessEqual(base["classes"]["U"], 58)
        with open(os.path.join(REPO, "tools/precision-allow.json"), encoding="utf-8") as f:
            allow = json.load(f)["allow"]
        base_rows = sorted(["TEXTURE RESID\\n", "TEXTURE RESID_NEXT", "TEXTURE MVPREV"])
        rows = [e for e in allow if e["file"] == SIGMA_DELTA and "16f" in e["match"]]
        self.assertEqual(sorted(e.get("context", "") for e in rows), base_rows)
        self.assertEqual(sum(e.get("count", 1) for e in rows), 3)
        # Negative control: an added PREV row would be seen.
        extra = rows + [{"file": SIGMA_DELTA, "match": "FORMAT rgba16f", "context": "TEXTURE PREV\\n"}]
        self.assertNotEqual(sorted(e.get("context", "") for e in extra), base_rows)


class RatchetTests(unittest.TestCase):
    def test_class_ratchet_and_new_file(self):
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/a/A.h", "DXGI_FORMAT_R8_UNORM\n")
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            b = json.load(open(os.path.join(r, "tools/precision-baseline.json")))
            self.assertEqual(b["sites"]["src/VP-V/a/A.h"]["class"], "U")
            self.assertEqual(_run(r)[0], 0)
            _w(r, "src/VP-V/a/B.h", "DXGI_FORMAT_R8_UNORM\n")
            rc, out = _run(r)
            self.assertEqual(rc, 1)
            self.assertIn("GREW src/VP-V/a/B.h", out)
            _w(r, "src/VP-V/a/A.h", "int ok;\n")
            os.remove(os.path.join(r, "src/VP-V/a/B.h"))
            self.assertEqual(_run(r)[0], 0)
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            b = json.load(open(os.path.join(r, "tools/precision-baseline.json")))
            self.assertEqual(b["total"], 0)

    def test_selftest(self):
        self.assertEqual(N2.main(["--selftest"]), 0)


# P6-CHECKERS T-9: sub-12-bit format spellings the c9a7 regex missed (half float, 11/11/10, 8-bit UNORM, sRGB across
# DXGI_FORMAT_ / VK_FORMAT_ / libplacebo names / TexFormat enums, any case), and shader sources (.glsl/.hlsl/.hook/.comp,
# the top-level shaders/ folder) besides C++.
MISSED_SPELLINGS = (
    "DXGI_FORMAT_R16G16B16A16_FLOAT",
    "DXGI_FORMAT_R11G11B10_FLOAT",
    "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB",
    "DXGI_FORMAT_B8G8R8A8_UNORM_SRGB",
    "VK_FORMAT_R16G16B16A16_SFLOAT",
    "VK_FORMAT_R16_SFLOAT",
    "VK_FORMAT_R8_UNORM",
    "VK_FORMAT_R8G8B8A8_UNORM",
    "VK_FORMAT_R8G8B8A8_SRGB",
    "VK_FORMAT_B10G11R11_UFLOAT_PACK32",
    '"rgba16f"',
    '"rg16f"',
    '"r16hf"',
    "TexFormat::Rgba16f",
    "TexFormat::R16f",
    # mixed / other case of the same spellings
    '"RGBA16F"',
    '"Rg16F"',
    "TexFormat::RGBA16f",
    "dxgi_format_r11g11b10_float",
    "Vk_Format_R16G16B16A16_Sfloat",
)
# 32-bit float and 16-bit UNORM keep 12-bit precision: never flagged (negative controls).
FULL_PRECISION = (
    "DXGI_FORMAT_R32G32B32A32_FLOAT",
    "DXGI_FORMAT_R16G16B16A16_UNORM",
    "VK_FORMAT_R32G32B32A32_SFLOAT",
    "VK_FORMAT_R16G16B16A16_UNORM",
    '"rgba32f"',
    '"rgba16"',
    "TexFormat::Rgba32f",
    "TexFormat::RGBA32F",
    "TexFormat::RGBA16",
    "TexFormat::R16Unorm",
)


class FormatSpellingTests(unittest.TestCase):
    def test_each_missed_spelling_is_a_format_hit(self):
        for sp in MISSED_SPELLINGS:
            with self.subTest(spelling=sp):
                self.assertEqual(N2.classify_line("auto f = %s;" % sp), ["fmt"])

    def test_negative_control_full_precision_formats_are_not_hits(self):
        for sp in FULL_PRECISION:
            with self.subTest(spelling=sp):
                self.assertEqual(N2.classify_line("auto f = %s;" % sp), [])

    def _tree_run(self, files):
        """Baseline a tree holding only benign files, then add `files` ({rel: text}); return the checker output."""
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/a/Ok.cpp", "int ok;\n")
            _w(r, "shaders/ok.glsl", "vec4 hook() { return vec4(0.0); }\n")
            self.assertEqual(_run(r, "--write-baseline")[0], 0)
            for rel, text in files.items():
                _w(r, rel, text)
            return _run(r)

    def test_each_missed_spelling_grows_a_cpp_and_a_glsl_file(self):
        files, spelling_of = {}, {}
        for i, sp in enumerate(MISSED_SPELLINGS):
            cpp, glsl = "src/VP-V/a/Fmt%02d.cpp" % i, "shaders/fmt%02d.glsl" % i
            files[cpp] = "auto f = %s;\n" % sp
            files[glsl] = "const int f = %s;\n" % sp
            spelling_of[cpp] = spelling_of[glsl] = sp
        rc, out = self._tree_run(files)
        self.assertEqual(rc, 1, out)
        for rel in files:
            with self.subTest(file=rel, spelling=spelling_of[rel]):
                self.assertIn("GREW " + rel + ":", out)

    def test_negative_control_full_precision_files_do_not_grow(self):
        files = {}
        for i, sp in enumerate(FULL_PRECISION):
            files["src/VP-V/a/Full%02d.cpp" % i] = "auto f = %s;\n" % sp
            files["shaders/full%02d.glsl" % i] = "const int f = %s;\n" % sp
        files["shaders/sdr.glsl"] = "//!HOOK MAIN\n//!FORMAT rgba32f\n//!SAVE X\nvec4 hook() { return vec4(0.0); }\n"
        rc, out = self._tree_run(files)
        self.assertEqual(rc, 0, out)
        self.assertNotIn("GREW", out)

    def test_shader_extensions_and_vpv_shader_files_are_scanned(self):
        files = {
            "shaders/a.hlsl": "static const int kFmt = DXGI_FORMAT_R11G11B10_FLOAT;\n",
            "shaders/b.hook": "const int f = \"rgba16f\";\n",
            "shaders/c.comp": "layout(rgba16f, binding = 0) uniform writeonly image2D outImg;\n",
            "src/VP-V/modules/x/shared/d.glsl": "layout(rg16f, binding = 1) uniform readonly image2D vec;\n",
        }
        rc, out = self._tree_run(files)
        self.assertEqual(rc, 1, out)
        for rel in files:
            with self.subTest(file=rel):
                self.assertIn("GREW " + rel + ":", out)

    def test_glsl_image_layout_format_is_a_hit(self):
        rc, out = self._tree_run({"shaders/img.glsl": "layout(rgba16f) uniform image2D outImg;\n"})
        self.assertEqual(rc, 1, out)
        self.assertIn("GREW shaders/img.glsl:", out)

    def test_hook_format_directive_is_a_hit_and_prose_comments_are_not(self):
        # libplacebo / mpv user shaders declare a texture's storage as `//!FORMAT <name>`: a directive, not a comment.
        rc, out = self._tree_run({"shaders/save.glsl": "//!HOOK MAIN\n//!FORMAT rgba16f\n//!SAVE X\nvec4 hook() { return vec4(0.0); }\n",
                                  "shaders/prose.glsl": "// the output is rgba16f here\n/* r8 placeholder, rgba16hf */\nint ok;\n"})
        self.assertEqual(rc, 1, out)
        self.assertIn("GREW shaders/save.glsl:", out)
        self.assertNotIn("shaders/prose.glsl", out)


if __name__ == "__main__":
    unittest.main()
