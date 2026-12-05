# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""N2 precision ratchet (doc 124 s2.2 N2; principle: 12-bit end to end; sweep refs/119).

Usage: python -I tools/check_precision.py [--root P] [--since REF] [--write-baseline] [--strict]

Greps production code (src/VP-V, src/VideoProcessor-Lib, src/VideoProcessor-VPRenderer; tests skipped,
comments stripped) for sub-12-bit video paths:

  fmt     DXGI R8 / R8G8 / RGBA8 / BGRA8 / R10G10B10A2 / R16_FLOAT / R16G16_FLOAT, TexFormat R8,
          RG16F / RGBA16F / R16F, pl format strings "r8" "rgba8" "rgba16hf" "r16f"
  shift   `>> 2|4|6` on a line that names a sample (luma / chroma / plane / code / word / pixel ...)
  u8      uint8_t pixel buffers (uint8_t* / vector<uint8_t> on a plane / pixel / luma / rgb line)

Each file is keyed in the baseline "sites" map to a refs/119 row and a class: A allowed, O allowed only with
a row ID (Bill-owned), T and R counted (to fix), U unclassified. Gate: per-file counts and per-class totals
only shrink; a file not in the baseline has ceiling 0; --since REF lists hits on added lines as NEW. A new
legitimate site needs a baseline entry with a refs/119 row ID (checker-owner approval); an inline
"// PRECISION-OK <ROW>: <why>" on the same or previous line waives one line.
Seed (refs/119): R 13, T 10, O 8, A 28 = 59 sites. Exit 0 / 1 violation / 2 error.
"""
import argparse
import importlib.util
import os
import re
import sys


def _lib():
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "compliance_lib.py")
    s = importlib.util.spec_from_file_location("compliance_lib", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


L = _lib()
BASELINE = "tools/precision-baseline.json"
SCAN_ROOTS = ["src/VP-V", "src/VideoProcessor-Lib", "src/VideoProcessor-VPRenderer", "shaders"]
# Sub-12-bit surface formats (P6-CHECKERS T-9). Prefixed, quoted, layout() and //!FORMAT spellings match case-insensitively
# (DXGI_FORMAT_ / VK_FORMAT_ / TexFormat::Rgba16f / "rgba16f" / layout(rgba16f) / //!FORMAT rgba16f); the bare tokens keep their
# case-sensitive upper-case form so a local identifier named r16f is not a format. 32-bit float and 16-bit UNORM/UINT are NOT matched.
_DXGI = (r"R8_UNORM|R8G8_UNORM|R8G8B8A8_UNORM|B8G8R8A8_UNORM|R8G8B8A8_UNORM_SRGB|B8G8R8A8_UNORM_SRGB|R10G10B10A2_UNORM"
         r"|R16_FLOAT|R16G16_FLOAT|R16G16B16A16_FLOAT|R11G11B10_FLOAT")
_VK = (r"R8_UNORM|R8G8_UNORM|R8G8B8A8_UNORM|B8G8R8A8_UNORM|R8_SRGB|R8G8_SRGB|R8G8B8A8_SRGB|B8G8R8A8_SRGB"
       r"|A2B10G10R10_UNORM_PACK32|A2R10G10B10_UNORM_PACK32|R16_SFLOAT|R16G16_SFLOAT|R16G16B16A16_SFLOAT|B10G11R11_UFLOAT_PACK32")
# libplacebo / GLSL image-format names: pl_find_named_fmt, layout(<fmt>), //!FORMAT <fmt>
_NAMED = (r"r8|rg8|rgb8|rgba8|bgra8|rgb10a2|rgb10_a2|rg11b10f|r11f_g11f_b10f"
          r"|r16f|rg16f|rgb16f|rgba16f|r16hf|rg16hf|rgb16hf|rgba16hf")
FMT_CI = re.compile(
    r"\bDXGI_FORMAT_(?:" + _DXGI + r")\b"
    r"|\bVK_FORMAT_(?:" + _VK + r")\b"
    r"|\bTexFormat::(?:" + _NAMED + r")\b"
    r"|\"(?:" + _NAMED + r")\""
    r"|\blayout\s*\([^)]*\b(?:" + _NAMED + r")\b"
    r"|\bFORMAT\s+(?:" + _NAMED + r")\b", re.I)
FMT_BARE = re.compile(r"\b(?:R8_UNORM|TexFormat::R8|RG16F|RGBA16F|R16F)\b")
DIRECTIVE = re.compile(r"^([ \t]*)//![ \t]*(?=FORMAT\b)", re.M)
SHADER_EXTS = (".glsl", ".hlsl", ".hlsli", ".hook", ".comp", ".vert", ".frag", ".fx")


class _FormatRule:
    """The one format rule: a line is a sub-12-bit format when the case-insensitive spellings or the bare tokens match."""
    def search(self, line):
        return FMT_CI.search(line) or FMT_BARE.search(line)


FMT = _FormatRule()


def has_format(line):
    return bool(FMT.search(line))
SHIFT = re.compile(r">>\s*(2|4|6)\b")
# A named constant equal to an axis shift (2/4/6) counts exactly like the literal (rule 19: renaming the
# literal to a constant of the same value is not a fix). Handles static/inline either before or after constexpr/const.
SHIFT_CONST_DEF = re.compile(
    r"\b(?:(?:static|inline)\s+)*(?:constexpr|const)\s+(?:(?:static|inline)\s+)*[\w:]+\s+(\w+)\s*=\s*(?:2|4|6)\s*[;,]"
)
# CHK-SHIFT-AXISFRAC (102b; lead17 c4-s2a-fix G6): `q6` (a sample on the Q6 analysis axis) and `axis` are sample words;
# `kAxisFractionBits` specifically names the Q6 analysis-axis fractional-bits shift even on an abbreviated variable `s`.
# Generic named shifts (e.g. `kAxisShift`) are stripped before testing SHIFT_CTX so named and literal shifts follow the
# same sample-word rule (B11 #1a).
SHIFT_CTX = re.compile(r"luma|chroma|plane|sample|code|word|y10|intensity|p010|q6|axis", re.I)
SELF_CTX_SHIFT_NAMES = frozenset({"kAxisFractionBits"})
U8 = re.compile(r"uint8_t\s*\*|vector\s*<\s*(std::)?uint8_t")
U8_CTX = re.compile(r"pixel|plane|luma|chroma", re.I)
TAG = re.compile(r"PRECISION-OK\s+\S+:\s*\S")
CLASSES = ("A", "O", "T", "R", "U")


def shift_constants(text):
    return set(SHIFT_CONST_DEF.findall(text))


_NAMED_CACHE = {}


def _named_shift(names):
    if not names:
        return None
    key = frozenset(names)
    if key not in _NAMED_CACHE:
        _NAMED_CACHE[key] = _build_named_shift(key)
    return _NAMED_CACHE[key]


def _build_named_shift(names):
    return re.compile(r">>\s*(?:[\w:]*::)?(" + "|".join(re.escape(n) for n in sorted(names)) + r")\b")


def _has_shift_hit(line, names=None):
    if SHIFT.search(line) and SHIFT_CTX.search(line):
        return True
    named = _named_shift(names)
    if not named:
        return False
    matches = list(named.finditer(line))
    if not matches:
        return False
    if any(m.group(1) in SELF_CTX_SHIFT_NAMES for m in matches):
        return True
    return bool(SHIFT_CTX.search(named.sub(" ", line)))


def classify_line(line, names=None):
    ids = []
    if has_format(line):
        ids.append("fmt")
    if _has_shift_hit(line, names):
        ids.append("shift")
    if U8.search(line) and U8_CTX.search(line):
        ids.append("u8")
    return ids


def _is_waived(raw, *line_nos):
    for no in line_nos:
        if 1 <= no <= len(raw) and TAG.search(raw[no - 1]):
            return True
    return False


def scan_text(rel, text, sites, names=None):
    raw = text.splitlines()
    # libplacebo hook directives live in "//!" comment lines: keep their //!FORMAT <name> operand visible to the scan.
    stripped_text = L.strip_comments(DIRECTIVE.sub(r"\1", text))
    names = set(names or ()) | shift_constants(stripped_text)
    named = _named_shift(names)
    rhs_start_re = re.compile(
        r"^(?:2|4|6|(?:[\w:]*::)?(?:" + "|".join(re.escape(n) for n in sorted(names)) + r"))\b"
    ) if names else re.compile(r"^(?:2|4|6)\b")
    cls = sites.get(rel, {}).get("class", "U")
    out = []
    prev_s = ""
    prev_no = 0
    for no, line in enumerate(stripped_text.splitlines(), 1):
        s = line.strip()
        ids = classify_line(line, names)
        multiline_shift = False
        if s and not s.startswith("#") and "shift" not in ids and prev_s:
            # B11 multi-line shift dodge closure: catch `luma\n  >> 4;` / `luma\n  >> kShift;`
            # and `luma >>\n  4;` / `luma >>\n  kShift;` across an adjacent expression continuation.
            prev_continues = not prev_s.endswith((";", "{", "}", ","))
            starts_shift = s.startswith(">>") and not s.startswith(">>>") and bool(SHIFT.match(s) or (named and named.match(s)))
            split_after_op = prev_s.endswith(">>") and not prev_s.endswith(">>>") and bool(rhs_start_re.match(s))
            if prev_continues and (starts_shift or split_after_op):
                if _has_shift_hit(prev_s + " " + s, names):
                    ids.append("shift")
                    multiline_shift = True
        prev_hit_no = prev_no
        if s and not s.startswith("#"):
            prev_s = s
            prev_no = no
        elif not s:
            prev_s = ""
            prev_no = 0
        else:
            prev_s = ""
            prev_no = 0
        if not ids:
            continue
        waive_lines = (no, no - 1, prev_hit_no, prev_hit_no - 1) if multiline_shift else (no, no - 1)
        if _is_waived(raw, *waive_lines):
            continue
        out.append({"file": rel, "line": no, "pattern": "+".join(ids), "class": cls, "text": s[:140],
                    "ctx": "\n".join(raw[max(0, no - 4):no])})
    return out


ALLOW = "tools/precision-allow.json"
ALLOW_FIELDS = ("file", "match", "reason", "row")


def apply_allow(hits, entries):
    """(kept, allowed_count, errors). Each entry waives exactly `count` (default 1) hits of ONE file whose stripped text matches
    `match` (a regex) and, when given, whose three preceding raw lines also match `context`. An entry without file / match /
    reason / row, one whose waived-hit count differs from `count` (stale or too broad), or a duplicate is an error, so an allow
    entry can never quietly cover a different or additional site."""
    errors, used, keys = [], {}, set()
    for i, e in enumerate(entries):
        if not isinstance(e, dict) or any(not isinstance(e.get(f), str) or not e[f].strip() for f in ALLOW_FIELDS):
            errors.append("allow entry #%d needs non-empty file/match/reason/row" % i)
            continue
        key = (e["file"], e["match"], e.get("context", ""))
        if key in keys:
            errors.append("allow entry #%d (%s) is listed twice" % (i, e["file"]))
            continue
        keys.add(key)
        used[i] = 0
    kept, allowed = [], 0
    for h in hits:
        for i, e in enumerate(entries):
            if i not in used or e["file"] != h["file"] or not re.search(e["match"], h["text"]):
                continue
            if e.get("context") and not re.search(e["context"], h["ctx"]):
                continue
            used[i] += 1
            allowed += 1
            break
        else:
            kept.append(h)
    for i, n in sorted(used.items()):
        want = entries[i].get("count", 1)
        if n != want:
            errors.append("allow entry #%d (%s: %s) waived %d hit(s), expected %d (stale or too broad)" % (
                i, entries[i]["file"], entries[i]["match"][:50], n, want))
    return kept, allowed, errors


def scan(root, sites):
    roots = [r for r in SCAN_ROOTS if os.path.isdir(os.path.join(root, r))]
    files = [(rel, L.read(full)) for rel, full in
             L.iter_files(root, roots, exts=L.EXTS + SHADER_EXTS, exempt_prefixes=("src/VP-V/tests/",))]
    names = set()
    for _, text in files:
        names |= shift_constants(L.strip_comments(text))
    hits = []
    for rel, text in files:
        hits.extend(scan_text(rel, text, sites, names))
    allow = L.load_json(os.path.join(root, ALLOW))
    entries = allow.get("allow", []) if isinstance(allow, dict) else []
    hits, allowed, errors = apply_allow(hits, entries)
    if errors:
        raise RuntimeError("; ".join(errors[:6]))
    if allowed:
        print("N2 precision: %d site(s) allow-listed per site in %s (file + match + reason + row)" % (allowed, ALLOW))
    for h in hits:
        h.pop("ctx", None)
    return hits


def per_class(hits):
    c = {k: 0 for k in CLASSES}
    for h in hits:
        c[h["class"]] = c.get(h["class"], 0) + 1
    return c


def selftest_failures():
    """Names of the failed selftest checks (empty when all pass): every format spelling, the literal axis shifts, a named
    shift constant (constexpr/const, plain and namespace-qualified, only for the values 2/4/6), the uint8 pixel-buffer rule
    with its context word, and the PRECISION-OK waiver on the same or the previous line."""
    failed = []

    def check(name, cond):
        if not cond:
            failed.append(name)
    for fmt in ("DXGI_FORMAT_R8_UNORM,", "DXGI_FORMAT_R8G8_UNORM", "DXGI_FORMAT_R8G8B8A8_UNORM", "DXGI_FORMAT_B8G8R8A8_UNORM",
                "DXGI_FORMAT_R10G10B10A2_UNORM", "DXGI_FORMAT_R16_FLOAT", "DXGI_FORMAT_R16G16_FLOAT", "x = R8_UNORM;",
                "TexFormat::R8", "auto f = RGBA16F;", 'fmt = "rgba8";', 'fmt = "r16f";'):
        check("format: " + fmt, classify_line(fmt) == ["fmt"])
    for fmt in ("DXGI_FORMAT_R32_FLOAT", "DXGI_FORMAT_R16_UNORM", "int r8bits = 3;", "DXGI_FORMAT_R32G32B32A32_FLOAT",
                "DXGI_FORMAT_R16G16B16A16_UNORM", "VK_FORMAT_R32G32B32A32_SFLOAT", 'f = "rgba32f";', "TexFormat::Rgba32f",
                "layout(rgba32f) uniform image2D i;", "//!FORMAT rgba32f", "int r16f = 1;"):
        check("not a format: " + fmt, classify_line(fmt) == [])
    for fmt in ("DXGI_FORMAT_R16G16B16A16_FLOAT", "dxgi_format_r16g16b16a16_float", "DXGI_FORMAT_R11G11B10_FLOAT",
                "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB", "DXGI_FORMAT_B8G8R8A8_UNORM_SRGB", "VK_FORMAT_R16G16B16A16_SFLOAT",
                "VK_FORMAT_B10G11R11_UFLOAT_PACK32", "VK_FORMAT_R8G8B8A8_SRGB", "VK_FORMAT_R8G8B8A8_UNORM",
                "VK_FORMAT_A2B10G10R10_UNORM_PACK32", 'f = "rgba16f";', 'f = "RG16F";', 'f = "r16hf";', 'f = "rg16hf";',
                "x == TexFormat::Rgba16f", "x == TexFormat::RGBA16F", "layout(rgba16f, binding = 0) uniform image2D i;",
                "layout(binding = 1, r8) uniform image2D i;"):
        check("widened format spelling: " + fmt, classify_line(fmt) == ["fmt"])
    check("a //!FORMAT directive is scanned", [h["pattern"] for h in scan_text("a.glsl", "//!TEXTURE T\n//!FORMAT rgba16f\n", {})] == ["fmt"])
    check("a commented //!FORMAT-like prose line is not", not scan_text("a.glsl", "// the FORMAT rgba16f note\n", {}))
    kept, n, errs = apply_allow([{"file": "a.h", "text": "x == DXGI_FORMAT_R16G16B16A16_FLOAT", "ctx": ""}],
                                [{"file": "a.h", "match": "R16G16B16A16", "reason": "r", "row": "x"}])
    check("an allow entry waives exactly its one hit", not kept and n == 1 and not errs)
    _, _, errs = apply_allow([], [{"file": "a.h", "match": "R16G16B16A16", "reason": "r", "row": "x"}])
    check("a stale allow entry is an error", len(errs) == 1)
    _, _, errs = apply_allow([{"file": "a.h", "text": "R16F", "ctx": ""}], [{"file": "a.h", "match": "R16F", "reason": "", "row": "x"}])
    check("an allow entry without a reason is an error", len(errs) >= 1)
    kept, n, errs = apply_allow([{"file": "a.h", "text": "R16F", "ctx": ""}, {"file": "a.h", "text": "R16F", "ctx": ""}],
                                [{"file": "a.h", "match": "R16F", "reason": "r", "row": "x"}])
    check("an allow entry that waives more than its count is an error", len(errs) == 1)
    for n in (2, 4, 6):
        check("literal shift %d" % n, classify_line("v = luma >> %d;" % n) == ["shift"])
    check("shift 3 is not an axis shift", classify_line("v = luma >> 3;") == [])
    check("shift 8 is not an axis shift", classify_line("v = luma >> 8;") == [])
    check("a shift without a sample word", classify_line("int x = y >> 6;") == [])
    check("shift context words", all(classify_line("v = %s >> 4;" % w) == ["shift"] for w in ("chroma", "plane", "sample", "code", "word", "y10", "intensity", "p010")))
    defs = shift_constants("constexpr int kAxisShift = 4;\nstatic const uint32_t kOther = 5;\nconstexpr int kSix = 6, kEight = 8;\n"
                           "static constexpr int kStaticShift = 6;\ninline static constexpr int kInlineShift = 2;\n"
                           "static const uint32_t kStaticConst = 4;\n")
    check("named shift constants are the 2/4/6 ones", defs == {"kAxisShift", "kSix", "kStaticShift", "kInlineShift", "kStaticConst"})
    check("named shift is flagged like the literal", classify_line("v = luma >> kAxisShift;", {"kAxisShift"}) == ["shift"])
    check("namespace-qualified named shift", classify_line("v = luma >> Ns::kAxisShift;", {"kAxisShift"}) == ["shift"])
    check("a named constant not in the set is not flagged", classify_line("v = luma >> kOther;", {"kAxisShift"}) == [])
    check("named shift without a sample word", classify_line("v = a >> kAxisShift;", {"kAxisShift"}) == [])
    check("named shift needs the names", classify_line("v = luma >> kAxisShift;") == [])
    check("scan_text takes a constant defined in the same file",
          [h["pattern"] for h in scan_text("a.h", "static constexpr int kS = 6;\nauto v = luma >> kS;\n", {})] == ["shift"])
    check("scan_text takes a constant from other files", [h["pattern"] for h in scan_text("a.h", "auto v = luma >> kS;\n", {}, {"kS"})] == ["shift"])
    check("scan_text catches multi-line split shift",
          [h["pattern"] for h in scan_text("a.h", "auto v = luma\n    >> 4;\n", {})] == ["shift"]
          and [h["pattern"] for h in scan_text("a.h", "auto v = luma >>\n    4;\n", {})] == ["shift"])
    check("multi-line shift does not cross a semicolon boundary",
          not scan_text("a.h", "int luma = 1;\nint x = y >> 6;\n", {}))
    check("a constant of another value is not a shift", not scan_text("a.h", "constexpr int kS = 7;\nauto v = luma >> kS;\n", {}))
    check("u8 pixel buffer", classify_line("std::vector<uint8_t> pixels;") == ["u8"] and classify_line("uint8_t* luma;") == ["u8"])
    check("u8 without a pixel word", classify_line("std::vector<uint8_t> bytes;") == [])
    check("shift and u8 together", classify_line("uint8_t* plane = p >> 4;") == ["shift", "u8"])
    waived = "// PRECISION-OK 119#7: bytes\nx = \"r8\";\n"
    check("waiver on the previous line", not scan_text("a.h", waived, {}))
    check("waiver on the same line", not scan_text("a.h", 'x = "r8"; // PRECISION-OK 119#7: bytes\n', {}))
    check("a waiver needs a reason", len(scan_text("a.h", '// PRECISION-OK 119#7:\nx = "r8";\n', {})) == 1)
    check("a waiver two lines up does not count", len(scan_text("a.h", '// PRECISION-OK 119#7: why\n\nx = "r8";\n', {})) == 1)
    check("comments are stripped", not scan_text("a.h", '// x = "r8";\n', {}))
    check("the class comes from the sites table", scan_text("a.h", 'x = "r8";\n', {"a.h": {"class": "A"}})[0]["class"] == "A")
    check("an unlisted file is class U", scan_text("a.h", 'x = "r8";\n', {})[0]["class"] == "U")
    return failed


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if "--selftest" in argv:
        return L.selftest_ok("precision", not selftest_failures())
    pre = argparse.ArgumentParser(add_help=False)
    pre.add_argument("--root", default=L.repo_root())
    pre.add_argument("--baseline")
    known, _ = pre.parse_known_args(argv)
    base = L.load_json(known.baseline or os.path.join(known.root, BASELINE)) or {}
    sites = base.get("sites", {})

    def extra(old, hits):
        keep = dict(sites)
        for h in hits:
            keep.setdefault(h["file"], {"row": "UNCLASSIFIED", "class": "U"})
        return {"sites": {f: v for f, v in keep.items() if any(h["file"] == f for h in hits)}}

    return L.run_ratchet("N2 precision", lambda root: scan(root, sites), argv, BASELINE,
                         "a new sub-12-bit format/shift/buffer; keep 12-bit (f32/unorm16) or add a baseline site with a refs/119 row ID.",
                         per_class=per_class, extra_fn=extra)


if __name__ == "__main__":
    sys.exit(main())
