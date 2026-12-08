# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""P3-GATES (D:/codex/vp-handover/p3-audit/p3-gates-spec.md, red contract): four Bill hook sites in
LibplaceboVideoRenderer.cpp call VP-V callees that check_hook_gating cannot verify as Original-gated:

  ApplyRenderParameters   - the HostImpl& thunk (LvrHostThunk.inl) runs CaptureBillDeband BEFORE its Original return,
                            and CaptureBillDeband (LvrHostAccess.inl) is marked // VPV-GATED but has no gate at all;
  AnalyzeScene            - the void* overload's Original branch is a block (FindImpl + ClearSceneSeamDemand) before return;
  FinishUploadedImageRepr - the void* overload calls FindImpl before its Original return;
  OnShaderSelection       - no // VPV-GATED definition at all (the LVR call site classifies "unguarded").

CONTRACT: every // VPV-GATED definition of those names (and of CaptureBillDeband) is verified by the repository's own
verifier (check_hook_gating.gated_markers -> gated_guard_first), and the four LVR call sites classify "gated" with
check_hook_gating.check_file (the same per-file classifier the whole-tree gate runs). Behaviour must not be lost on the
way: the Original return of the ApplyRenderParameters thunk still restores Bill's locked chroma and on VP-V the thunk
still captures Bill's deband before applying; the Original returns of AnalyzeScene / FinishUploadedImageRepr still
reach today's cleanup (ClearSceneSeamDemand / vpUploadedRepr reset) through the returned helper.

