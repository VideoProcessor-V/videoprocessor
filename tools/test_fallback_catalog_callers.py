# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D B item 4 (R13): FallbackCatalog caller census. Every id listed by FallbackCatalog::AllIds() must be reachable
from PRODUCTION code: either the id literal appears in a production file, or a production file names a catalog function
or class whose body engages / releases the id. A catalog row that nothing in production can engage is a dead "Fallbacks
engaged" entry (no silent fallbacks works both ways: a row the user can never see is no visibility at all).

Production = src/**/*.{cpp,h,inl,hpp} outside tests folders, *Tests.cpp / *Test.cpp, 3rdparty and x64, with comments
stripped, and excluding the catalog files themselves (FallbackCatalog.cpp/.h, FallbackPlainText.h).

PRE_EXISTING lists the ids that were already caller-less at 953515e85 for causes outside CF-D (reported to the CF-D
integrator for the LOW sweep). It is a ratchet, not an allow-list for new rows: an id listed there that gains a caller
or leaves the catalog fails the census until it is removed from the list, and no id may be added to it.
grain_sep.repeat_gate_off is deliberately NOT listed: at 953515e85 it has no production caller, so this census fails
there; the CF-D blue removal of the row turns it green.

Run: python -I tools/test_fallback_catalog_callers.py
"""
import importlib.util
import os
import re
import shutil
import tempfile
import unittest

_TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_TOOLS)


def _lib():
    p = os.path.join(_TOOLS, "compliance_lib.py")
    s = importlib.util.spec_from_file_location("compliance_lib", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


L = _lib()
CATALOG_CPP = "src/VP-V/core/FallbackCatalog.cpp"
CATALOG_H = "src/VP-V/core/FallbackCatalog.h"
PLAIN = "src/VP-V/core/FallbackPlainText.h"
CATALOG_FILES = (CATALOG_CPP, CATALOG_H, PLAIN)
EXTS = (".cpp", ".h", ".inl", ".hpp")
SKIP_PARTS = ("3rdparty", "x64", "tests")

# Caller-less at 953515e85 (base of claude/cfd-slot-red), causes outside CF-D. Shrink only.
PRE_EXISTING = frozenset({
    "composed vectors",
    "custom hooks",
    "diagnostic override",
    "output range",
    "output request",
    "refresh rate",
    "skeleton_admission",
    "subtitle detection",
    "td motion",
})

HEADER_NAME = re.compile(r"\b(?:class|struct)\s+(\w+)|(\w+)\s*\([^()]*(?:\([^()]*\)[^()]*)*\)\s*(?:const\s*)?(?:noexcept\s*)?$")
STRING_LITERAL = re.compile(r'"((?:[^"\\\n]|\\.)*)"')
PREPROCESSOR = re.compile(r"^[ \t]*#.*$", re.M)
# A use of a catalog function or class: a call, a brace init or a declaration, never a member (.x / ->x) or a path.
USE = re.compile(r"(?<![\w.>/])([A-Za-z_]\w*)\s*(?=[({]|[ \t]+[A-Za-z_])")
CHAR_LITERAL = re.compile(r"'(?:[^'\\\n]|\\.)'")
KEYWORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "namespace", "else", "do"}


def all_ids(cpp_text):
    """The ids of AllIds()'s kIds[] table, in order."""
    m = re.search(r"AllIds\s*\(\s*\)\s*\{.*?kIds\s*\[\s*\]\s*=\s*\{(.*?)\};", cpp_text, re.S)
    if not m:
        raise RuntimeError("AllIds() kIds[] table not found in " + CATALOG_CPP)
    return re.findall(r'"([^"]+)"', m.group(1))


def enclosing_names(stripped):
    """[(literal, [(kind, name) of the enclosing classes/functions, outermost first])] for every string literal in
    comment-stripped text; kind is "class" for class/struct bodies and "func" for function bodies."""
    out, stack, last_stop = [], [], 0
    i, n = 0, len(stripped)
    while i < n:
        c = stripped[i]
        if c == '"':
            j = i + 1
            while j < n and stripped[j] != '"':
                j += 2 if stripped[j] == "\\" else 1
            out.append((stripped[i + 1:j], [s for s in stack if s]))
            i = j + 1
            continue
        if c == "{":
            head = stripped[last_stop:i].strip()
            m = HEADER_NAME.search(head)
            entry = None
            if m and m.group(1):
                entry = ("class", m.group(1))
            elif m and m.group(2) not in KEYWORDS:
                entry = ("func", m.group(2))
            stack.append(entry)
            last_stop = i + 1
        elif c == "}":
            if stack:
                stack.pop()
            last_stop = i + 1
        elif c == ";":
            last_stop = i + 1
        i += 1
    return out


def id_owners(root):
    """{id: set(catalog names a production caller must use)}: the outermost enclosing class when the literal sits in a
    class (its member names are too generic to search for), else the innermost function; AllIds() itself excluded."""
    owners = {}
    for rel in (CATALOG_CPP, CATALOG_H):
        text = L.strip_comments(L.read(os.path.join(root, rel)))
        for literal, scopes in enclosing_names(text):
            if any(name == "AllIds" for _, name in scopes) or not scopes:
                continue
            classes = [name for kind, name in scopes if kind == "class"]
            owners.setdefault(literal, set()).add(classes[0] if classes else scopes[-1][1])
    return owners


def production_texts(root):
    texts = []
    for dp, dn, fn in os.walk(os.path.join(root, "src")):
        dn[:] = sorted(d for d in dn if d not in SKIP_PARTS)
        for f in sorted(fn):
            if not f.endswith(EXTS) or f.endswith(("Tests.cpp", "Test.cpp")):
                continue
            full = os.path.join(dp, f)
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            if rel in CATALOG_FILES:
                continue
            texts.append(L.strip_comments(L.read(full)))
    return "\n".join(texts)


