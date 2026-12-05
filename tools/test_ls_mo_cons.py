# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""LS-MO-CONS red tests (tests only; the production change is the package's blue half).

Item 2 (MOB-9): the B3 processed-planes interpolation branch in DejudderExtrasPresent.cpp posts
FallbackCatalog::Released("product.interpolator") unconditionally, so the interpolator's private low band on processed
planes (FrameInterpolator::LastBandMemoFallback() == "processed plane (stage > 0)" in interpolation_grain preserve) is
never visible. The rule checked here: that branch posts the actual LastBandMemoFallback() reason (engaged when there
is one, released when there is none, as RunFrameInterpolationWithMemo does for raw planes) or a distinct catalog entry
for the private low band (engaged and released by the branch), either inline or through a Vpv::MotionHost helper; and it
posts no blanket release. The branch is inline in the present path (no unit-test seam), so the rule reads the source;
comments are stripped first, so a comment cannot satisfy it.

Item 3 (MOB-10): motion/estimation/MANIFEST.json lists the parked fast-object code (compiled only by the test project)
as live_files. The rule checked here: a fast-object source that no production project reaches (compiled by a production
.vcxproj / items.props, or #included from such a file, transitively) is not claimed as a live file, in the manifest or
in docs/design/components-master.json; it stays declared under another manifest key, and the manifest checker accepts
that key.
"""
import contextlib
import importlib.util
import io
import json
import os
import re
import sys
import types
import unittest

_dir = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_dir)
SRC = os.path.join(ROOT, "src")
EXTRAS_CPP = os.path.join(SRC, "VP-V", "modules", "motion", "consumers", "DejudderExtrasPresent.cpp")
HELPERS_CPP = os.path.join(SRC, "VP-V", "modules", "motion", "consumers", "MotionHostHelpers.cpp")
CATALOG_CPP = os.path.join(SRC, "VP-V", "core", "FallbackCatalog.cpp")
ESTIMATION_MANIFEST = os.path.join(SRC, "VP-V", "modules", "motion", "estimation", "MANIFEST.json")
MASTER = os.path.join(ROOT, "docs", "design", "components-master.json")
FAST_OBJECTS_REL = "src/VP-V/modules/motion/estimation/fast_objects/"
SOURCE_EXT = {".cpp", ".h", ".hpp", ".c", ".inl", ".glsl", ".hlsl"}
TEST_PROJECT = re.compile(r"Test", re.I)   # VideoProcessor-Test, -BetaTests, -BetaTestsHost, -ConfigTests


def _read(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return fh.read()


def _strip_comments(code):
    code = re.sub(r"/\*.*?\*/", "", code, flags=re.S)
    return re.sub(r"//[^\n]*", "", code)


def _brace_block_from(text, start):
    """The {...} block whose opening brace is the first one at or after `start` (None when unbalanced)."""
    i = text.find("{", start)
    if i < 0:
        return None
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    return None


# ---------------------------------------------------------------------------------------------------------------------
# Item 2 (MOB-9)
# ---------------------------------------------------------------------------------------------------------------------
ENGAGE = re.compile(r'FallbackCatalog::(?:ProductFallback|Engaged)\s*\(\s*"([\w.]+)"')
RELEASE = re.compile(r'FallbackCatalog::Released\s*\(\s*"([\w.]+)"')


def processed_branch(extras_code):
    """The `if (processedFrame) { ... }` block that runs the interpolator on the processed planes (comments stripped)."""
    code = _strip_comments(extras_code)
    run = re.search(r"frameInterpolator->Run\s*\(\s*processedA\b", code)
    if not run:
        return None
    opener = None
    for m in re.finditer(r"if\s*\(\s*processedFrame\s*\)", code[:run.start()]):
        opener = m
    if opener is None:
        return None
    block = _brace_block_from(code, opener.end())
    if block is None or "processedA" not in block:
        return None
    return block


def function_body(code, name):
    """The body of `bool <name>(...)` / `void <name>(...)` in `code` (comments stripped), or None."""
    code = _strip_comments(code)
    m = re.search(r"\b(?:bool|void)\s+" + re.escape(name) + r"\s*\(", code)
    if not m:
        return None
    return _brace_block_from(code, m.end())


def catalog_text(catalog_code, fallback_id):
    m = re.search(r'\{\s*"' + re.escape(fallback_id) + r'"\s*,\s*"([^"]*)"', catalog_code)
    return m.group(1) if m else ""


def posts_band_reason(block):
    """The block maps LastBandMemoFallback() to an engaged entry with the reason and to a release when there is none."""
    if block is None:
        return False
    engaged = set(ENGAGE.findall(block))
    released = set(RELEASE.findall(block))
    return "LastBandMemoFallback" in block and "product.interpolator" in engaged and "product.interpolator" in released


def posts_distinct_private_band_entry(block, catalog_code):
    """The block engages and releases its own catalog entry whose sentence names the private low band."""
    if block is None:
        return False
    for fid in set(ENGAGE.findall(block)) & set(RELEASE.findall(block)):
        if fid != "product.interpolator" and "private low band" in catalog_text(catalog_code, fid).lower():
            return True
    return False


def branch_is_visible(block, helpers_code, catalog_code):
    """Visible: the branch (or a Vpv::MotionHost helper it calls) engages an entry carrying the private band, and releases
    it when there is none. A release alone (the base's blanket Released("product.interpolator")) is not visible."""
    if block is None:
        return False
    if posts_band_reason(block) or posts_distinct_private_band_entry(block, catalog_code):
        return True
    # A shared helper (the raw-plane path's RunFrameInterpolationWithMemo pattern) called from the branch.
    for name in set(re.findall(r"MotionHost::(\w+)\s*\(", block)):
        body = function_body(helpers_code, name)
        if body and (posts_band_reason(body) or posts_distinct_private_band_entry(body, catalog_code)):
            return True
    return False


class ProcessedPlanesPrivateBandIsVisible(unittest.TestCase):
    def setUp(self):
        self.extras = _read(EXTRAS_CPP)
        self.helpers = _read(HELPERS_CPP)
        self.catalog = _read(CATALOG_CPP)

    def test_processed_branch_posts_the_band_reason_not_a_blanket_release(self):
        block = processed_branch(self.extras)
        self.assertIsNotNone(block, "the processed-planes interpolation branch (if (processedFrame) {...Run(processedA...}) not found")
        self.assertTrue(branch_is_visible(block, self.helpers, self.catalog),
                        "MOB-9: the processed-planes branch only releases product.interpolator, so the private low band on "
                        "processed planes is invisible; it must post LastBandMemoFallback()'s reason (engaged / released) "
                        "or its own 'private low band' entry")

    def test_negative_control_the_raw_plane_helper_satisfies_the_rule(self):
        # The established raw-plane mapping (RunFrameInterpolationWithMemo) is what the rule accepts (green on the base).
        body = function_body(self.helpers, "RunFrameInterpolationWithMemo")
        self.assertIsNotNone(body, "RunFrameInterpolationWithMemo not found in MotionHostHelpers.cpp")
        self.assertTrue(posts_band_reason(body), "the raw-plane helper maps LastBandMemoFallback() to engaged / released")

    def test_negative_control_the_rule_rejects_the_blanket_release(self):
        # Mutation control: the base's branch shape (Run on processed planes, then a blanket release) is rejected, also
        # when the reason is merely read; a comment naming the reason does not count.
        base_shape = ("{ interpOk = frameInterpolator->Run(processedA, processedB, motion, shift, fallback, warped, w, h);\n"
                      "  // LastBandMemoFallback() ProductFallback(\"product.interpolator\", why)\n"
                      "  calls.SyncFallback(FallbackCatalog::Released(\"product.interpolator\")); }")
        self.assertFalse(branch_is_visible(_strip_comments(base_shape), self.helpers, self.catalog))
        read_but_released = ("{ const std::string& why = frameInterpolator->LastBandMemoFallback();\n"
                             "  calls.SyncFallback(FallbackCatalog::Released(\"product.interpolator\")); }")
        self.assertFalse(branch_is_visible(read_but_released, self.helpers, self.catalog))
        mapped = ("{ const std::string& why = frameInterpolator->LastBandMemoFallback();\n"
                  "  calls.SyncFallback(why.empty() ? FallbackCatalog::Released(\"product.interpolator\")\n"
                  "      : FallbackCatalog::ProductFallback(\"product.interpolator\", why)); }")
        self.assertTrue(branch_is_visible(mapped, self.helpers, self.catalog), "the mapped form is accepted")
        if_else = ("{ const std::string& why = frameInterpolator->LastBandMemoFallback();\n"
                   "  if (why.empty()) calls.SyncFallback(FallbackCatalog::Released(\"product.interpolator\"));\n"
                   "  else calls.SyncFallback(FallbackCatalog::ProductFallback(\"product.interpolator\", why)); }")
        self.assertTrue(branch_is_visible(if_else, self.helpers, self.catalog), "the if / else form is accepted")


# ---------------------------------------------------------------------------------------------------------------------
# Item 3 (MOB-10)
# ---------------------------------------------------------------------------------------------------------------------
def _project_items(path, base_dir):
    out = []
    for m in re.finditer(r'<(ClCompile|ClInclude)\s+Include="([^"]+)"', _read(path)):
        inc = m.group(2).replace("$(MSBuildThisFileDirectory)", os.path.dirname(path) + os.sep)
        if "$(" in inc:
            continue
        p = inc if os.path.isabs(inc) else os.path.join(base_dir, inc)
        out.append((m.group(1), os.path.normcase(os.path.normpath(p))))
    return out


def production_compile_units(root=ROOT):
    """ClCompile items of every non-test project (src/*/*.vcxproj and src/VP-V/build/*.props, paths as MSBuild resolves them)."""
    src = os.path.join(root, "src")
    units = set()
    for d in sorted(os.listdir(src)):
        pd = os.path.join(src, d)
        if not os.path.isdir(pd):
            continue
        for f in sorted(os.listdir(pd)):
            if f.endswith(".vcxproj") and not TEST_PROJECT.search(f):
                units.update(p for k, p in _project_items(os.path.join(pd, f), pd) if k == "ClCompile")
    build = os.path.join(src, "VP-V", "build")
    for f in sorted(os.listdir(build)):
        if f.endswith(".props") and not TEST_PROJECT.search(f):
            # Relative items in these props are written from a project folder (src/<project>/..\VP-V\...).
            units.update(p for k, p in _project_items(os.path.join(build, f), os.path.join(src, "VideoProcessor-Lib"))
                         if k == "ClCompile")
    return units


def compile_units_of_test_projects(root=ROOT):
    build = os.path.join(root, "src", "VP-V", "build")
    units = set()
    for f in sorted(os.listdir(build)):
        if f.endswith(".props") and TEST_PROJECT.search(f):
            units.update(p for k, p in _project_items(os.path.join(build, f), os.path.join(root, "src", "VideoProcessor-Test"))
                         if k == "ClCompile")
    return units


_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def include_closure(units, root=ROOT):
    """Every existing file reached from `units` through #include (resolved against the includer's folder, src/,
    src/VideoProcessor-Lib and the repository root, as the projects' include paths do for VP-V headers)."""
    bases = [os.path.join(root, "src"), os.path.join(root, "src", "VideoProcessor-Lib"), root]
    seen = set()
    stack = [u for u in units if os.path.isfile(u)]
    while stack:
        path = stack.pop()
        if path in seen:
            continue
        seen.add(path)
        for inc in _INCLUDE.findall(_read(path)):
            for b in [os.path.dirname(path)] + bases:
                cand = os.path.normcase(os.path.normpath(os.path.join(b, inc)))
                if os.path.isfile(cand):
                    if cand not in seen:
                        stack.append(cand)
                    break
    return seen


def _abs(rel, root=ROOT):
    return os.path.normcase(os.path.normpath(os.path.join(root, rel)))


def _is_fast_object_source(rel):
    return (rel.startswith(FAST_OBJECTS_REL) and "/tests/" not in rel
            and os.path.splitext(rel)[1].lower() in SOURCE_EXT)


def _strings_outside(node, skip_key):
    """(key path, string) pairs for every string in the JSON tree, except under a key named `skip_key`; the path is the
    tuple of object keys leading to the string (list positions are not part of it)."""
    out = []

    def walk(value, path):
        if isinstance(value, dict):
            for k, v in value.items():
                if k != skip_key:
                    walk(v, path + (k,))
        elif isinstance(value, list):
            for v in value:
                walk(v, path)
        elif isinstance(value, str):
            out.append((path, value))
    walk(node, ())
    return out


def _set_path(obj, path, value):
    for k in path[:-1]:
        obj = obj.setdefault(k, {})
    obj[path[-1]] = value


class ParkedFastObjectCodeIsNotLive(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.manifest = json.loads(_read(ESTIMATION_MANIFEST))
        cls.reached = include_closure(production_compile_units())
        cls.on_disk = sorted(
            (FAST_OBJECTS_REL + f) for f in os.listdir(_abs(FAST_OBJECTS_REL))
            if os.path.isfile(os.path.join(_abs(FAST_OBJECTS_REL), f)) and _is_fast_object_source(FAST_OBJECTS_REL + f))

    def test_negative_control_the_reachability_rule_sees_production_and_test_only_code(self):
        # The matcher is production code: compiled by the renderer, its header reached by #include.
        matcher = "src/VP-V/modules/motion/estimation/matcher/"
        self.assertIn(_abs(matcher + "DejudderWarp.cpp"), self.reached)
        self.assertIn(_abs(matcher + "DejudderWarp.h"), self.reached)
        # The fast-object code exists and is compiled by the test project (test-only, not dead).
        self.assertGreaterEqual(len(self.on_disk), 10, "fixture: the parked fast-object sources are on disk")
        self.assertIn(_abs(FAST_OBJECTS_REL + "FastObjectTracker.cpp"), compile_units_of_test_projects())
        # Closure control: were the tracker compiled by production, its types header would be reached.
        alone = include_closure({_abs(FAST_OBJECTS_REL + "FastObjectTracker.cpp")})
        self.assertIn(_abs(FAST_OBJECTS_REL + "FastObjectTypes.h"), alone)

    def test_no_live_file_claim_for_test_only_fast_object_code(self):
        test_only = [rel for rel in self.on_disk if _abs(rel) not in self.reached]
        self.assertTrue(test_only, "fixture: some fast-object sources are reached by no production project")
        claimed = [rel for rel in self.manifest["live_files"] if rel in test_only]
        self.assertEqual(claimed, [], "MOB-10: motion.estimation live_files claims test-only fast-object code")
        master = json.loads(_read(MASTER))
        entry = [m for m in master["modules"] if m["slot"] == "motion.estimation"]
        self.assertEqual(len(entry), 1)
        self.assertEqual([rel for rel in entry[0]["live_files"] if rel in test_only], [],
                         "MOB-10: components-master.json still lists test-only fast-object code as live")

    def test_parked_fast_object_sources_stay_declared_under_another_key(self):
        declared = {}
        for key, value in _strings_outside(self.manifest, "live_files"):
            declared.setdefault(value, set()).add(key)
        missing = [rel for rel in self.on_disk if rel not in declared]
        self.assertEqual(missing, [], "MOB-10: the parked fast-object sources must stay declared under a parked key")

    def test_manifest_checker_accepts_the_parked_key(self):
        paths = set()
        for path, value in _strings_outside(self.manifest, "live_files"):
            if value in self.on_disk:
                paths.add(path)
        self.assertEqual(len(paths), 1, "MOB-10: one manifest key holds the parked fast-object sources (found %r)" % sorted(paths))
        parked_path = paths.pop()
        # The checker's own synthetic tree (tools/test_check_module_manifests.py), with the parked key added.
        spec = importlib.util.spec_from_file_location("ls_mo_cons_manifest_tests", os.path.join(_dir, "test_check_module_manifests.py"))
        harness = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(harness)
        tree = harness.Tree(self)
        parked_rel = "src/VP-V/modules/unit/alpha/parked/Parked.cpp"
        tree.file(parked_rel, "// parked\n")
        man = harness.manifest()
        self.assertNotIn(parked_path[0], ("slot", "order", "status", "live_files"), "the parked list is its own key")
        _set_path(man, parked_path, [parked_rel])
        tree.module("unit", "alpha", man)
        rc, out = tree.clean()
        self.assertEqual(rc, 0, out)
        self.assertNotIn("DRIFT", out)



# ---------------------------------------------------------------------------------------------------------------------
# Item 7 (FC #10, owner ruling R3): fast_object_storm_ceiling sits on VP-V's own Config page.
# ---------------------------------------------------------------------------------------------------------------------
def _placement_checker():
    if _dir not in sys.path:
        sys.path.insert(0, _dir)   # check_config_placement imports master_settings_common from tools/
    spec = importlib.util.spec_from_file_location("ls_mo_cons_placement", os.path.join(_dir, "check_config_placement.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class StormCeilingKeyOnTheVpvConfigPage(unittest.TestCase):
    """The ONE placement table (VpvOrganisation.h Organisation(), read by tools/check_config_placement.py) holds only
    VP-V's own Config cards, so a key it places is on VP-V's page and never on Bill's. The key must be placed on a
    Motion card (fast objects are motion.estimation; the checker itself flags a key on two cards), accepted by
    code, owned by exactly one motion.estimation README row, and raise no placement issue. Base: the key is on no card (red)."""

    def assert_on_vpv_motion_card(self, key, owner_slot):
        chk = _placement_checker()
        an, cards, placement, issues = chk.analyse(ROOT)
        self.assertIn(key, placement, "%s is on no VP-V Config card" % key)
        card = placement[key]
        self.assertEqual(card["unit"], "motion", "%s sits on a %s card" % (key, card["unit"]))
        self.assertTrue(card["text"].startswith("VP-V > "), card["text"])
        self.assertIn(key, set(an["code"]), "%s is not accepted by code" % key)
        rows = [r for r in an["rows"] if r["key"] == key]
        self.assertEqual([r["slot"] for r in rows], [owner_slot], "%s owner rows" % key)
        self.assertEqual([m for m in issues["error"] + issues["advisory"] if key in m], [])

    def test_storm_ceiling_key_is_on_a_vpv_motion_card(self):
        self.assert_on_vpv_motion_card("fast_object_storm_ceiling", "motion.estimation")

    def test_negative_control_an_existing_estimation_key_passes_the_same_check(self):
        self.assert_on_vpv_motion_card("optical_flow_fb_check", "motion.estimation")

if __name__ == "__main__":
    unittest.main()
