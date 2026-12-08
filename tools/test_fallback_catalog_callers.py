# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D B item 4 (R13): FallbackCatalog caller census. Every id listed by FallbackCatalog::AllIds() must be reachable
from PRODUCTION code: either the id literal appears in a production file, or a production file names a catalog function
or class whose body engages / releases the id. A catalog row that nothing in production can engage is a dead "Fallbacks
engaged" entry (no silent fallbacks works both ways: a row the user can never see is no visibility at all).

Production = src/**/*.{cpp,h,inl,hpp} outside tests folders, *Tests.cpp / *Test.cpp, 3rdparty and x64, with comments
stripped, and excluding the catalog files themselves (FallbackCatalog.cpp/.h, FallbackPlainText.h).

No exceptions (CF-D spec ADDENDUM 1, Lead 2): every caller-less id is either wired at its real downgrade site or
removed from the catalog. At 953515e85 the census fails with 10 ids: grain_sep.repeat_gate_off (item 4) and composed
vectors, custom hooks, diagnostic override, output range, output request, refresh rate, skeleton_admission, subtitle
detection, td motion (the job B round 2 LOW sweep).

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
        self.assertEqual(self.dead, [], "catalog ids nothing in production can engage (dead Fallbacks engaged rows): %s" % self.dead)

    def test_the_census_has_no_exception_list(self):
        # ADDENDUM 1: no pre-existing / allow list may come back (a listed id would make the alarm quiet, rule 13).
        names = [n for n in globals() if re.search(r"PRE_?EXISTING|ALLOW|BASELINE|EXEMPT|KNOWN", n)]
        self.assertEqual(names, [])

    def test_no_renamed_exception_list_or_filter_can_excuse_any_catalog_id(self):
        # R9-F4-census: guard by value (module globals + CatalogCallerCensus class attributes + compiled regexes),
        # AST (both setUpClass and test_every_catalog_id_has_a_production_caller), and behaviour, so an allow-list
        # under another name (e.g. SKIP_IDS, class attribute, regex) or an inline filter/mutation cannot excuse any id.
        import ast
        import inspect
        import textwrap

        real_ids = all_ids(L.read(os.path.join(ROOT, CATALOG_CPP)))
        real_id_set = set(real_ids)
        self.assertGreater(len(real_ids), 0)

        def collect_strings_and_patterns(obj, seen):
            oid = id(obj)
            if oid in seen:
                return set(), set()
            seen.add(oid)
            if isinstance(obj, str):
                return {obj}, set()
            if isinstance(obj, re.Pattern):
                pat = obj.pattern if isinstance(obj.pattern, str) else obj.pattern.decode("utf-8", "replace")
                return set(), {pat}
            if isinstance(obj, dict):
                strs, pats = set(), set()
                for k, v in obj.items():
                    ks, kp = collect_strings_and_patterns(k, seen)
                    vs, vp = collect_strings_and_patterns(v, seen)
                    strs |= ks | vs
                    pats |= kp | vp
                return strs, pats
            if isinstance(obj, (list, tuple, set, frozenset)):
                strs, pats = set(), set()
                for item in obj:
                    s, p = collect_strings_and_patterns(item, seen)
                    strs |= s
                    pats |= p
                return strs, pats
            return set(), set()

        def namespace_holding_catalog_ids(ns, skip_names=()):
            hits = []
            for name, val in ns.items():
                if name in skip_names or name.startswith("__"):
                    continue
                if isinstance(val, (list, tuple, set, frozenset, dict, str, re.Pattern)):
                    strs, pats = collect_strings_and_patterns(val, set())
                    norm_pats = [re.sub(r"\\([ .\-_])", r"\1", p) for p in pats]
                    overlap = (strs & real_id_set) | {
                        cid for cid in real_ids if any(cid in p for p in pats) or any(cid in np for np in norm_pats)
                    }
                    if overlap:
                        hits.append((name, sorted(overlap)))
            return hits

        # 1. Value check on BOTH module globals and CatalogCallerCensus class attributes (including compiled regexes).
        self.assertEqual(namespace_holding_catalog_ids(globals(), skip_names=("WIRED_SITES",)), [])
        self.assertEqual(namespace_holding_catalog_ids(vars(CatalogCallerCensus), skip_names=("dead",)), [])
        # Negative controls: renamed global, class attribute, or compiled regex containing a catalog id is caught.
        sample_id = real_ids[0]
        self.assertEqual(namespace_holding_catalog_ids({"SKIP_IDS": {sample_id}}), [("SKIP_IDS", [sample_id])])
        self.assertEqual(namespace_holding_catalog_ids({"MY_LIST": [sample_id]}), [("MY_LIST", [sample_id])])
        self.assertEqual(
            namespace_holding_catalog_ids({"EXCUSED_RX": re.compile(re.escape(sample_id))}),
            [("EXCUSED_RX", [sample_id])],
        )

        class FakeCensusWithAttr:
            HIDDEN = (sample_id,)

        self.assertEqual(namespace_holding_catalog_ids(vars(FakeCensusWithAttr)), [("HIDDEN", [sample_id])])

        # 2. AST check on BOTH setUpClass and test_every_catalog_id_has_a_production_caller:
        #    - setUpClass must have only one statement: `cls.dead = callerless(ROOT)` (no filter or mutation).
        #    - test_every_catalog_id_has_a_production_caller must have only one statement:
        #      `self.assertEqual(self.dead, [], ...)` (no prior rebind/mutation/filtering of self.dead).
        def body_statements(src):
            tree = ast.parse(textwrap.dedent(src))
            fn = tree.body[0]
            stmts = list(fn.body)
            if (stmts and isinstance(stmts[0], ast.Expr) and isinstance(stmts[0].value, ast.Constant)
                    and isinstance(stmts[0].value.value, str)):
                stmts = stmts[1:]
            return stmts

        def setup_assigns_callerless_directly(src):
            stmts = body_statements(src)
            if len(stmts) != 1 or not isinstance(stmts[0], ast.Assign) or len(stmts[0].targets) != 1:
                return False
            tgt, val = stmts[0].targets[0], stmts[0].value
            return (
                isinstance(tgt, ast.Attribute) and isinstance(tgt.value, ast.Name)
                and tgt.value.id == "cls" and tgt.attr == "dead"
                and isinstance(val, ast.Call) and isinstance(val.func, ast.Name) and val.func.id == "callerless"
                and len(val.args) == 1 and not val.keywords
                and isinstance(val.args[0], ast.Name) and val.args[0].id == "ROOT"
            )

        def asserts_dead_empty_directly(src):
            stmts = body_statements(src)
            if len(stmts) != 1 or not isinstance(stmts[0], ast.Expr):
                return False
            call = stmts[0].value
            if not (isinstance(call, ast.Call) and isinstance(call.func, ast.Attribute)
                    and isinstance(call.func.value, ast.Name) and call.func.value.id == "self"
                    and call.func.attr == "assertEqual" and len(call.args) >= 2):
                return False
            lhs, rhs = call.args[0], call.args[1]
            return (
                isinstance(lhs, ast.Attribute) and isinstance(lhs.value, ast.Name)
                and lhs.value.id == "self" and lhs.attr == "dead"
                and isinstance(rhs, ast.List) and len(rhs.elts) == 0
            )

        setup_src = inspect.getsource(CatalogCallerCensus.setUpClass)
        self.assertTrue(setup_assigns_callerless_directly(setup_src),
                        "setUpClass must assign cls.dead = callerless(ROOT) directly without filtering")
        self.assertFalse(setup_assigns_callerless_directly(
            "def setUpClass(cls):\n    cls.dead = [x for x in callerless(ROOT) if x not in SKIP_IDS]\n"))
        self.assertFalse(setup_assigns_callerless_directly(
            "def setUpClass(cls):\n    cls.dead = callerless(ROOT)\n    cls.dead.clear()\n"))

        method_src = inspect.getsource(CatalogCallerCensus.test_every_catalog_id_has_a_production_caller)
        self.assertTrue(asserts_dead_empty_directly(method_src),
                        "test_every_catalog_id_has_a_production_caller must only assertEqual(self.dead, []) directly")
        # Negative controls: filtering, mutating, or rebinding self.dead before assertEqual fails the AST check.
        self.assertFalse(asserts_dead_empty_directly(
            "def f(self):\n    self.assertEqual([x for x in self.dead if x not in SKIP_IDS], [])\n"))
        self.assertFalse(asserts_dead_empty_directly(
            "def f(self):\n    self.assertEqual(set(self.dead) - SKIP_IDS, set())\n"))
        self.assertFalse(asserts_dead_empty_directly(
            "def f(self):\n    self.dead.clear()\n    self.assertEqual(self.dead, [])\n"))
        self.assertFalse(asserts_dead_empty_directly(
            "def f(self):\n    self.dead = []\n    self.assertEqual(self.dead, [])\n"))

        # 3. Behavioural check: with every real catalog file copied into an otherwise empty tree, callerless() must
        #    return ALL real catalog ids (proving callerless() itself holds no hidden exclusion list).
        with tempfile.TemporaryDirectory() as tmp:
            for rel in CATALOG_FILES:
                dst = os.path.join(tmp, *rel.split("/"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(os.path.join(ROOT, *rel.split("/")), dst)
            self.assertEqual(callerless(tmp), sorted(real_ids))


def function_body(text, head):
    """The comment-stripped {...} body of the first function whose header matches the regex head, or None."""
    stripped = L.strip_comments(text)
    m = re.search(head + r"[^;{]*\{", stripped)
    if not m:
        return None
    depth, i = 0, m.end() - 1
    for j in range(i, len(stripped)):
        if stripped[j] == "{":
            depth += 1
        elif stripped[j] == "}":
            depth -= 1
            if depth == 0:
                return stripped[i + 1:j]
    return None


# ADDENDUM 1 wired rows: (id, file, function header regex, call regex the body must hold). The call names the decision
# AND its real input, so a row engaged from a constant (or from another function) does not pass.
WIRED_SITES = (
    ("custom hooks", "src/VP-V/host/LvrHostSubsystemBridges.cpp", r"void\s+VpvHostAccess::ImplState::PublishCustomShaderStatus\s*\(\s*\)",
     r"SyncFallback\s*\(\s*FallbackCatalog::CustomHooksNotLoaded\s*\(\s*customHooks\s*\.\s*LoadFailures\s*\(\s*\)\s*\)\s*\)"),
    ("diagnostic override", "src/VP-V/modules/control/diagnostics/DiagnosticOverridesModule.h", r"void\s+OnStatus\s*\(",
     r"FallbackCatalog::DiagnosticOverrides\s*\(\s*provider_\s*\(\s*\)\s*\)"),
)


def site_holds(text, head, call):
    body = function_body(text, head)
    return body is not None and re.search(call, body) is not None


class WiredCatalogSites(unittest.TestCase):
    """The two rows ADDENDUM 1 wires are engaged at their real downgrade site from the real input (RED on 953515e85: neither
    function calls the catalog there). Engage/release behaviour: CustomHookChainTests
    LoadFailuresEngageTheCustomHooksRowAndAFullLoadReleasesIt, DiagnosticOverridesModuleTests
    FallbacksRowIsTheCatalogDecisionAndReleasesWithoutOverrides."""

    def test_each_wired_row_is_decided_at_its_site_from_the_real_input(self):
        for rid, rel, head, call in WIRED_SITES:
            text = L.read(os.path.join(ROOT, rel))
            self.assertIsNotNone(function_body(text, head), "%s: site function not found in %s" % (rid, rel))
            self.assertTrue(site_holds(text, head, call), "%s: %s does not decide the row from its real input" % (rid, rel))

    def test_negative_controls_on_synthetic_sites(self):
        head, call = WIRED_SITES[0][2], WIRED_SITES[0][3]
        good = ("void VpvHostAccess::ImplState::PublishCustomShaderStatus()\n{\n\tPublish(h);\n"
                "\tSyncFallback(FallbackCatalog::CustomHooksNotLoaded(customHooks.LoadFailures()));\n}\n")
        self.assertTrue(site_holds(good, head, call))
        commented = good.replace("\tSyncFallback", "\t// SyncFallback")
        self.assertFalse(site_holds(commented, head, call), "a commented-out call does not count")
        constant = good.replace("customHooks.LoadFailures()", "std::vector<std::string>{}")
        self.assertFalse(site_holds(constant, head, call), "a row decided from a constant does not count")
        elsewhere = ("void VpvHostAccess::ImplState::PublishCustomShaderStatus()\n{\n\tPublish(h);\n}\n"
                     "void Other()\n{\n\tSyncFallback(FallbackCatalog::CustomHooksNotLoaded(customHooks.LoadFailures()));\n}\n")
        self.assertFalse(site_holds(elsewhere, head, call), "a call in another function does not count")


OUTPUT_SITE = ("src/VP-V/segments/CoreSegments.inl", r"VpvS3FrameGuard\s+VpvHostAccess::CollectFrameHooks\s*\(")
INPUTS = ("h.swapchainBlit", "h.suppressLimitedNegotiation", "h.actualOutput.safeToRender",
          "h.actualOutput.requestedEncodingActive", "h.actualOutput.reason.empty()")


def decision_law(body, function):
    """A Python predicate for the first argument of SyncFallback(FallbackCatalog::<function>(arg, ...)) in body, built from
    the production expression itself: the argument (or the const bool locals it names) is translated && / || / ! -> and
    / or / not over the host inputs in INPUTS. None when the call or a definition is missing or uses anything else."""
    m = re.search(r"SyncFallback\s*\(\s*FallbackCatalog::%s\s*\(\s*([^,]+?)\s*," % function, body)
    if not m:
        return None
    defs = dict(re.findall(r"const\s+bool\s+(\w+)\s*=\s*([^;]+);", body))

    def expand(expr, depth=0):
        if depth > 4 or "!=" in expr or "==" in expr:
            return None
        out = expr
        for name in sorted(INPUTS, key=len, reverse=True):
            out = out.replace(name, " V[%r] " % name)
        for local, sub in defs.items():
            if re.search(r"\b%s\b" % local, out):
                inner = expand(sub, depth + 1)
                if inner is None:
                    return None
                out = re.sub(r"\b%s\b" % local, lambda _m: "(" + inner + ")", out)
        out = out.replace("&&", " and ").replace("||", " or ").replace("!", " not ")
        rest = re.sub(r"V\[[^\]]*\]|\band\b|\bor\b|\bnot\b|[()\s]", "", out)
        return out if rest == "" else None

    expr = expand(m.group(1))
    if expr is None:
        return None
    return lambda V: bool(eval(expr, {"__builtins__": {}}, {"V": V}))


def truth_table():
    for bits in range(1 << len(INPUTS)):
        yield {name: bool(bits >> i & 1) for i, name in enumerate(INPUTS)}


def composed(V):
    return V["h.swapchainBlit"] and V["h.suppressLimitedNegotiation"]


def rejected(V):
    return (not composed(V) and V["h.actualOutput.safeToRender"] and not V["h.actualOutput.requestedEncodingActive"]
            and not V["h.actualOutput.reason.empty()"])


class OutputRowsEngageOnTheRealCondition(unittest.TestCase):
    """ADDENDUM 1 (blue 27c4da4c0): "output range" and "output request" are decided in CollectFrameHooks from VP-V's view of
    Bill's negotiated output. The production expressions are evaluated over every combination of the 5 host inputs.
    RED on 953515e85: CollectFrameHooks syncs neither row."""

    @classmethod
    def setUpClass(cls):
        text = L.read(os.path.join(ROOT, OUTPUT_SITE[0]))
        cls.body = function_body(text, OUTPUT_SITE[1]) or ""

    def law(self, function):
        f = decision_law(self.body, function)
        self.assertIsNotNone(f, "%s: no SyncFallback(FallbackCatalog::%s(<bool law over the host inputs>, ...)) in "
                             "CollectFrameHooks" % (function, function))
        return f

    def test_output_range_engages_exactly_on_the_composed_limited_fallback(self):
        f = self.law("OutputRangeComposed")
        for V in truth_table():
            self.assertEqual(f(V), composed(V), V)
        # Negative controls: a flip swapchain, or a blit swapchain with Limited negotiated, releases the row.
        base = {n: False for n in INPUTS}
        self.assertFalse(f(dict(base, **{"h.suppressLimitedNegotiation": True})))
        self.assertFalse(f(dict(base, **{"h.swapchainBlit": True})))
        self.assertTrue(f(dict(base, **{"h.swapchainBlit": True, "h.suppressLimitedNegotiation": True})))

    def test_output_request_engages_only_on_an_unhonoured_safe_request_with_a_reason(self):
        f = self.law("OutputRequestRejected")
        for V in truth_table():
            self.assertEqual(f(V), rejected(V), V)
        hit = {"h.swapchainBlit": False, "h.suppressLimitedNegotiation": False, "h.actualOutput.safeToRender": True,
               "h.actualOutput.requestedEncodingActive": False, "h.actualOutput.reason.empty()": False}
        self.assertTrue(f(hit))
        # Negative controls: honoured request, no reason, unsafe render, or the composed fallback (shown by output range).
        self.assertFalse(f(dict(hit, **{"h.actualOutput.requestedEncodingActive": True})))
        self.assertFalse(f(dict(hit, **{"h.actualOutput.reason.empty()": True})))
        self.assertFalse(f(dict(hit, **{"h.actualOutput.safeToRender": False})))
        self.assertFalse(f(dict(hit, **{"h.swapchainBlit": True, "h.suppressLimitedNegotiation": True})))

    def test_the_two_rows_never_engage_together(self):
        r, q = self.law("OutputRangeComposed"), self.law("OutputRequestRejected")
        self.assertFalse(any(r(V) and q(V) for V in truth_table()))

    def test_law_reader_negative_controls(self):
        good = ("const bool composedLimited = h.swapchainBlit && h.suppressLimitedNegotiation;\n"
                "SyncFallback(FallbackCatalog::OutputRangeComposed(composedLimited, h.actualOutput.reason));\n")
        f = decision_law(good, "OutputRangeComposed")
        self.assertTrue(all(f(V) == composed(V) for V in truth_table()))
        wrong = good.replace("&&", "||")
        g = decision_law(wrong, "OutputRangeComposed")
        self.assertFalse(all(g(V) == composed(V) for V in truth_table()), "a wrong law is caught")
        self.assertIsNone(decision_law(good.replace("h.swapchainBlit", "h.otherFlag"), "OutputRangeComposed"),
                          "an input outside INPUTS is refused")
        self.assertIsNone(decision_law(good.replace("composedLimited,", "true,"), "OutputRangeComposed"),
                          "a constant is refused")
        commented = L.strip_comments("// " + good.replace("\n", "\n// "))
        self.assertIsNone(decision_law(commented, "OutputRangeComposed"), "a commented-out site is refused")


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