These bodies compile only into the renderer DLL and no existing test export reaches CaptureBillDeband or
ApplyRenderParameters (the only host seams are the AnalyzeScene scene-test hosts), so the check is static.
RED on f43425923: the five callee names carry unverified (or no) markers and the four sites are not "gated".
Ruling 12:40 (spec appendix): RefreshDebandYield must return on `originalPathway && !debandYieldedToVp` before
DebandYield::Apply, so the gated capture's possibly stale snapshot never overwrites Bill's deband on Original.
Run: python -I tools/test_p3_gates_gating.py   (about 3 s; no whole-tree run)
"""
import importlib.util
import os
import re
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
spec = importlib.util.spec_from_file_location("check_hook_gating", os.path.join(HERE, "check_hook_gating.py"))
chg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chg)

ACCESS = "src/VP-V/host/LvrHostRenderEntrance.cpp"
SETTINGS = "src/VP-V/host/LvrHostSettingsAndPathway.cpp"
THUNK = "src/VP-V/host/LvrHostThunk.inl"
SCENE_H = "src/VP-V/host/VpvAnalyzeScene.h"
LVR = "src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"
HOST_DIR = "src/VP-V/host"

# The // VPV-GATED definitions each callee must have (file -> count) once the gates are in place.
EXPECTED_DEFS = {
    "ApplyRenderParameters": {ACCESS: 1, THUNK: 1},
    "CaptureBillDeband": {ACCESS: 1},
    "AnalyzeScene": {ACCESS: 1, SCENE_H: 1},
    "FinishUploadedImageRepr": {ACCESS: 1, THUNK: 1},
    "OnShaderSelection": {SETTINGS: 1, THUNK: 1},
}
# A plain call classifies "gated"; the AnalyzeScene site is an `if (!VpvHostAccess::AnalyzeScene(...))` header, which the
# verifier reports as "gated-enclosing" (its own header calls a verified gated callee). Both are passes, never hits.
GATED_CLASSES = ("gated", "gated-enclosing")
LVR_SITES = ("ApplyRenderParameters", "AnalyzeScene", "FinishUploadedImageRepr", "OnShaderSelection")

_CACHE = {}
DEF_NAME_RE = re.compile(r"([A-Za-z_][\w:]*)\s*\([^()]*(?:\([^()]*\)[^()]*)*\)\s*(?:const|noexcept|override|final|volatile|&|&&)?\s*$")


def _tree(root=ROOT):
    return chg.Tree(root)


def _gated(root=ROOT):
    key = ("gated", root)
    if key not in _CACHE:
        t = _tree(root)
        _CACHE[key] = chg.gated_markers(t, t.code_files())
    return _CACHE[key]


def _stripped(root, rel):
    with open(os.path.join(root, *rel.split("/")), encoding="utf-8", errors="replace") as fh:
        return chg.strip_code(fh.read())


def _function_at(root, rel, line):
    """The parsed function-definition node of `rel` that starts at `line` (a gated_markers entry), or None."""
    for node in chg._walk(chg.parse_statements(_stripped(root, rel))):
        if node.kind == "open" and node.start == line and chg.is_function_header(node.text):
            return node
    return None


def _source(root, rel, node):
    """Whitespace-normalised stripped source of a parsed node, braces included (the parser splits `X{}` initialisers)."""
    lines = _stripped(root, rel).splitlines()[node.start - 1:node.end]
    return re.sub(r"\s+", " ", " ".join(lines)).strip()


def _original_return(func, first=False):
    """(index, child) of the first top-level positive early return (the Original gate) of a function node.
    first: only when it is the gate the verifier accepts (nothing but the pathway-query declaration before it)."""
    for k, ch in enumerate(func.children):
        if chg._positive_early_return(ch):
            return k, ch
        if first and not chg.PATHWAY_QUERY_DECL_RE.match(ch.text.strip()):
            return None, None
    return None, None


def _returned_callee(root, rel, child):
    m = re.search(r"\breturn\s+(?:\(\s*void\s*\)\s*)?([A-Za-z_][\w:]*)\s*\(", _source(root, rel, child))
    return m.group(1).split("::")[-1] if m else None


def _definitions(root, name, top=HOST_DIR):
    """Every function definition named `name` under `top`: [(rel, node)]."""
    out = []
    base = os.path.join(root, *top.split("/"))
    for dirpath, _, files in os.walk(base):
        for f in files:
            if not f.lower().endswith((".h", ".inl", ".cpp", ".hpp")):
                continue
            rel = os.path.relpath(os.path.join(dirpath, f), root).replace(os.sep, "/")
            for node in chg._walk(chg.parse_statements(_stripped(root, rel))):
                if node.kind != "open" or not chg.is_function_header(node.text):
                    continue
                m = DEF_NAME_RE.search(node.text)   # the name pattern gated_markers uses for a definition header
                if m and m.group(1).split("::")[-1] == name:
                    out.append((rel, node))
    return out


def original_return_reaches(root, rel, line, needles):
    """Why the Original return of the marked definition at rel:line does NOT reach every needle, or None when it does:
    the gate's return expression calls a helper whose definition (under src/VP-V/host) contains all `needles`."""
    func = _function_at(root, rel, line)
    if func is None:
        return "no function definition at %s:%d" % (rel, line)
    _, gate = _original_return(func, first=True)
    if gate is None:
        return "%s:%d does not open with the Original early return" % (rel, line)
    helper = _returned_callee(root, rel, gate)
    if helper is None:
        return "%s:%d: the Original return carries no helper call (%r)" % (rel, line, _source(root, rel, gate))
    defs = _definitions(root, helper)
    if not defs:
        return "helper %s (returned on Original at %s:%d) has no definition under %s" % (helper, rel, line, HOST_DIR)
    for drel, node in defs:
        body = _source(root, drel, node).replace(" ", "")
        if all(n.replace(" ", "") in body for n in needles):
            return None
    return "helper %s does not contain %r (definitions: %s)" % (
        helper, needles, ", ".join("%s:%d" % (d, n.start) for d, n in defs))


