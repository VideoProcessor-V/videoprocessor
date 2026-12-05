#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for tools/producer_chain.py. Run: python -I tools/test_producer_chain.py"""
import contextlib
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)


def load():
    spec = importlib.util.spec_from_file_location("producer_chain", os.path.join(HERE, "producer_chain.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


PC = load()

PRODUCTS_H = """
constexpr const char* kTokenSix = "six_token";
constexpr uint8_t kGuideDefaultLag = 0;
inline void A() {
    ProductDecl a = Make(kPa, "pa", "alpha", Backend::Cpu, 1, Tier::T0, c, s);
    ProductDecl b = Make(kPb, kTokenSix, "beta", Backend::GpuCompute, 1, Tier::T0, c, s);
    AddInput(b, kPa, 0);
    AddInput(b, kPa, 1);
    ProductDecl c2 = Make(kPc, "pc", "gamma", Backend::Cpu, 0, Tier::T0, c, s);
    AddInput(c2, kPa, 0);
    AddInput(c2, kPb, kGuideDefaultLag);
    AddLead(c2, kPb, 2);
    AddInput(c2, kPc, 1);
    c2.variants = Variants::NonIdentical;
    c2.shortQueueSubstitute = kPb;
    ProductDecl d = Make(kPd, "pd", "delta", Backend::Cpu, 0, Tier::T0, c, s);
    AddInput(d, kPa, 0);
    ProductDecl d2 = Make(kPe, "pe", "eps", Backend::Cpu, 0, Tier::T0, c, s);
    AddInput(d2, kPd, 0);
}
"""
CATALOG_H = """
inline const std::vector<ProductRow>& ProductRows() {
    static const std::vector<ProductRow> rows = {
        { kPa, "u/a", kExpectedA, "A producer" },
        { kPb, "u/b", kExpectedB, "B producer" },
        { kPc, "u/c", kExpectedC, "C producer" },
        { kPd, "u/d", kExpectedD, "reserved (no producer)" },
        { kPe, "u/e", kExpectedE, "E" },
    };
    return rows;
}
inline const ProductRow* RowOf(ProductId id) { return nullptr; }
inline const std::vector<ProductFlag>& ProductFlags() {
    static const std::vector<ProductFlag> flags = {
        { kPc, kPb, FlagKind::ViewIsActual, "C9", "a view" },
    };
    return flags;
}
inline const std::vector<ConsumerFlag>& ConsumerFlags() { return {}; }
"""
MAP = {
    "lanes": {"kPb": "L-X"},
    "default_read": ["\\bInput\\(\\s*(VpSkeleton::)?{k}\\b", "\\bAcquire\\(\\s*(VpSkeleton::)?{k}\\b"],
    "products": {"kPb": {"files": ["m/b.cpp"]}, "kPc": {"files": ["m/c.cpp"]}, "kPa": {"files": ["m/a.cpp"]}},
    "edges": {},
    "no_producer_owners": {"kPd": "102b FIXTURE-D", "kPe": "L-X"},
    "bypass": [{"input": "kPa", "products": ["kPb"], "regex": "\\bPrivateCopy\\(", "kind": "recompute"}],
}


def make_tree(b_text, c_text, mp=None):
    root = tempfile.mkdtemp(prefix="pchain_")
    for rel, text in (("src/VP-V/core/Products.h", PRODUCTS_H), ("src/VP-V/core/ProductCatalog.h", CATALOG_H),
                      ("src/VP-V/modules/m/b.cpp", b_text), ("src/VP-V/modules/m/c.cpp", c_text),
                      ("src/VP-V/modules/m/a.cpp", "// nothing\n"),
                      ("tools/producer_chain_map.json", json.dumps(mp or MAP))):
        full = os.path.join(root, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", encoding="utf-8") as f:
            f.write(text)
    return root


EXCEPTIONS_REL = "tools/producer_chain_exceptions.json"
# P6-CHECKERS fixtures: kPb reads kPa through a private copy (one X edge); kPc reads all its inputs (R);
# kPd is reserved and kPe has no files (NP). B_READ with C_READ gives a table of only actual (R / NP) edges.
B_X = "c.Input(kPa); PrivateCopy(x);"
B_READ = "c.Input(kPa);"
C_READ = "void g(){ Acquire(kPa); Acquire(kPb); Acquire(kPc, seq); }"


def write_exceptions(root, entries):
    """The guarded allow-list (P6-CHECKERS spec item 1): {"exceptions": [{consumer, product, kind, reason, register}]}."""
    full = os.path.join(root, EXCEPTIONS_REL)
    with open(full, "w", encoding="utf-8") as f:
        json.dump({"exceptions": entries}, f, indent=1)


def exception_entry(consumer="kPb", product="kPa", kind="X", reason="fixture: private copy pending lane move",
                    register="102b FIXTURE-X"):
    return {"consumer": consumer, "product": product, "kind": kind, "reason": reason, "register": register}


def edge(doc, pid, inp):
    for t in doc["products"]:
        if t["id"] == pid:
            for e in t["edges"]:
                if e["input"] == inp:
                    return e
    raise KeyError(pid + "<-" + inp)


class FixtureTests(unittest.TestCase):
    def setUp(self):
        self.dirs = []

    def tearDown(self):
        for d in self.dirs:
            shutil.rmtree(d, ignore_errors=True)

    def doc(self, b, c, mp=None):
        r = make_tree(b, c, mp)
        self.dirs.append(r)
        return PC.build(r)

    def test_parse_declarations(self):
        d = self.doc("", "")
        self.assertEqual([t["id"] for t in d["products"]], ["kPa", "kPb", "kPc", "kPd", "kPe"])
        self.assertEqual(next(t for t in d["products"] if t["id"] == "kPb")["token"], "six_token")
        e = edge(d, "kPb", "kPa")
        self.assertEqual(sorted(e["lags"]), [0, 1])
        c = edge(d, "kPc", "kPb")
        self.assertEqual(c["leads"], [2])
        t = next(t for t in d["products"] if t["id"] == "kPc")
        self.assertEqual(t["variants"], "NonIdentical")
        self.assertEqual(t["shortQueueSubstitute"], "kPb")

    def test_read_is_R(self):
        d = self.doc("void f(C& c){ c.Input(VpSkeleton::kPa); }", "void g(){ Acquire(kPb); }")
        self.assertEqual(edge(d, "kPb", "kPa")["status"], "R")
        self.assertEqual(edge(d, "kPc", "kPb")["status"], "R")

    def test_bypass_wins_over_read_is_X(self):
        d = self.doc("c.Input(kPa); PrivateCopy(x);", "")
        e = edge(d, "kPb", "kPa")
        self.assertEqual(e["status"], "X")
        self.assertEqual(e["kind"], "recompute")
        self.assertEqual(e["evidence"][0][1], 1)

    def test_unread_is_N_and_comments_ignored(self):
        d = self.doc("// c.Input(kPa); PrivateCopy(x)\n/* Acquire(kPa) */\n", "")
        self.assertEqual(edge(d, "kPb", "kPa")["status"], "N")
        self.assertEqual(edge(d, "kPc", "kPa")["status"], "N")

    def test_reserved_and_fileless_is_NP(self):
        d = self.doc("", "")
        self.assertEqual(edge(d, "kPe", "kPd")["status"], "NP")   # kPe has no files
        self.assertEqual(edge(d, "kPd", "kPa")["status"], "NP")   # kPd is reserved

    def test_flag_note_joined(self):
        d = self.doc("", "")
        self.assertIn("ViewIsActual", edge(d, "kPc", "kPb")["note"])

    def test_counts_and_lane(self):
        d = self.doc("c.Input(kPa);", "")
        self.assertEqual(sum(d["counts"].values()),
                         sum(1 for t in d["products"] for e in t["edges"] if e["declared"]))
        self.assertEqual(next(t for t in d["products"] if t["id"] == "kPb")["lane"], "L-X")

    def test_owner_fill_registration_auto_discovered(self):
        root = make_tree("", "")
        self.dirs.append(root)
        full = os.path.join(root, "src/VP-V/modules/m/e.cpp")
        with open(full, "w", encoding="utf-8") as f:
            f.write("void Reg(){ memo.RegisterOwnerFill(kPe, form, unit, fill); Acquire(kPd, s); }\n")
        d = PC.build(root)
        t = next(t for t in d["products"] if t["id"] == "kPe")
        self.assertEqual(t["producer_files"], ["m/e.cpp"])
        self.assertEqual(edge(d, "kPe", "kPd")["status"], "R")

    def test_scheduler_order_and_temporal(self):
        d = self.doc("", "")
        s = d["scheduler"]
        self.assertTrue(s["acyclic"])
        pos = {k: i for i, k in enumerate(s["topological_order"])}
        for a, b in s["ordering_edges"]:
            self.assertLess(pos[a], pos[b])
        self.assertNotIn(["kPc", "kPc"], s["ordering_edges"])         # own previous frame is temporal
        kinds = {(x["from"], x["to"], x["kind"], x["n"]) for x in s["temporal_edges"]}
        self.assertIn(("kPb", "kPc", "lead", 2), kinds)
        self.assertIn(("kPa", "kPb", "lag", 1), kinds)
        self.assertIn(("kPc", "kPc", "lag", 1), kinds)

    def test_cycle_detected(self):
        table = [{"id": "x", "edges": [{"input": "y", "lags": [0], "leads": [], "declared": True}]},
                 {"id": "y", "edges": [{"input": "x", "lags": [0], "leads": [], "declared": True}]},
                 {"id": "z", "edges": []}]
        s = PC.schedule(table)
        self.assertFalse(s["acyclic"])
        self.assertEqual(s["cycle_members"], ["x", "y"])
        self.assertEqual(s["topological_order"], ["z"])

    def test_lag_breaks_cycle(self):
        table = [{"id": "x", "edges": [{"input": "y", "lags": [1], "leads": [], "declared": True}]},
                 {"id": "y", "edges": [{"input": "x", "lags": [0], "leads": [], "declared": True}]}]
        self.assertTrue(PC.schedule(table)["acyclic"])

    def test_check_flag_detects_stale(self):
        # P6-CHECKERS: an all-actual table (no X / N edge) so --check fails only for staleness here.
        root = make_tree(B_READ, C_READ)
        self.dirs.append(root)
        write_exceptions(root, [])
        os.makedirs(os.path.join(root, "docs/design"))
        self.assertEqual(PC.main(["--root", root, "--check"]), 1)
        self.assertEqual(PC.main(["--root", root, "--write"]), 0)
        self.assertEqual(PC.main(["--root", root, "--check"]), 0)
        with open(os.path.join(root, "docs/design/producer-chain.md"), "a", encoding="utf-8") as f:
            f.write("x")
        self.assertEqual(PC.main(["--root", root, "--check"]), 1)

    def test_unowned_no_producer_fails_check(self):
        mp = dict(MAP)
        mp["no_producer_owners"] = {"kPd": "102b FIXTURE-D"}
        root = make_tree(B_READ, C_READ, mp)
        self.dirs.append(root)
        write_exceptions(root, [])
        os.makedirs(os.path.join(root, "docs/design"))
        self.assertEqual(PC.main(["--root", root, "--write"]), 0)
        self.assertEqual(PC.main(["--root", root, "--check"]), 1)
        self.assertEqual(PC.build(root)["unowned_no_producer"], ["kPe"])

    def test_interim_edge_is_tagged(self):
        mp = dict(MAP)
        mp["edges"] = {"kPc<-kPa": {"interim": "tap plane"}}
        doc = self.doc("", "", mp)
        self.assertEqual(edge(doc, "kPc", "kPa")["interim"], "tap plane")
        self.assertIn("INTERIM (tap plane)", edge(doc, "kPc", "kPa")["note"])

    def test_edge_read_override_is_scoped_not_a_dodge(self):
        # jprod-a audit SHOULD 1: an edge override narrows the read shape; the same edge still reads R when the narrowed
        # shape is present (the override never hides a real read).
        mp = dict(MAP)
        mp["edges"] = {"kPc<-kPc": {"read": ["\\bAcquire\\(\\s*kPc\\s*,\\s*req\\.seq\\s*-\\s*1\\b"]}}
        self.assertEqual(edge(self.doc("", "void g(){ Acquire(kPc, seq); }"), "kPc", "kPc")["status"], "R")
        self.assertEqual(edge(self.doc("", "void g(){ Acquire(kPc, seq); }", mp), "kPc", "kPc")["status"], "N")
        self.assertEqual(edge(self.doc("", "void g(){ m.Acquire(kPc, req.seq - 1); }", mp), "kPc", "kPc")["status"], "R")


def load_run_compliance():
    spec = importlib.util.spec_from_file_location("run_compliance_for_pc", os.path.join(HERE, "run_compliance.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


class CheckExceptionsTests(unittest.TestCase):
    """P6-CHECKERS T-6: --check fails on every X / N edge that is not in tools/producer_chain_exceptions.json with a
    reason and a register reference; an invalid or stale entry is itself a failure; run_compliance shows WARN (never
    PASS) for the principles producer_chain backs while an allow-listed exception exists."""

    def setUp(self):
        self.dirs = []

    def tearDown(self):
        for d in self.dirs:
            shutil.rmtree(d, ignore_errors=True)

    def tree(self, b_text, c_text, entries):
        root = make_tree(b_text, c_text)
        self.dirs.append(root)
        write_exceptions(root, entries)
        os.makedirs(os.path.join(root, "docs/design"))
        with contextlib.redirect_stdout(io.StringIO()):
            PC.main(["--root", root, "--write"])   # fresh generated files: staleness is not what these tests probe
        return root

    def check(self, root):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = PC.main(["--root", root, "--check"])
        return rc, out.getvalue()

    def assert_names_edge(self, text, consumer, product):
        lines = [x for x in text.splitlines() if consumer in x and product in x]
        self.assertTrue(lines, "no output line names the edge %s <- %s:\n%s" % (consumer, product, text))

    def test_negative_control_only_actual_edges_passes(self):
        root = self.tree(B_READ, C_READ, [])
        self.assertTrue(all(e["status"] in ("R", "NP") for t in PC.build(root)["products"] for e in t["edges"]))
        rc, text = self.check(root)
        self.assertEqual(rc, 0, text)

    def test_unlisted_x_edge_fails_naming_it(self):
        root = self.tree(B_X, C_READ, [])
        self.assertEqual(edge(PC.build(root), "kPb", "kPa")["status"], "X")
        rc, text = self.check(root)
        self.assertNotEqual(rc, 0, text)
        self.assert_names_edge(text, "kPb", "kPa")

    def test_unlisted_n_edge_fails_naming_it(self):
        root = self.tree(B_READ, "void g(){ Acquire(kPa); Acquire(kPb); }", [])
        self.assertEqual(edge(PC.build(root), "kPc", "kPc")["status"], "N")
        rc, text = self.check(root)
        self.assertNotEqual(rc, 0, text)
        self.assert_names_edge(text, "kPc", "kPc")

    def test_listed_x_edge_with_reason_and_register_passes(self):
        root = self.tree(B_X, C_READ, [exception_entry()])
        rc, text = self.check(root)
        self.assertEqual(rc, 0, text)

    def test_listed_entry_without_reason_or_register_fails(self):
        for field in ("reason", "register"):
            for value in ("", None):
                with self.subTest(field=field, value=value):
                    entry = exception_entry()
                    if value is None:
                        del entry[field]
                    else:
                        entry[field] = value
                    root = self.tree(B_X, C_READ, [entry])
                    rc, text = self.check(root)
                    self.assertNotEqual(rc, 0, text)

    def test_stale_entry_matching_no_current_edge_fails(self):
        # kPc <- kPa is read (R): an X entry for it matches nothing and must fail, naming the stale entry.
        root = self.tree(B_READ, C_READ, [exception_entry(consumer="kPc", product="kPa")])
        self.assertEqual(edge(PC.build(root), "kPc", "kPa")["status"], "R")
        rc, text = self.check(root)
        self.assertNotEqual(rc, 0, text)
        self.assert_names_edge(text, "kPc", "kPa")

    def test_entry_of_the_wrong_kind_does_not_cover_the_edge(self):
        # an N entry is not a licence for the X edge on the same pair (and is itself stale)
        root = self.tree(B_X, C_READ, [exception_entry(kind="N")])
        rc, text = self.check(root)
        self.assertNotEqual(rc, 0, text)
        self.assert_names_edge(text, "kPb", "kPa")

    def run_compliance_text(self, root):
        shutil.copy(os.path.join(HERE, "producer_chain.py"), os.path.join(root, "tools", "producer_chain.py"))
        rc_mod = load_run_compliance()
        return rc_mod.run_all(root, [("producer_chain", "producer_chain.py", ["--check"], False)], full_scan=True)

    def test_allow_listed_exception_is_warn_not_pass_in_run_compliance(self):
        root = self.tree(B_X, C_READ, [exception_entry()])
        rc, text = self.run_compliance_text(root)
        self.assertEqual(rc, 0, text)
        self.assertRegex(text, r"(?m)^producer_chain\s+WARN\b")
        for pid in ("A1", "A3", "A4", "A5", "A14"):
            self.assertRegex(text, r"(?m)^%s\s+WARN\b" % pid, pid)
            self.assertNotRegex(text, r"(?m)^%s\s+PASS\b" % pid, pid)
        self.assert_names_edge(text, "kPb", "kPa")

    def test_negative_control_no_exception_is_pass_in_run_compliance(self):
        root = self.tree(B_READ, C_READ, [])
        rc, text = self.run_compliance_text(root)
        self.assertEqual(rc, 0, text)
        self.assertRegex(text, r"(?m)^producer_chain\s+PASS\b")
        for pid in ("A3", "A4", "A5", "A14"):
            self.assertRegex(text, r"(?m)^%s\s+PASS\b" % pid, pid)
        self.assertNotIn("WARN", text)


class RepoTests(unittest.TestCase):
    """Invariants of the real tree that lane fixes must not break (the X / N rows are NOT pinned)."""

    @classmethod
    def setUpClass(cls):
        cls.doc = PC.build(REPO)

    def test_all_declared_products_parsed(self):
        ids = {t["id"] for t in self.doc["products"]}
        for k in ("kP1HalfLuma", "kP2VectorPair", "kP2mMatcherPair", "kP3AnalysisField", "kP4SourceStats", "kP7CameraFit",
                  "kP8CameraLabels", "kP9CameraSmoothed", "kP10GrainSplit", "kP11RegionBlockStats", "kP12LightLevel",
                  "kTdBlocks", "kSourceIdentity", "kSourceGeometry", "kCodingEvidence", "kQualityPattern", "kRefinedField"):
            self.assertIn(k, ids)
        self.assertGreaterEqual(len(ids), 30)

    def test_scheduler_acyclic_and_complete(self):
        s = self.doc["scheduler"]
        self.assertTrue(s["acyclic"], s["cycle_members"])
        self.assertEqual(len(s["topological_order"]), len(self.doc["products"]))
        pos = {k: i for i, k in enumerate(s["topological_order"])}
        for a, b in s["ordering_edges"]:
            self.assertLess(pos[a], pos[b])

    def test_every_declared_edge_has_a_verdict(self):
        for t in self.doc["products"]:
            for e in t["edges"]:
                self.assertIn(e["status"], ("R", "X", "N", "NP"), t["id"] + "<-" + e["input"])
                if e["status"] == "X":
                    self.assertTrue(e["evidence"], t["id"] + "<-" + e["input"])

    def test_stable_rows(self):
        self.assertEqual(edge(self.doc, "kP4SourceStats", "kP1HalfLuma")["status"], "R")
        self.assertEqual(edge(self.doc, "kP11RegionBlockStats", "kP10GrainSplit")["status"], "R")
        self.assertEqual(edge(self.doc, "kP12LightLevel", "kP11RegionBlockStats")["status"], "R")

    def test_declared_unread_today(self):
        # refs/128: the lane jobs drop P13 (the tap view is read instead). The day a lane reads it this row becomes R.
        self.assertIn(edge(self.doc, "kP10GrainSplit", "kP13SourceRing")["status"], ("N", "R"))

    def test_p16_is_a_real_producer(self):
        # L-P16 (r2/job1-p16): kCodingEvidence owner fill is registered, so its edges are verdicts, never NP.
        self.assertEqual(sum(1 for t in self.doc["products"] if t["id"] == "kCodingEvidence"), 1,
                         "exactly one kCodingEvidence row (the loop below must not pass vacuously)")
        for t in self.doc["products"]:
            if t["id"] == "kCodingEvidence":
                self.assertFalse(t["no_producer"])
                self.assertTrue(any(f.endswith("CodingEvidence.cpp") for f in t["producer_files"]))
                self.assertTrue(all(e["status"] != "NP" for e in t["edges"]))

    def test_p16_has_no_self_edge_while_the_fill_ignores_its_memo(self):
        # jprod-a audit SHOULD 1, then 15d J5 (WAIVER-15D-P16): MakeOwnerFill's fill takes the SkeletonMemo unnamed (ignored)
        # and reads no history, so P16 declares no self read (the GPU fused pass re-declares lag 1 with a real Acquire).
        path = os.path.join(REPO, "src", "VP-V", "modules", "input", "source_analysis", "regions", "CodingEvidence.cpp")
        with open(path, encoding="utf-8") as f:
            text = f.read()
        self.assertRegex(text, r"OwnerFillRequest&\s*req\s*,\s*VpSkeleton::SkeletonMemo&\s*,",
                         "the fill now names its memo: re-check whether P16 must re-declare its lag-1 self read and update this pin")
        with self.assertRaises(KeyError, msg="P16 declares no self edge (15d J5)"):
            edge(self.doc, "kCodingEvidence", "kCodingEvidence")

    def test_every_no_producer_product_has_an_owner_or_trigger(self):
        self.assertEqual(self.doc["unowned_no_producer"], [])

    def test_p13_edges_of_p10_p11_are_interim(self):
        for pid in ("kP10GrainSplit", "kP11RegionBlockStats"):
            self.assertTrue(edge(self.doc, pid, "kP13SourceRing")["interim"], pid)

    def test_committed_outputs_fresh(self):
        self.assertEqual(PC.main(["--root", REPO, "--check"]), 0)

    def test_generation_is_deterministic(self):
        self.assertEqual(PC.render_json(PC.build(REPO)), PC.render_json(self.doc))



# P-CAMERA-ACQUIRE (red, spec p3-audit/p-camera-acquire-spec.md + its Integrator ruling): the base (P6-CHECKERS 6d216ca55)
# fails --check with seven X / N edges (P7<-P4 X, P8<-P7 X, P9<-P7 X, P3<-P2 N, P10c<-P4 N, P7g<-P7 N, P7g<-P4 N). The
# package must clear them by moving the reads onto Acquire / the slot (or, for P3<-P2, recording the real external hand-off
# the way P7<-P2 is recorded), never by deleting real declarations, adding exceptions or loosening a bypass signature.
BASE_EXCEPTION_KEYS = frozenset([
    ("kP2VectorPair", "kP1HalfLuma", "X"),
    ("kP2mMatcherPair", "kP1HalfLuma", "X"),
    ("kP3AnalysisField", "kP1HalfLuma", "X"),
    ("kP11RegionBlockStats", "kP13SourceRing", "N"),
    ("kSourceGeometry", "kP5MonitorTiles", "N"),
])
# The five bypass signatures the spec pins verbatim (P4->P7, P2->P7, P3->P8, P7->P9, P7->P8), exactly as at 6d216ca55.
# P-NVOF-SPLIT (owner decision 2026-12-05, reviewer R7 B1): the two P2 read signatures (P2->P7, P2->P3) are no longer pinned
# verbatim: the camera stream adds CameraFlowOf / CameraSeedFieldOf, so blue WIDENS them. They are held by P2_READ_CALLS below
# instead (every P2 read shape must still match: widening allowed, narrowing or deleting is not).
PINNED_BYPASS = (
    {"input": "kP4SourceStats", "products": ["kP7CameraFit"], "regex": "\\bReadScene\\(", "kind": "outside-acquire"},
    {"input": "kP3AnalysisField", "products": ["kP8CameraLabels"], "regex": "\\bFieldOf\\(", "kind": "outside-acquire"},
    {"input": "kP7CameraFit", "products": ["kP9CameraSmoothed"], "regex": "\\bm_pool->Get\\(", "kind": "outside-acquire"},
    {"input": "kP7CameraFit", "products": ["kP8CameraLabels"], "regex": "\\bm_link\\.CausalRecord\\(", "kind": "partial"},
)
# The other three base bypass entries: the spec forbids deleting or loosening ANY bypass regex.
OTHER_BASE_BYPASS = (
    {"input": "kP1HalfLuma", "products": ["kP2VectorPair"], "regex": "\\b(HalfLuma8|LumaAtTarget)\\(", "kind": "recompute"},
    {"input": "kP1HalfLuma", "products": ["kP2mMatcherPair", "kP3AnalysisField"], "regex": "\\b(Downsample|Pyramid)\\(", "kind": "recompute"},
)
# Every P2 read call shape a consumer can use outside Acquire: the shared stream (FlowOf / SeedFieldOf) and, since P-NVOF-SPLIT,
# the camera stream (CameraFlowOf / CameraSeedFieldOf). Each consumer's P2 bypass signature must match all of them.
P2_READ_CALLS = ("engine.FlowOf(seq, v)", "engine->SeedFieldOf(seq, sf)", "engine.CameraFlowOf(seq, v)",
                 "engine->CameraSeedFieldOf(seq, sf)")
# ... and must not turn into a match-anything (a name that merely contains the shape is not a P2 read).
P2_NOT_READS = ("FlowOfLease(seq)", "MySeedFieldOfThing(seq)")


def p2_bypass_gaps(cmap, product):
    """The P2 read call shapes NOT caught by `product`'s P2 outside-acquire bypass (all of them when the entry is missing)."""
    for b in cmap.get("bypass", []):
        if b.get("input") == "kP2VectorPair" and product in b.get("products", []) and b.get("kind") == "outside-acquire" \
                and "files" not in b:
            return [c for c in P2_READ_CALLS if not re.search(b["regex"], c)] + \
                   [c for c in P2_NOT_READS if re.search(b["regex"], c)]
    return list(P2_READ_CALLS)
# One ProductFlags entry: { product, input, FlagKind::<kind>, "item", "note" ["note continued" ...] } (comments stripped).
FLAG_ENTRY_RE = r'\{\s*%s\s*,\s*%s\s*,\s*FlagKind::%s\s*,\s*"[^"]+"\s*,\s*(?:"[^"]*"\s*)+\}'


def read_repo(rel):
    with open(os.path.join(REPO, rel), encoding="utf-8") as f:
        return f.read()


def load_map(root=REPO):
    return json.loads(PC.read(os.path.join(root, PC.MAP_REL)))


def declared_inputs(prods, pid):
    return {i["product"] for i in prods[pid]["inputs"]}


def missing_bypass(cmap, wanted):
    """The wanted bypass entries that are NOT present verbatim (same keys, same values) in the map."""
    have = cmap.get("bypass", [])
    return [w for w in wanted if w not in have]


def new_exception_keys(entries):
    return {(x.get("consumer"), x.get("product"), x.get("kind")) for x in entries} - BASE_EXCEPTION_KEYS


def product_flags_segment(root=REPO):
    text = PC.strip_comments(PC.read(os.path.join(root, PC.CATALOG_H)))
    return text.split("ProductFlags()", 1)[-1].split("ConsumerFlags()", 1)[0]


def real_tree_with_modules(module_files):
    """A fixture root holding the REAL Products.h, ProductCatalog.h and producer_chain_map.json, with `module_files`
    ({path under src/VP-V/modules: text}) as the only module code."""
    root = tempfile.mkdtemp(prefix="pchain_cam_")
    for rel in (PC.PRODUCTS_H, PC.CATALOG_H, PC.MAP_REL):
        full = os.path.join(root, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        shutil.copyfile(os.path.join(REPO, rel), full)
    for rel, text in module_files.items():
        full = os.path.join(root, PC.MODULES, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", encoding="utf-8") as f:
            f.write(text)
    return root


class CameraAcquireRepoTests(unittest.TestCase):
    """The real tree at the package tip (fails at 6d216ca55 where the spec says so)."""

    def test_real_tree_check_passes(self):
        # Fails at base: exit 1 with the seven X / N edges of the spec ("Current failures at 6d216ca55").
        r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "producer_chain.py"), "--root", REPO, "--check"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        self.assertEqual(r.returncode, 0, "producer_chain --check on the repo root:\n" + r.stdout)

    def test_p7g_edges_still_declared(self):
        # Guard (passes at base and must keep passing): the guide really reads P7(N) and P4(N), the matcher really takes the
        # engine's P2 flow; deleting these declarations would delete true scheduling edges.
        prods, _ = PC.parse_products(REPO)
        self.assertLessEqual({"kP7CameraFit", "kP4SourceStats"}, declared_inputs(prods, "kP7gCameraGuide"))
        self.assertIn("kP2VectorPair", declared_inputs(prods, "kP3AnalysisField"))
        # Negative control: the same lookup reports an input a product does not declare (P7g never declares P10).
        self.assertNotIn("kP10GrainSplit", declared_inputs(prods, "kP7gCameraGuide"))

    def test_p10c_does_not_declare_p4(self):
        # Fails at base: core/Products.h:874 AddInput(c, kP4SourceStats, 0) (the chroma owner fill reads no P4 field).
        prods, _ = PC.parse_products(REPO)
        self.assertNotIn("kP4SourceStats", declared_inputs(prods, "kP10cGrainSplitChroma"))
        # Negative controls: only that one edge goes. The chroma product keeps its ring input, and the luma split (which reads
        # P4 through the shared dispatcher's c.picture) keeps its P4 declaration.
        self.assertIn("kP13SourceRing", declared_inputs(prods, "kP10cGrainSplitChroma"))
        self.assertIn("kP4SourceStats", declared_inputs(prods, "kP10GrainSplit"))

    def test_bypass_regexes_unchanged(self):
        cmap = load_map()
        self.assertEqual(missing_bypass(cmap, PINNED_BYPASS), [], "a pinned bypass signature was changed or deleted")
        self.assertEqual(missing_bypass(cmap, OTHER_BASE_BYPASS), [], "a base bypass signature was changed or deleted")
        # Negative control: a loosened copy (regex narrowed, or a "files" key that scopes the scan away) is reported missing.
        loose = json.loads(json.dumps(cmap))
        for b in loose["bypass"]:
            if b["regex"] == "\\bm_pool->Get\\(":
                b["files"] = ["motion/estimation/global_model/link/Nowhere.cpp"]
            if b["regex"] == "\\bReadScene\\(":
                b["regex"] = "\\bReadSceneGroup\\("
        self.assertEqual(len(missing_bypass(loose, PINNED_BYPASS)), 2)

    def test_p2_bypass_catches_both_streams(self):
        # P-NVOF-SPLIT (R7 B1): the P2 signatures of P7 and P3 catch every P2 read shape, the camera stream's included.
        # Fails at base: "\\b(FlowOf|SeedFieldOf)\\(" has no word boundary inside "CameraFlowOf(" / "CameraSeedFieldOf(".
        cmap = load_map()
        for product in ("kP7CameraFit", "kP3AnalysisField"):
            self.assertEqual(p2_bypass_gaps(cmap, product), [], product + ": a P2 read shape escapes its bypass signature")
        # Negative controls: the base (narrow) signature misses exactly the camera calls; a deleted entry misses every call.
        narrow = json.loads(json.dumps(cmap))
        for b in narrow["bypass"]:
            if b["input"] == "kP2VectorPair":
                b["regex"] = "\\b(FlowOf|SeedFieldOf)\\("
        self.assertEqual(p2_bypass_gaps(narrow, "kP7CameraFit"), ["engine.CameraFlowOf(seq, v)", "engine->CameraSeedFieldOf(seq, sf)"])
        gone = json.loads(json.dumps(cmap))
        gone["bypass"] = [b for b in gone["bypass"] if b["input"] != "kP2VectorPair"]
        self.assertEqual(p2_bypass_gaps(gone, "kP3AnalysisField"), list(P2_READ_CALLS))

    def test_no_new_exceptions(self):
        data = json.loads(read_repo(PC.EXC_REL))
        self.assertEqual(new_exception_keys(data.get("exceptions", [])), set(),
                         "new producer_chain_exceptions.json entries are forbidden (spec Goal)")
        # Negative control: an added camera exception is detected.
        extra = list(data.get("exceptions", [])) + [{"consumer": "kP9CameraSmoothed", "product": "kP7CameraFit", "kind": "X"}]
        self.assertEqual(new_exception_keys(extra), {("kP9CameraSmoothed", "kP7CameraFit", "X")})

    def test_p3_p2_is_recorded_as_a_declared_view(self):
        # Reviewer ruling (2026-12-05): P3<-P2 (the matcher's externalFlow seed) stays declared and is recorded as a ProductCatalog
        # ProductFlags ViewIsActual entry ("declared, read through another view"), plus a map note. ExternalView stays "not
        # declared" (P7<-P2 is one). Fails at base (no such flag).
        seg = product_flags_segment()
        self.assertIsNotNone(re.search(FLAG_ENTRY_RE % ("kP7CameraFit", "kP2VectorPair", "ExternalView"), seg),
                             "control: the P7<-P2 ProductFlags entry has the pinned shape")
        self.assertIsNotNone(re.search(FLAG_ENTRY_RE % ("kP3AnalysisField", "kP2VectorPair", "ViewIsActual"), seg),
                             "P3<-P2 needs a ProductFlags ViewIsActual entry (product, input, kind, item, note)")
        self.assertIsNone(re.search(FLAG_ENTRY_RE % ("kP3AnalysisField", "kP2VectorPair", "ExternalView"), seg),
                          "P3<-P2 is declared: it is not an ExternalView")
        _, flags = PC.parse_catalog(REPO)
        kinds = [f["kind"] for f in flags if f["product"] == "kP3AnalysisField" and f["input"] == "kP2VectorPair"]
        self.assertEqual(kinds, ["ViewIsActual"], "exactly one P3<-P2 product flag, ViewIsActual")
        cmap = load_map()
        override_note = cmap.get("edges", {}).get("kP3AnalysisField<-kP2VectorPair", {}).get("note", "")
        external_notes = [u.get("note", "") for u in cmap.get("undeclared_external", [])
                          if u.get("product") == "kP3AnalysisField" and u.get("input") == "kP2VectorPair"]
        self.assertTrue(override_note.strip() or any(n.strip() for n in external_notes),
                        "the map must carry a note for P3<-P2 (edge note or undeclared_external note, as for P7<-P2)")
        doc = PC.build(REPO)
        e = edge(doc, "kP3AnalysisField", "kP2VectorPair")
        self.assertTrue(e["declared"], "P3<-P2 stays declared (it is a real scheduling edge)")
        self.assertIn("flag ViewIsActual", e["note"])


class CameraAcquireDetectorControls(unittest.TestCase):
    """Negative controls: the detector still catches the camera reads the package removes, through the map's REAL file lists."""

    def setUp(self):
        self.dirs = []

    def tearDown(self):
        for d in self.dirs:
            shutil.rmtree(d, ignore_errors=True)

    def doc_with(self, files_text):
        root = real_tree_with_modules(files_text)
        self.dirs.append(root)
        return PC.build(root)

    def test_camera_stream_read_outside_acquire_is_X(self):
        # P-NVOF-SPLIT (reviewer R7 B1): a CameraFlowOf( / CameraSeedFieldOf( read in a P2 consumer's files (P7 the camera fit, P3
        # the analysis field) is a read outside Acquire, classified X like FlowOf / SeedFieldOf.
        # Fails at base: the map's "\\b(FlowOf|SeedFieldOf)\\(" does not match inside "CameraFlowOf(" (no word boundary), so the
        # edge is R / N, never X.
        cmap = load_map()
        for product in ("kP7CameraFit", "kP3AnalysisField"):
            files = list(cmap["products"][product]["files"])
            files += cmap.get("edges", {}).get(product + "<-kP2VectorPair", {}).get("files", [])
            self.assertTrue(files, "the map names %s's producer files" % product)
            for call in ("CameraFlowOf(seq, v)", "CameraSeedFieldOf(seq, sf)"):
                code = "bool Take(const IVectorEngine& engine, uint64_t seq, FlowView& v, SeedField& sf) {\n    return engine.%s;\n}\n" % call
                e = edge(self.doc_with({f: code for f in files}), product, "kP2VectorPair")
                self.assertEqual(e["status"], "X", (product, call, e))
                self.assertEqual(e["kind"], "outside-acquire")
            # Negative control: the same files without the camera call are not X (the X above is the call, not the fixture).
            clean = "bool Take(uint64_t seq) {\n    return seq != 0;\n}\n"
            self.assertNotEqual(edge(self.doc_with({f: clean for f in files}), product, "kP2VectorPair")["status"], "X", product)

    def test_pool_read_in_p9_file_is_X(self):
        files = load_map()["products"]["kP9CameraSmoothed"]["files"]
        self.assertTrue(files, "the map names P9's producer files")
        code = ("void Fill(SkeletonMemo& memo, uint64_t seq) {\n"
                "    memo.Acquire(VpSkeleton::kP7CameraFit, seq, Backend::Cpu);\n"
                "    PoolEntry e;\n"
                "    m_pool->Get(seq, e);\n"
                "}\n")
        doc = self.doc_with({f: code for f in files})
        e = edge(doc, "kP9CameraSmoothed", "kP7CameraFit")
        self.assertEqual(e["status"], "X", e)
        self.assertEqual(e["kind"], "outside-acquire")
        # Same files without the pool read: the Acquire alone is R (the X above is the pool read, not the fixture).
        clean = {f: code.replace("    m_pool->Get(seq, e);\n", "") for f in files}
        self.assertEqual(edge(self.doc_with(clean), "kP9CameraSmoothed", "kP7CameraFit")["status"], "R")

    def test_scene_store_read_in_p7_file_is_X(self):
        files = load_map()["products"]["kP7CameraFit"]["files"]
        self.assertTrue(files, "the map names P7's producer files")
        code = ("bool Describe(const void* host, uint64_t seq, ::FrameAnalysis::Scene& scene) {\n"
                "    const char* why = nullptr;\n"
                "    if (Vpv::Skeleton::SceneGroupOf(host, seq, scene, &why)) return true;\n"
                "    bool have = false, cut = false, fade = false;\n"
                "    ReadScene(store, seq, have, cut, fade, nullptr);\n"
                "    return have;\n"
                "}\n")
        doc = self.doc_with({f: code for f in files})
        e = edge(doc, "kP7CameraFit", "kP4SourceStats")
        self.assertEqual(e["status"], "X", e)
        self.assertEqual(e["kind"], "outside-acquire")

    def test_declared_view_flag_does_not_quiet_an_unread_or_private_edge(self):
        # Ruling negative control: the ViewIsActual flag P3<-P2 now carries (reviewer ruling 2026-12-05: declared, read through another
        # view) is a record, not an allow-list. A declared edge flagged ViewIsActual whose producer code does not read it stays N and
        # fails --check; a private read stays X.
        catalog = CATALOG_H.replace('{ kPc, kPb, FlagKind::ViewIsActual, "C9", "a view" },',
                                    '{ kPc, kPb, FlagKind::ViewIsActual, "C9", "a view" },\n'
                                    '        { kPb, kPa, FlagKind::ViewIsActual, "C3", "declared view: fixture" },')
        self.assertNotEqual(catalog, CATALOG_H)
        mp = json.loads(json.dumps(MAP))
        mp["bypass"].append({"input": "kPa", "products": ["kPb"], "regex": "\\bFlowOf\\(", "kind": "outside-acquire"})
        for b_text, want in (("// nothing\n", "N"), ("void f(){ FlowOf(seq, v); }\n", "X")):
            root = make_tree(b_text, "void g(){ Acquire(kPa); Acquire(kPb); Acquire(kPc, seq); }", mp)
            self.dirs.append(root)
            with open(os.path.join(root, PC.CATALOG_H), "w", encoding="utf-8") as f:
                f.write(catalog)
            os.makedirs(os.path.join(root, "docs/design"))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                PC.main(["--root", root, "--write"])
                rc = PC.main(["--root", root, "--check"])
            e = edge(PC.build(root), "kPb", "kPa")
            self.assertIn("flag ViewIsActual", e["note"], "premise: the fixture flag is joined to the edge")
            self.assertEqual(e["status"], want)
            self.assertEqual(rc, 1, out.getvalue())
            self.assertIn("kPb<-kPa is " + want, out.getvalue())


# P-CAMERA-ACQUIRE Addendum 2 (red at blue 27856214d + red 064d540c4; spec p3-audit/p-camera-acquire-spec.md "Addendum 2" design 6): P8
# (CameraLabelFill FitEntryOf) and P7g (GuidanceScheduler / GuidanceContext / GuideLaneJob OnTimeRecord) still read P7's private pool
# outside Acquire, and no bypass signature saw it. The package adds one (a strengthening: no other regex changes) and must then pass
# --check because the reads are gone, not because they are hidden.
ADDENDUM2_BYPASS = {"input": "kP7CameraFit", "products": ["kP8CameraLabels", "kP7gCameraGuide"],
                    "regex": "\\b(FitEntryOf|OnTimeRecord|CausalRecord|SealedRecord)\\(", "kind": "outside-acquire"}
LINK = "motion/estimation/global_model/link/"
# The P7g file list must cover every file that builds the guide (design 6); the P7 owner and P9 files stay out of the P8 / P7g lists.
P7G_REQUIRED_FILES = (LINK + "GuidanceContext.h", LINK + "GuideLaneJob.cpp")
OWNER_FILES = (LINK + "CameraLinkCore.cpp", LINK + "CameraSmoother.cpp")


def covering_bypass(cmap, wanted):
    """The bypass entries with `wanted`'s input, regex and kind verbatim whose products include all of `wanted`'s products."""
    return [b for b in cmap.get("bypass", []) if b.get("input") == wanted["input"] and b.get("regex") == wanted["regex"]
            and b.get("kind") == wanted["kind"] and set(wanted["products"]) <= set(b.get("products", []))]


class CameraAcquireAddendum2RepoTests(unittest.TestCase):
    """The real map at the package tip (Addendum 2)."""

    def test_pool_read_bypass_entry_is_pinned(self):
        # Fails at base: the map has no signature for FitEntryOf / OnTimeRecord / CausalRecord / SealedRecord in P8 / P7g files.
        cmap = load_map()
        # Verbatim except that the products may grow (review M3 adds P9 to the pool-read signature).
        self.assertTrue(covering_bypass(cmap, ADDENDUM2_BYPASS), "the Addendum 2 bypass entry (input, regex, kind verbatim; P8 + P7g covered)")
        # The earlier signatures stay as they were (a strengthening, not a replacement).
        self.assertEqual(missing_bypass(cmap, PINNED_BYPASS + OTHER_BASE_BYPASS), [])
        # Negative control: a narrowed entry (one name dropped, or P7g left out) is reported missing.
        narrowed = dict(ADDENDUM2_BYPASS, regex="\\b(FitEntryOf|CausalRecord|SealedRecord)\\(")
        partial = dict(ADDENDUM2_BYPASS, products=["kP8CameraLabels"])
        self.assertEqual(missing_bypass({"bypass": [narrowed, partial]}, (ADDENDUM2_BYPASS,)), [ADDENDUM2_BYPASS])
        self.assertEqual(covering_bypass({"bypass": [narrowed, partial]}, ADDENDUM2_BYPASS), [])
        widened = dict(ADDENDUM2_BYPASS, products=["kP8CameraLabels", "kP7gCameraGuide", "kP9CameraSmoothed"])
        self.assertEqual(covering_bypass({"bypass": [widened]}, ADDENDUM2_BYPASS), [widened], "control: a widened entry still covers")

    def test_p9_reads_p7_only_through_the_slot(self):
        # Review M3 (pinned 2026-12-05): P9 reads P7 only through the P7 slot (ReadP7Slot). Fails at base: P9<-P7 is X (a pool read in
        # its file) and no signature flags CausalRecord( / SealedRecord( in a P9 file (P9's only one is m_pool->Get().
        cmap = load_map()
        p9 = [b for b in cmap.get("bypass", []) if b.get("input") == "kP7CameraFit" and "kP9CameraSmoothed" in b.get("products", [])
              and b.get("kind") == "outside-acquire"]
        for call in ("m_link.CausalRecord(seq)", "core->SealedRecord(seq)"):
            self.assertTrue(any(re.search(b["regex"], call) for b in p9), "a P9 bypass signature catches " + call)
        e = edge(PC.build(REPO), "kP9CameraSmoothed", "kP7CameraFit")
        self.assertEqual(e["status"], "R", "P9<-P7 on the real tree: read through the slot, no pool read left: %r" % (e,))
        # Negative control: the signature check does not pass on P9's base signature alone.
        self.assertFalse(any(re.search(b["regex"], "m_link.CausalRecord(seq)") for b in PINNED_BYPASS
                             if "kP9CameraSmoothed" in b["products"]))

    def test_guide_and_label_file_lists(self):
        # Fails at base: P7g lists GuideLaneJob.cpp only (GuidanceContext.h builds the guide's context and reads P7 too).
        prods = load_map()["products"]
        p7g, p8 = prods["kP7gCameraGuide"]["files"], prods["kP8CameraLabels"]["files"]
        for f in P7G_REQUIRED_FILES:
            self.assertIn(f, p7g, "P7g's producer files must include " + f)
        for f in OWNER_FILES:
            self.assertNotIn(f, p7g, "the P7 owner / P9 file stays out of the P7g list: " + f)
            self.assertNotIn(f, p8, "the P7 owner / P9 file stays out of the P8 list: " + f)
        # Negative control: the membership check sees a list without the context header.
        self.assertNotIn(LINK + "GuidanceContext.h", [x for x in p7g if not x.endswith("GuidanceContext.h")])


class CameraAcquireAddendum2DetectorControls(unittest.TestCase):
    """Negative controls through the REAL map's file lists: a pool read in a P8 / P7g file is X (fails at base: no signature)."""

    def setUp(self):
        self.dirs = []

    def tearDown(self):
        for d in self.dirs:
            shutil.rmtree(d, ignore_errors=True)

    def doc_with(self, files_text):
        root = real_tree_with_modules(files_text)
        self.dirs.append(root)
        return PC.build(root)

    def assert_x_then_r(self, pid, code, pool_line):
        files = load_map()["products"][pid]["files"]
        self.assertTrue(files, "the map names %s's producer files" % pid)
        self.assertIn(pool_line, code)
        e = edge(self.doc_with({f: code for f in files}), pid, "kP7CameraFit")
        self.assertEqual(e["status"], "X", "%s<-kP7CameraFit with a pool read: %r" % (pid, e))
        self.assertEqual(e["kind"], "outside-acquire")
        # The same files without the pool read: the slot read alone is R (the X above is the pool read, not the fixture).
        clean = {f: code.replace(pool_line, "") for f in files}
        self.assertEqual(edge(self.doc_with(clean), pid, "kP7CameraFit")["status"], "R")

    def test_fit_entry_read_in_p8_file_is_X(self):
        line = "    m_link.FitEntryOf(seq, rec);\n"
        code = ("void Fill(const VpSkeleton::LaneLease& lease, uint64_t seq) {\n"
                "    VpSkeleton::SlotSet* p7 = lease.table->Find(VpSkeleton::kP7CameraFit);\n"
                "    std::shared_ptr<const CameraModel::CameraMotion> rec;\n" + line + "}\n")
        self.assert_x_then_r("kP8CameraLabels", code, line)

    # The slot-read shapes the guide may use (the default Find / Acquire reads and the pinned ReadP7Slot helper), so the clean control
    # is R whichever of them the package's P7g<-P7 read override names.
    P7G_SLOT_READS = ("    VpSkeleton::SlotSet* p7 = lease.table->Find(VpSkeleton::kP7CameraFit);\n"
                      "    memo.Acquire(VpSkeleton::kP7CameraFit, seq, Backend::Cpu);\n"
                      "    CameraLink::P7SlotRead slot;\n"
                      "    ReadP7Slot(lease, seq, slot);\n")

    def test_on_time_record_in_p7g_file_is_X(self):
        line = "    const auto rec = m_link.OnTimeRecord(seq, OnTimeCheck::PublishOnly, why);\n"
        code = ("bool Lane(const VpSkeleton::LaneLease& lease, SkeletonMemo& memo, uint64_t seq) {\n" + self.P7G_SLOT_READS
                + "    OnTimeMiss why = OnTimeMiss::None;\n" + line + "    return true;\n}\n")
        self.assert_x_then_r("kP7gCameraGuide", code, line)

    def test_sealed_and_causal_record_reads_are_X_too(self):
        # Every name of the signature: SealedRecord / CausalRecord through any link object, in a P7g file.
        for line in ("    auto a = l->SealedRecord(seq);\n", "    auto b = link.CausalRecord(seq);\n"):
            code = "void G(const VpSkeleton::LaneLease& lease, SkeletonMemo& memo, uint64_t seq) {\n" + self.P7G_SLOT_READS + line + "}\n"
            self.assert_x_then_r("kP7gCameraGuide", code, line)

    def test_causal_record_read_in_p9_file_is_X(self):
        # Review M3: a CausalRecord / SealedRecord read in a P9 file is X like in P8 / P7g; without it the slot read is R. Fails at base
        # (P9's only signature is m_pool->Get(, so the record read stays R).
        for line in ("    auto own = m_link.CausalRecord(seq);\n", "    auto sealed = link->SealedRecord(seq);\n"):
            code = ("void Fill(const VpSkeleton::LaneLease& lease, SkeletonMemo& memo, uint64_t seq) {\n" + self.P7G_SLOT_READS
                    + line + "}\n")
            self.assert_x_then_r("kP9CameraSmoothed", code, line)


if __name__ == "__main__":
    unittest.main(verbosity=1)