def callerless(root):
    """Catalog ids with no production caller, sorted."""
    ids = all_ids(L.read(os.path.join(root, CATALOG_CPP)))
    owners = id_owners(root)
    prod = production_texts(root)
    prod = CHAR_LITERAL.sub(" ", prod)
    literals = set(m.group(1) for m in STRING_LITERAL.finditer(prod))
    code = PREPROCESSOR.sub(" ", STRING_LITERAL.sub(" ", prod))
    idents = set(USE.findall(code))
    return sorted(i for i in ids if i not in literals and not (owners.get(i, set()) & idents))


class CatalogCallerCensus(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dead = callerless(ROOT)   # one scan of the repository for the class

    def test_every_catalog_id_has_a_production_caller(self):
        missing = [i for i in self.dead if i not in PRE_EXISTING]
        self.assertEqual(missing, [], "catalog ids nothing in production can engage (dead Fallbacks engaged rows): %s" % missing)

    def test_dead_repeat_gate_row_is_not_excused(self):
        # The R13 row may only go green by leaving the catalog (or by gaining a real caller), never by being listed.
        self.assertNotIn("grain_sep.repeat_gate_off", PRE_EXISTING)

    def test_pre_existing_list_only_shrinks(self):
        ids = set(all_ids(L.read(os.path.join(ROOT, CATALOG_CPP))))
        dead = set(self.dead)
        gone = sorted(PRE_EXISTING - ids)
        wired = sorted((PRE_EXISTING & ids) - dead)
        self.assertEqual(gone, [], "listed ids no longer in the catalog: remove them from PRE_EXISTING")
        self.assertEqual(wired, [], "listed ids now have a production caller: remove them from PRE_EXISTING")


class CensusNegativeControls(unittest.TestCase):
    """The census on a synthetic tree: it must flag a caller-less row and clear it only for a real production caller."""

    def setUp(self):
        self.root = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.root, True)
        self.put(CATALOG_H, "namespace FallbackCatalog {\n\tDecision Alpha(bool on);\n\tDecision Beta(bool on);\n}\n")
        self.put(CATALOG_CPP, (
            "namespace FallbackCatalog\n{\n"
            "\tDecision Alpha(bool on)\n\t{\n\t\treturn on ? Engaged(\"alpha.row\", \"x\") : Released(\"alpha.row\");\n\t}\n"
            "\tDecision Beta(bool on) { return on ? Engaged(\"beta row\", \"y\") : Released(\"beta row\"); }\n"
            "\tstd::vector<std::string> AllIds()\n\t{\n\t\tstatic const char* const kIds[] = {\n"
            "\t\t\t\"alpha.row\",\n\t\t\t\"beta row\",\n\t\t};\n\t\treturn {};\n\t}\n}\n"))
        self.put(PLAIN, '{ "alpha.row", "Alpha" },\n{ "beta row", "Beta" },\n')
        self.put("src/VP-V/modules/x/X.cpp", "void Run() { Use(FallbackCatalog::Beta(true)); }\n")

    def put(self, rel, text):
        path = os.path.join(self.root, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)

    def test_ids_and_owners_are_read(self):
        self.assertEqual(all_ids(L.read(os.path.join(self.root, CATALOG_CPP))), ["alpha.row", "beta row"])
        owners = id_owners(self.root)
        self.assertIn("Alpha", owners["alpha.row"])
        self.assertIn("Beta", owners["beta row"])
        self.assertNotIn("AllIds", owners.get("alpha.row", set()))

    def test_a_row_without_a_production_caller_is_flagged(self):
        self.assertEqual(callerless(self.root), ["alpha.row"])

    def test_a_caller_in_a_tests_file_does_not_count(self):
        self.put("src/VP-V/tests/AlphaTests.cpp", "void T() { FallbackCatalog::Alpha(true); }\n")
        self.put("src/VP-V/modules/x/tests/Helper.h", "inline void H() { FallbackCatalog::Alpha(true); }\n")
        self.assertEqual(callerless(self.root), ["alpha.row"])

    def test_a_caller_in_a_comment_does_not_count(self):
        self.put("src/VP-V/modules/y/Y.cpp", "// FallbackCatalog::Alpha(true) engages alpha.row\nvoid Y() {}\n")
        self.assertEqual(callerless(self.root), ["alpha.row"])

    def test_a_similar_name_does_not_count(self):
        self.put("src/VP-V/modules/y/Y.cpp", "void Y() { AlphaBeta(1); NotAlpha(2); }\n")
        self.assertEqual(callerless(self.root), ["alpha.row"])

    def test_a_member_or_include_path_of_the_same_name_does_not_count(self):
        self.put("src/VP-V/modules/y/Y.cpp", "#include <VP-V/modules/y/Alpha.h>\nvoid Y() { m.Alpha(1); p->Alpha(2); n = q.Alpha.x; }\n")
        self.assertEqual(callerless(self.root), ["alpha.row"])

    def test_a_production_function_caller_clears_the_row(self):
        self.put("src/VP-V/modules/y/Y.cpp", "void Y() { Sync(FallbackCatalog::Alpha(false)); }\n")
        self.assertEqual(callerless(self.root), [])

    def test_a_direct_id_literal_in_production_clears_the_row(self):
        self.put("src/VideoProcessor-Lib/Host.cpp", 'void H() { fallbacks.Engage("alpha.row", "z"); }\n')
        self.assertEqual(callerless(self.root), [])


if __name__ == "__main__":
    unittest.main()