def refresh_guard_problem(root, rel=ACCESS):
    """Why ImplState::RefreshDebandYield (in `rel`) does NOT return on `originalPathway && !debandYieldedToVp` at its top
    level before DebandYield::Apply, or None when it does (P3-GATES ruling 12:40, change 1': on Original VP-V touches
    Bill's deband only to undo its own yield, so a snapshot left stale by the gated capture is never written to Bill)."""
    defs = [(r, n) for r, n in _definitions(root, "RefreshDebandYield", os.path.dirname(rel).replace(os.sep, "/"))
            if r == rel]
    if len(defs) != 1:
        return "expected one RefreshDebandYield definition in %s, found %d" % (rel, len(defs))
    func = defs[0][1]
    for ch in func.children:
        text = _source(root, rel, ch)
        if re.search(r"\bDebandYield::Apply\s*\(|(?<![\w:])Apply\s*\(", text):
            return "RefreshDebandYield reaches DebandYield::Apply before any Original-without-yield return"
        c = chg._cond_of(ch.text)
        if not c:
            continue
        terms = sorted(re.sub(r"\s+", "", chg._unparen(t)) for t in chg._top_split(c[0], "&&"))
        body = " ".join(x.text for x in ch.children) if ch.kind == "open" else c[1]
        if terms == ["!debandYieldedToVp", "originalPathway"] and re.match(r"^\s*(?:\{\s*)?return\s*;", body):
            return None
    return "RefreshDebandYield has no top-level `if (originalPathway && !debandYieldedToVp) return;`"


def _site_rows(root, rel, gated):
    t = _tree(root)
    res = chg.check_file(t, rel, chg.vp_slots_from(t), gated, {}, None, True, None)
    return res["statements"]


class P3GatesCalleesVerifiedTest(unittest.TestCase):
    """Each // VPV-GATED definition of the five names opens with the Original gate (verified)."""

    def _check(self, name):
        defs = _gated().get(name, [])
        per_file = {}
        for rel, _, _ in defs:
            per_file[rel] = per_file.get(rel, 0) + 1
        for rel, count in EXPECTED_DEFS[name].items():
            self.assertEqual(per_file.get(rel, 0), count,
                             "%s: expected %d // VPV-GATED definition(s) in %s, found %r" % (name, count, rel, defs))
        bad = ["%s:%d" % (rel, line) for rel, line, ok in defs if not ok]
        self.assertEqual(bad, [], "%s: unverified // VPV-GATED definition(s) (an effect or block before the Original "
                                  "return): %s" % (name, bad))

    def test_apply_render_parameters_verified(self):
        self._check("ApplyRenderParameters")

    def test_capture_bill_deband_verified(self):
        self._check("CaptureBillDeband")

    def test_analyze_scene_verified(self):
        self._check("AnalyzeScene")

    def test_finish_uploaded_image_repr_verified(self):
        self._check("FinishUploadedImageRepr")

    def test_on_shader_selection_verified(self):
        self._check("OnShaderSelection")

    def test_no_unverified_marker_anywhere(self):
        # The whole-tree invariant the gate enforces (0 unverified); at f43425923 exactly the four callees break it.
        bad = ["%s %s:%d" % (n, rel, line) for n, defs in _gated().items() for rel, line, ok in defs if not ok]
        self.assertEqual(bad, [])


class P3GatesLvrSitesTest(unittest.TestCase):
    """The four Bill call sites classify gated ("gated" / "gated-enclosing") under the per-file classifier the gate runs."""

    def test_four_lvr_sites_classify_gated(self):
        rows = _site_rows(ROOT, LVR, _gated())
        bad = []
        for name in LVR_SITES:
            hits = [r for r in rows if ("VpvHostAccess::%s(" % name) in r["text"]]
            if len(hits) != 1:
                bad.append("%s: expected one VPV-HOOK statement calling it in %s, found %d" % (name, LVR, len(hits)))
            elif hits[0]["class"] not in GATED_CLASSES:
                bad.append("%s (LVR:%d): %s %s" % (name, hits[0]["line"], hits[0]["class"], hits[0].get("why") or ""))
        self.assertEqual(bad, [])


class P3GatesBehaviourKeptTest(unittest.TestCase):
    """Gating must not drop today's actions: same Original action, same VP-V order, same Original cleanup."""

    def _marked(self, name, rel):
        defs = [d for d in _gated().get(name, []) if d[0] == rel]
        self.assertEqual(len(defs), 1, "%s: expected one // VPV-GATED definition in %s, found %r" % (name, rel, defs))
        return defs[0][1]

    def test_apply_render_parameters_thunk_order(self):
        line = self._marked("ApplyRenderParameters", THUNK)
        func = _function_at(ROOT, THUNK, line)
        self.assertIsNotNone(func)
        k, gate = _original_return(func)
        self.assertIsNotNone(gate, "ApplyRenderParameters thunk: no top-level Original early return")
        before = " ".join(_source(ROOT, THUNK, c) for c in func.children[:k])
        self.assertNotIn("CaptureBillDeband(", before, "ApplyRenderParameters thunk: CaptureBillDeband runs before the "
                                                        "Original return (Original creates an ImplState and snapshots deband)")
        self.assertIn("RestoreLockedBillChroma(", _source(ROOT, THUNK, gate),
                      "ApplyRenderParameters thunk: the Original action is no longer RestoreLockedBillChroma")
        after = [_source(ROOT, THUNK, c) for c in func.children[k + 1:]]
        cap = [i for i, t in enumerate(after) if "CaptureBillDeband(" in t]
        app = [i for i, t in enumerate(after) if re.search(r"\bApplyRenderParameters\s*\(", t)]
        self.assertTrue(cap and app, "ApplyRenderParameters thunk: VP-V path must capture Bill's deband and then apply "
                                     "(capture %r, apply %r)" % (cap, app))
        self.assertLess(cap[0], app[0], "ApplyRenderParameters thunk: the VP-V capture must come before the apply")

    def test_analyze_scene_original_cleanup_kept(self):
        line = self._marked("AnalyzeScene", ACCESS)
        why = original_return_reaches(ROOT, ACCESS, line, ("FindImpl(", "ClearSceneSeamDemand("))
        self.assertIsNone(why, why)

    def test_finish_uploaded_original_reset_kept(self):
        line = self._marked("FinishUploadedImageRepr", ACCESS)
        why = original_return_reaches(ROOT, ACCESS, line, ("FindImpl(", "vpUploadedRepr="))
        self.assertIsNone(why, why)


class P3GatesDebandRulingTest(unittest.TestCase):
    """Ruling 12:40 (p3-gates-spec.md): RefreshDebandYield returns on Original without a VP-V yield, before Apply."""

    def test_refresh_deband_yield_returns_on_original_without_yield(self):
        why = refresh_guard_problem(ROOT)
        self.assertIsNone(why, why)


# ---------------------------------------------------------------- negative controls (synthetic fixtures)

def _write(root, rel, text):
    path = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)


FIX_HOST = "src/VP-V/host/Fixture.inl"
FIX_BILL = "src/Fixture/BillRenderer.cpp"
BILL_TEXT = ("void LibplaceboVideoRenderer::Impl::Draw()\n{\n"
             "\tint before = 1;\n"
             "\tVpvHostAccess::OnShaderSelection(*this, selector, selection); // VPV-HOOK\n"
             "\tint after = 2;\n}\n")


def _fixture_verdicts(body, name="CaptureBillDeband"):
    with tempfile.TemporaryDirectory() as td:
        _write(td, FIX_HOST, "// VPV-GATED\nvoid VpvHostAccess::%s(void* h, int x)\n{\n%s}\n" % (name, body))
        return [d[2] for d in chg.gated_markers(chg.Tree(td), [FIX_HOST]).get(name, [])]


class VerifierNegativeControlTest(unittest.TestCase):
    """The verifier the tree tests rely on can fail on each of the four base defects."""

    def test_effect_before_gate_is_unverified(self):
        # f43425923 CaptureBillDeband / thunk shape: ImplOf + snapshot ahead of (or without) the Original return
        body = ("\tImplState& s = VpvHostStore::ImplOf(h);\n"
                "\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                "\tif (originalPathway)\n\t\treturn;\n"
                "\ts.billDebandCaptured = true;\n")
        self.assertEqual(_fixture_verdicts(body), [False])

    def test_no_gate_is_unverified(self):
        body = ("\tImplState& s = VpvHostStore::ImplOf(h);\n"
                "\ts.billDebandCaptured = true;\n")
        self.assertEqual(_fixture_verdicts(body), [False])

    def test_lookup_before_gate_is_unverified(self):
        # f43425923 FinishUploadedImageRepr shape: FindImpl before the Original return
        body = ("\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                "\tImplState* s = VpvHostStore::FindImpl(h);\n"
                "\tif (originalPathway)\n\t{\n\t\tif (s)\n\t\t\ts->vpUploadedRepr = VpvUploadedRepr{};\n\t\treturn;\n\t}\n"
                "\ts->x = x;\n")
        self.assertEqual(_fixture_verdicts(body, "FinishUploadedImageRepr"), [False])

    def test_block_in_original_branch_is_unverified(self):
        # f43425923 AnalyzeScene shape: a block before the return inside the Original branch
        body = ("\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                "\tif (originalPathway)\n\t{\n"
                "\t\tif (ImplState* os = VpvHostStore::FindImpl(h))\n\t\t\tClearSceneSeamDemand(os->a, os);\n"
                "\t\treturn SceneDetectorResult();\n\t}\n"
                "\tImplState* s = VpvHostStore::FindImpl(h);\n")
        self.assertEqual(_fixture_verdicts(body, "AnalyzeScene"), [False])

    def test_house_form_with_helper_return_is_verified(self):
        body = ("\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                "\tif (originalPathway)\n\t\treturn ReleaseSceneSeamDemandOnOriginal(h);\n"
                "\tImplState* s = VpvHostStore::FindImpl(h);\n")
        self.assertEqual(_fixture_verdicts(body, "AnalyzeScene"), [True])

    def test_house_form_plain_return_is_verified(self):
        body = ("\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                "\tif (originalPathway)\n\t\treturn;\n"
                "\tImplState& s = VpvHostStore::ImplOf(h);\n"
                "\ts.billDebandCaptured = true;\n")
        self.assertEqual(_fixture_verdicts(body), [True])

    def _site_class(self, host_text):
        with tempfile.TemporaryDirectory() as td:
            _write(td, FIX_HOST, host_text)
            _write(td, FIX_BILL, BILL_TEXT)
            gated = chg.gated_markers(chg.Tree(td), [FIX_HOST])
            rows = [r for r in _site_rows(td, FIX_BILL, gated) if "OnShaderSelection(" in r["text"]]
            self.assertEqual(len(rows), 1, rows)
            return rows[0]["class"]

    GATED_DEF = ("// VPV-GATED\nvoid VpvHostAccess::OnShaderSelection(void* h, int s)\n{\n"
                 "\tconst bool originalPathway = OriginalPathwayOf(h);\n\tif (originalPathway)\n\t\treturn;\n"
                 "\tImplState* p = VpvHostStore::FindImpl(h);\n}\n")
    UNVERIFIED_DEF = ("// VPV-GATED\ntemplate<class HostImpl>\nvoid VpvHostAccess::OnShaderSelection(HostImpl& h, int s)\n{\n"
                      "\tImplState* p = VpvHostStore::FindImpl(&h);\n"
                      "\tif (OriginalPathwayOf(h)) return;\n}\n")

    def test_site_without_marker_is_unguarded(self):
        # f43425923 OnShaderSelection shape: gated thunk without // VPV-GATED is invisible to the verifier
        host = ("template<class HostImpl>\nvoid VpvHostAccess::OnShaderSelection(HostImpl& h, int s)\n{\n"
                "\tif (OriginalPathwayOf(h)) return;\n\tOnShaderSelection(static_cast<void*>(&h), s);\n}\n")
        self.assertEqual(self._site_class(host), "unguarded")

    def test_site_with_one_unverified_overload_is_unverified(self):
        self.assertEqual(self._site_class(self.GATED_DEF + "\n" + self.UNVERIFIED_DEF), "gated-marker-unverified")

    def test_site_with_verified_marker_is_gated(self):
        self.assertEqual(self._site_class(self.GATED_DEF), "gated")

    def _reach(self, helper_body):
        with tempfile.TemporaryDirectory() as td:
            _write(td, FIX_HOST,
                   "// VPV-GATED\nint VpvHostAccess::AnalyzeScene(void* h, int x)\n{\n"
                   "\tconst bool originalPathway = OriginalPathwayOf(h);\n"
                   "\tif (originalPathway)\n\t\treturn ReleaseSceneSeamDemandOnOriginal(h);\n"
                   "\treturn x;\n}\n\n"
                   "int VpvHostAccess::ReleaseSceneSeamDemandOnOriginal(void* h)\n{\n" + helper_body + "}\n")
            line = chg.gated_markers(chg.Tree(td), [FIX_HOST])["AnalyzeScene"][0][1]
            return original_return_reaches(td, FIX_HOST, line, ("FindImpl(", "ClearSceneSeamDemand("))

    def test_helper_without_cleanup_is_reported(self):
        self.assertIsNotNone(self._reach("\treturn 0;\n"))

    def test_helper_with_cleanup_is_accepted(self):
        self.assertIsNone(self._reach("\tif (ImplState* os = VpvHostStore::FindImpl(h))\n"
                                      "\t\tClearSceneSeamDemand(os->a, os);\n\treturn 0;\n"))


    def _refresh(self, body):
        with tempfile.TemporaryDirectory() as td:
            _write(td, ACCESS, "void VpvHostAccess::ImplState::RefreshDebandYield(bool originalPathway)\n{\n" + body + "}\n")
            return refresh_guard_problem(td)

    REFRESH_HEAD = "\tif (!billDebandCaptured)\n\t\treturn;\n"
    REFRESH_TAIL = ("\tconst bool yield = Vpv::DebandYield::Decide(billDeband, a, b, c, originalPathway);\n"
                    "\tVpv::DebandYield::Apply(yield, billDeband, renderParams, debandParams, debandYieldedToVp, o, p);\n")
    RULING_RETURN = "\tif (originalPathway && !debandYieldedToVp)\n\t\treturn;\n"

    def test_refresh_without_original_return_is_reported(self):
        # f43425923 shape: Apply restores Bill's deband from the snapshot on Original even without a prior yield
        self.assertIsNotNone(self._refresh(self.REFRESH_HEAD + self.REFRESH_TAIL))

    def test_refresh_return_after_apply_is_reported(self):
        self.assertIsNotNone(self._refresh(self.REFRESH_HEAD + self.REFRESH_TAIL + self.RULING_RETURN))

    def test_refresh_wrong_condition_is_reported(self):
        tail = "\t\treturn;\n" + self.REFRESH_TAIL
        self.assertIsNotNone(self._refresh(self.REFRESH_HEAD + "\tif (originalPathway || !debandYieldedToVp)\n" + tail))
        self.assertIsNotNone(self._refresh(self.REFRESH_HEAD + "\tif (originalPathway)\n" + tail))

    def test_refresh_nested_return_is_reported(self):
        nested = "\tif (log)\n\t{\n\t\tif (originalPathway && !debandYieldedToVp)\n\t\t\treturn;\n\t}\n"
        self.assertIsNotNone(self._refresh(self.REFRESH_HEAD + nested + self.REFRESH_TAIL))

    def test_refresh_with_ruling_return_is_accepted(self):
        self.assertIsNone(self._refresh(self.REFRESH_HEAD + self.RULING_RETURN + self.REFRESH_TAIL))
        braced = "\tif (!debandYieldedToVp && (originalPathway))\n\t{\n\t\treturn;\n\t}\n"
        self.assertIsNone(self._refresh(self.REFRESH_HEAD + braced + self.REFRESH_TAIL))

if __name__ == "__main__":
    unittest.main()
