# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for tools/check_private_copies.py (N1). Run: python -I tools/test_check_private_copies.py"""
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import check_private_copies as N1  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, ".."))
M = "src/VP-V/modules/"


def make_tree(files):
    root = tempfile.mkdtemp()
    for rel, text in files.items():
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w", encoding="utf-8") as fh:
            fh.write(text)
    return root


class RepoSeeds(unittest.TestCase):
    """The checker must see every known copy at the tip (D1-D6, X1-X8)."""

    @classmethod
    def setUpClass(cls):
        if not os.path.isfile(os.path.join(REPO, "src/VP-V/core/Products.h")):
            raise unittest.SkipTest("no repository tree")
        cls.hits = N1.scan(REPO)
        cls.sites = {h["site"] for h in cls.hits}

    def test_every_d_and_x_site_detected(self):
        # W4-4 (WAIVER-15B-A5 / WAIVER-JPROD-N1B): all core N1 copies (D1-D6, X1-X3, X5-X8) are now 0 at tip and proven by
        # planted fixtures in Synthetic below. CF-D A (owner 11-29 OD:1126, ceiling 0): the waived X4 debander tensor fallback
        # (SPLIT_TENSOR_BODY) is deleted, so nothing remains at tip. The X4 rule stays live: test_update_baseline_refuses_a_rise
        # plants SPLIT_TENSOR_BODY in VpDebander.cpp and the checker must see it.
        self.assertEqual(self.sites, set(), "unexpected findings at tip: %r" % (self.sites,))

    def test_x2_removed_at_the_tip(self):
        # D8 (d51e276c3) deleted kCutShare / kFadeStepShare / FadeCodes and the GLSL tile-share cut and two-step fade
        # laws from DetailPulse and TextureRestore; both read the shared judge's verdict (SceneRestart.h, U7 via P4).
        self.assertNotIn("X2", self.sites)
        tr = os.path.join(REPO, M + "repair/texture_restore")
        for name in ("DetailPulse.h", "DetailPulse.cpp", "TextureRestore.h", "TextureRestore.cpp"):
            with open(os.path.join(tr, name), encoding="utf-8") as fh:
                text = fh.read()
            for law in ("kCutShare", "kFadeStepShare", "FadeCodes", "cut_share", "fade_codes"):
                self.assertNotRegex(text, r"\b" + law + r"\b(?!::)", name + ": " + law)
        with open(os.path.join(tr, "DetailPulse.h"), encoding="utf-8") as fh:
            self.assertIn("SceneRestart.h", fh.read())

    def test_x2_pattern_still_detects_a_private_judge(self):
        for f in ("DetailPulse.h", "TextureRestore.cpp"):
            root = make_tree({M + "repair/texture_restore/" + f: "constexpr double kCutShare = 0.5;\nfloat s = kFadeStepShare;\n"})
            self.assertEqual(len([h for h in N1.scan(root) if h["site"] == "X2"]), 2, f)

    def test_x1_is_file_level_inside_the_owner_folder(self):
        # W4-4: X1 is closed at tip; prove file-level scoping inside the motion owner folder on a planted fixture.
        root = make_tree({
            M + "motion/estimation/matcher/DejudderWarp.cpp": "float g = FlowGlobal(a, b);",
            M + "motion/estimation/VectorEngine.cpp": "float g = FlowGlobal(a, b);",
        })
        x1 = [h for h in N1.scan(root) if h["site"] == "X1"]
        self.assertEqual([h["file"] for h in x1], [M + "motion/estimation/matcher/DejudderWarp.cpp"])

    def test_x8_names_unread_declared_product(self):
        # W4-4 (15d J4): X8 is 0 at tip (all 6 b| entries deleted); prove unread kP10GrainSplit still triggers X8.
        self.assertFalse([h for h in self.hits if h["rule"] == "b"])
        cat = ('inline const std::vector<ConsumerRow>& ConsumerRows(){ r.push_back(MakeRow(1, "texture restore", '
               '"VP-V/modules/repair/texture_restore", PathwayUnit::Repair, 30, { kP10GrainSplit }, own, "k")); }')
        root = make_tree({"src/VP-V/core/ProductCatalog.h": cat,
                          M + "repair/texture_restore/TextureRestore.cpp": "int unrelated = 0;"})
        x8 = [h for h in N1.scan(root) if h["rule"] == "b" and h["product"] == "kP10GrainSplit"]
        self.assertEqual(len(x8), 1, x8)

    def test_rule_c_flags_td_grain_split_compute_outside_oracle(self):
        # W4-4 (15b A5): TemporalDetailModel.h::Detail::Analyse is a listed CPU reference oracle with 0 non-test callers;
        # a bare GrainSplit::Compute call outside Detail::Analyse (and without Publish) MUST still fire rule c.
        td = M + "repair/temporal_detail/TemporalDetailModel.h"
        root = make_tree({td: "void Helper() { auto s = GrainSplit::Compute(y, scale, B, SplitParams()); }\n"})
        cs = [h for h in N1.scan(root) if h["rule"] == "c" and h["file"] == td]
        self.assertEqual(len(cs), 1, cs)

    def test_strict_passes_with_the_baseline(self):
        self.assertEqual(N1.main(["--strict", "--root", REPO]), 0)

    def test_baseline_entries_have_reason_and_refs(self):
        base = json.load(open(os.path.join(REPO, N1.BASELINE), encoding="utf-8"))
        for e in base["entries"]:
            self.assertTrue(e.get("reason") and e.get("refs"), e["key"])


class Synthetic(unittest.TestCase):
    def test_private_call_outside_owner_is_hit_and_owner_is_not(self):
        root = make_tree({
            M + "motion/estimation/OpticalFlowTrust.h": "inline float CellTrust(){ return OpticalFlowTrust::CellTrust(1); }",
            M + "repair/x/Use.h": "float t = OpticalFlowTrust::CellTrust(2);",
        })
        hs = [h for h in N1.scan(root) if h["site"] == "D2"]
        self.assertEqual([h["file"] for h in hs], [M + "repair/x/Use.h"])

    def test_d4_second_field_read_in_the_label_fill_hits(self):
        # gate-15a-D4 fixtures: a field read other than the fit entry's own field in the label fill / producer files hits;
        # the one pool read FitEntryOf does not; FlowOf outside the four files (CameraExtension.cpp) is not D4.
        fill = M + "motion/estimation/global_model/link/CameraLabelFill.cpp"
        prod = M + "motion/estimation/global_model/link/CameraLabelProducer.h"
        for text in ("auto f = m_link.FieldOf(seq);",
                     "VerifiedField v = vectorEngine.FieldOf(seq, f);",
                     "const auto* fld = dejudder->Field();"):
            root = make_tree({fill: text})
            self.assertEqual([h["file"] for h in N1.scan(root) if h["site"] == "D4"], [fill], text)
        root = make_tree({prod: "auto p = engine.Acquire(VpSkeleton::kP3AnalysisField, form);"})
        self.assertEqual([h["file"] for h in N1.scan(root) if h["site"] == "D4"], [prod])
        root = make_tree({fill: "const bool ok = m_link.FitEntryOf(seq, rec, field);",
                          M + "motion/estimation/global_model/link/CameraExtension.cpp": "auto fl = engine.FlowOf(a, b);"})
        self.assertFalse([h for h in N1.scan(root) if h["site"].startswith("D4")])

    def test_d4_camera_stream_read_in_the_label_fill_hits(self):
        # P-NVOF-SPLIT (reviewer R7 B1): the camera stream's reads (CameraFlowOf / CameraSeedFieldOf) in the label fill / producer
        # files are a second field read like FlowOf / SeedFieldOf. Fails at base: "\bSeedFieldOf\s*\(" / "\bFlowOf\s*\(" have no word
        # boundary inside "CameraSeedFieldOf(" / "CameraFlowOf(".
        fill = M + "motion/estimation/global_model/link/CameraLabelFill.cpp"
        for text in ("const bool s = engine->CameraSeedFieldOf(seq, sf);", "const bool f = engine.CameraFlowOf(seq, v);"):
            root = make_tree({fill: text})
            self.assertEqual([h["file"] for h in N1.scan(root) if h["site"] == "D4"], [fill], text)
        # Negative control: the same camera reads in CameraExtension.cpp (the bridge / ahead fit's legitimate home) are not D4.
        root = make_tree({M + "motion/estimation/global_model/link/CameraExtension.cpp":
                          "auto s = engine->CameraSeedFieldOf(a, sf); auto f = engine.CameraFlowOf(a, v);"})
        self.assertFalse([h for h in N1.scan(root) if h["site"].startswith("D4")])

    def test_d6_planted_private_decode_hits(self):
        # D6 planted fixtures (15c C6): a private RGB / full-range decode returning to the producer hits D6; the old wrapper name
        # anywhere else hits D6~moved; asking the owner's query API (MapsToLimitedDomain) does not.
        vfa = M + "input/source_analysis/VpFrameAnalysis.cpp"
        host = M + "input/source_analysis/VpFrameAnalysisHost.h"
        root = make_tree({vfa: "static bool SamplerCodesAreFullRange(const S& s){ return s.CodesFullRange(); }\n"
                               "const bool full = source.fullRangeYuv;",
                          host: "const bool f = VpFrameAnalysis::SamplerCodesAreFullRange(s);"})
        hs = sorted((h["site"], h["file"]) for h in N1.scan(root) if h["site"].startswith("D6"))
        self.assertEqual(hs, [("D6", vfa), ("D6", vfa), ("D6~moved", host)])
        root = make_tree({vfa: "if (fmt == P010 && source.MapsToLimitedDomain()) {}", host: "const bool f = s.CodesFullRange();"})
        self.assertFalse([h for h in N1.scan(root) if h["site"].startswith("D6")])

    def test_d2_planted_copies_hit_and_memo_reads_do_not(self):
        # gate-15a-D2 fixtures (a)-(d).
        owner = M + "motion/estimation/VectorEngine.cpp"
        root = make_tree({
            M + "repair/x/Qualified.h": "float t = OpticalFlowTrust::CellTrust(fwd, bwd, tol);",          # (a)
            M + "repair/x/Using.h": "using namespace OpticalFlowTrust;\nfloat t = CellTrust(fwd, bwd, tol);",  # (b)
            M + "repair/x/Alias.h": "namespace oft = OpticalFlowTrust;\nfloat t = oft::CellTrust(f, b, t);",   # (b) alias form
            M + "repair/x/Reader.h": "const float* a = v.CellTrust(x);\nconst float* b = view.CellTrustBackward(x);",  # (c)
            owner: "out = OpticalFlowTrust::CellTrust(fwd, bwd, tol);",                                     # (d)
        })
        hs = sorted({h["file"] for h in N1.scan(root) if h["site"] == "D2"})
        self.assertEqual(hs, sorted([M + "repair/x/Qualified.h", M + "repair/x/Using.h", M + "repair/x/Alias.h"]))

    def test_d3_planted_second_caller_hits_and_plumbing_does_not(self):
        # gate-15a-D3-ditherVectorsOwn / -l1Available fixtures.
        root = make_tree({
            M + "output/x/Copy.h": "std::string s = VpMotion::OutputDomainSearch::Glsl();",
            M + "output/x/Pass.h": "const char* p = OutputDomainSearch::BlockSearchPassGlsl();",
            M + "control/config/Settings.cpp": "if (settings.ditherVectorsOwn) {}\nbool l1Available = own && ok;",
            M + "motion/estimation/fallback/OutputDomainSearchGlsl.h": "inline std::string Glsl(){ return OutputDomainSearch::LumaQuarterPassGlsl(); }",
            M + "output/dither/VpShaderInclude.h": "text = VpMotion::OutputDomainSearch::Glsl();",
        })
        hs = sorted({h["file"] for h in N1.scan(root) if h["site"] == "D3"})
        self.assertEqual(hs, sorted([M + "output/x/Copy.h", M + "output/x/Pass.h"]))

    def test_comments_do_not_hit(self):
        root = make_tree({M + "repair/temporal_detail/TemporalDetailModel.h": "// m_prevGin\n/* double guard */\nint ok;"})
        self.assertFalse([h for h in N1.scan(root) if h["site"] == "D1"])

    def test_owner_compute_without_publish_is_rule_c(self):
        own = M + "input/source_analysis/regions/RegionEvidence.h"
        root = make_tree({own: "auto s = GrainSplit::Compute(y, 1, 8);"})
        self.assertTrue([h for h in N1.scan(root) if h["rule"] == "c"])
        root = make_tree({own: "auto s = GrainSplit::Compute(y, 1, 8); Publish(s);"})
        self.assertFalse([h for h in N1.scan(root) if h["rule"] == "c"])

    def test_declared_unread_product_is_rule_b(self):
        cat = ('inline const std::vector<ConsumerRow>& ConsumerRows(){ r.push_back(MakeRow(1, "texture restore", '
               '"VP-V/modules/repair/texture_restore", PathwayUnit::Repair, 30, { kP10GrainSplit }, own, "k")); }')
        root = make_tree({"src/VP-V/core/ProductCatalog.h": cat,
                          M + "repair/texture_restore/T.cpp": "int x;"})
        self.assertTrue([h for h in N1.scan(root) if h["rule"] == "b"])
        root = make_tree({"src/VP-V/core/ProductCatalog.h": cat,
                          M + "repair/texture_restore/T.cpp": "auto* g = params.grain.Gpu(p);"})
        self.assertFalse([h for h in N1.scan(root) if h["rule"] == "b"])

    def test_rule_b_acquire_of_the_product_is_a_read(self):
        cat = ('inline const std::vector<ConsumerRow>& ConsumerRows(){ r.push_back(MakeRow(1, "texture restore", '
               '"VP-V/modules/repair/texture_restore", PathwayUnit::Repair, 30, { kP10GrainSplit }, own, "k")); }')
        for read in ("auto* g = memo.Acquire(kP10GrainSplit, form);", "auto* g = memo.Acquire(VpSkeleton::kP10GrainSplit, form);"):
            root = make_tree({"src/VP-V/core/ProductCatalog.h": cat, M + "repair/texture_restore/T.cpp": read})
            self.assertFalse([h for h in N1.scan(root) if h["rule"] == "b"], read)
        root = make_tree({"src/VP-V/core/ProductCatalog.h": cat, M + "repair/texture_restore/T.cpp": "int kP10GrainSplit = 0;"})
        self.assertTrue([h for h in N1.scan(root) if h["rule"] == "b"])   # naming the id is not a read

    def test_rule_d_owner_folders_come_from_the_product_rows(self):
        cat = ('inline const std::vector<ProductRow>& ProductRows(){ static const std::vector<ProductRow> rows = {'
               ' { kP13SourceRing, "input/capture (queue + early upload)", 0, "" },'
               ' { kTdBlocks, "repair/temporal_detail", kX, "reserved (engine: reset 2)" } }; }')
        reg = "d->RegisterOwnerFill(kP13SourceRing, 1);"
        root = make_tree({"src/VP-V/core/ProductCatalog.h": cat, M + "input/capture/SourcePlanes.h": reg,
                          M + "repair/temporal_detail/Stray.cpp": reg, M + "repair/other/Stray2.cpp": reg})
        ds = sorted(h["file"] for h in N1.scan(root) if h["rule"] == "d")
        self.assertEqual(ds, [M + "repair/other/Stray2.cpp", M + "repair/temporal_detail/Stray.cpp"])   # capture ok; reserved row and unknown folder are not owners
        root = make_tree({M + "input/capture/SourcePlanes.h": reg})   # no catalog: the fixed list only
        self.assertEqual([h["file"] for h in N1.scan(root) if h["rule"] == "d"], [M + "input/capture/SourcePlanes.h"])

    def test_rule_c_outside_owner_folder_only(self):
        call = "auto s = GrainSplit::Compute(y, 1, 8);"
        root = make_tree({M + "repair/temporal_detail/T.h": call, M + "repair/grain_split/G.h": call})
        cs = [h["file"] for h in N1.scan(root) if h["rule"] == "c"]
        self.assertEqual(cs, [M + "repair/temporal_detail/T.h"])
        root = make_tree({M + "repair/temporal_detail/T.h": "auto s = GrainSplit::Compute(y, 1, 8);"+chr(10)+"Publish(s);"})
        self.assertFalse([h for h in N1.scan(root) if h["rule"] == "c"])

    def test_rule_d_register_only_from_owner_folders(self):
        root = make_tree({M + "repair/deband/D.cpp": "lane.RegisterOwnerFill(k, f);",
                          M + "control/skeleton/S.cpp": "lane.RegisterOwnerFill(k, f);"})
        self.assertEqual([h["file"] for h in N1.scan(root) if h["rule"] == "d"], [M + "repair/deband/D.cpp"])

    def test_d5_private_msb_shift_outside_the_owner_law_is_moved(self):
        # gate-15c-D5 (b): a planted private MSB-align shift in a module file is D5~moved; the owner law is not.
        root = make_tree({M + "scaling/chroma_upscale/Copy.cpp": "dst[x] = uint16_t(src[x] << view.msbShift);",
                          "src/VP-V/core/LaneInterfaces.h": "uint16_t MsbAlign(uint16_t raw) const { return uint16_t(uint32_t(raw) << msbShift); }"})
        hs = [(h["site"], h["file"]) for h in N1.scan(root) if h["site"].startswith("D5")]
        self.assertEqual(hs, [("D5~moved", M + "scaling/chroma_upscale/Copy.cpp")])

    def test_moved_copy_is_found_in_a_new_file(self):
        root = make_tree({M + "repair/temporal_detail/TemporalDetailModel.h": "int ok;",
                          M + "repair/temporal_detail/Other.h": "double v = m_prevGin;"})
        self.assertEqual([h["site"] for h in N1.scan(root) if "~moved" in h["site"]], ["D1~moved"])

    def test_update_baseline_refuses_a_new_key(self):
        root = make_tree({M + "repair/deband/VpDebander.cpp": "SPLIT_TENSOR_BODY;"})
        os.makedirs(os.path.join(root, "tools"), exist_ok=True)
        json.dump({"entries": [{"key": "a|X9|f", "rule": "a", "site": "X9", "max_hits": 1, "reason": "r", "refs": "x"}]},
                  open(os.path.join(root, N1.BASELINE), "w"))
        self.assertEqual(N1.main(["--update-baseline", "--root", root]), 1)

    def test_ratchet_rise_new_and_blind(self):
        h = [{"rule": "a", "site": "D1", "file": "f", "line": 1, "text": "", "product": "p"}] * 2
        base = {"entries": [{"key": "a|D1|f", "site": "D1", "max_hits": 1, "seed": True}]}
        self.assertTrue(any(v.startswith("RISE") for v in N1.compare(h, base)[0]))
        self.assertTrue(any(v.startswith("NEW") for v in N1.compare(h, {"entries": []})[0]))
        self.assertTrue(any(v.startswith("BLIND") for v in N1.compare([], base)[0]))
        self.assertEqual(N1.compare([], {"entries": [{"key": "a|D1|f", "site": "D1", "max_hits": 1}]})[0], [])

    def test_update_baseline_refuses_a_rise(self):
        root = make_tree({M + "repair/deband/VpDebander.cpp": "const char* SPLIT_TENSOR_BODY = 1;\nSPLIT_TENSOR_BODY;"})
        os.makedirs(os.path.join(root, "tools"), exist_ok=True)
        key = "a|X4|" + M + "repair/deband/VpDebander.cpp"
        json.dump({"entries": [{"key": key, "rule": "a", "site": "X4", "max_hits": 1, "reason": "r", "refs": "x"}]},
                  open(os.path.join(root, N1.BASELINE), "w"))
        self.assertEqual(N1.main(["--update-baseline", "--root", root]), 1)

    def test_d3s_search_pass_outside_the_owner_file(self):
        # gate-15a-D3s fixtures: a SAVE MV / LUMAQ / LUMAC pass in a shader or in a non-owner header raw string hits;
        # the old comment wording and the owner file do not.
        owner = M + "motion/estimation/fallback/OutputDomainSearchGlsl.h"
        root = make_tree({
            "shaders/Fixture.glsl": "//!HOOK OUTPUT\n//!SAVE MV\nvoid hook(){}\n",
            M + "output/dither/Copy.h": 'const char* k = R"(\n//!SAVE LUMAQ\n//!DESC copy\n)";\n',
            "shaders/Comment.glsl": "/* full search within the block */\n//!SAVE SIGMA_DELTA_STATE\n",
            owner: 'const char* p = R"(\n//!SAVE LUMAQ\n)";\nconst char* q = R"(\n//!SAVE LUMAC\n//!SAVE MV\n)";\n',
        })
        hs = sorted(h["file"] for h in N1.scan(root) if h["site"] == "D3s")
        self.assertEqual(hs, sorted(["shaders/Fixture.glsl", M + "output/dither/Copy.h"]))

    def test_x8_owner_edge_excuses_only_its_row_and_product(self):
        # gate-15a-X8-row14-P2 fixtures: the producer row's P2 edge holds only with the computed-flow publish in the named file,
        # under the product's owner folder; it never excuses the row's other products or another row.
        prod = M + "motion/estimation/MotionAheadProducer.cpp"
        pub = "void R(){ slot->Publish(previousSequence, job.sequence, job.generation, flow); }"

        def cat(row_id=14, folder="VP-V/modules/motion/estimation/MotionAheadProducer", owner="motion/estimation"):
            return ('inline const std::vector<ProductRow>& ProductRows(){ static const std::vector<ProductRow> rows = {'
                    ' { kP2VectorPair, "' + owner + '", kExpectedVectorUnit, "NVOF producer (MotionAheadProducer)" } }; }\n'
                    'r.push_back(MakeRow(' + str(row_id) + ', "optical-flow producer", "' + folder + '", PathwayUnit::Input, 5, '
                    '{ kP1HalfLuma, kP2VectorPair }, own, "product.nvof_producer"));')

        def x8(files):
            return sorted(h["product"] for h in N1.scan(make_tree(files)) if h["site"] == "X8")
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(), prod: pub}), ["kP1HalfLuma"])   # P1 still governed
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(),
                             prod: "void R(){ slot->Publish(a, b, c, std::make_shared<Flow>()); }"}),
                         ["kP1HalfLuma", "kP2VectorPair"])                                              # empty publish only
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(), prod: "// " + pub}),
                         ["kP1HalfLuma", "kP2VectorPair"])                                              # writer in a comment
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(),
                             M + "motion/estimation/MotionAheadProducerNew.cpp": pub}),
                         ["kP1HalfLuma", "kP2VectorPair"])                                              # file renamed
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(row_id=13), prod: pub}),
                         ["kP1HalfLuma", "kP2VectorPair"])                                              # another row id
        self.assertEqual(x8({"src/VP-V/core/ProductCatalog.h": cat(owner="input/capture"), prod: pub}),
                         ["kP1HalfLuma", "kP2VectorPair"])                                              # not under the owner folder

    def test_x8_p2_read_through_set_external_flow(self):
        # gate-15a-X8-row13-P2 fixtures: SetExternalFlow( is a P2 read; using only the MotionAhead::Flow type is not.
        cat = ('r.push_back(MakeRow(13, "matcher / motion warp", "VP-V/modules/motion/estimation/matcher/DejudderWarp", '
               'PathwayUnit::Motion, 20, { kP2VectorPair }, own, "product.motion_warp"));')
        w = M + "motion/estimation/matcher/DejudderWarp.h"

        def x8(text):
            return [h for h in N1.scan(make_tree({"src/VP-V/core/ProductCatalog.h": cat, w: text})) if h["site"] == "X8"]
        self.assertFalse(x8("void SetExternalFlow(std::shared_ptr<const MotionAhead::Flow> flow);"))
        self.assertTrue(x8("std::shared_ptr<MotionAhead::Flow> own = std::make_shared<MotionAhead::Flow>();"))

    @staticmethod
    def _view_tree(row_id, prod, flag_kind, folder, files, note="n"):
        cat = ('r.push_back(MakeRow(' + str(row_id) + ', "row", "VP-V/modules/' + folder + '", PathwayUnit::Repair, 30, '
               '{ ' + prod + ' }, own, "product.x"));\n')
        if flag_kind:
            cat += ('inline const std::vector<ConsumerFlag>& ConsumerFlags(){ static const std::vector<ConsumerFlag> flags = {\n'
                    '  { uint16_t(kCatalogConsumerIdBase + ' + str(row_id) + '), ' + prod + ', FlagKind::' + flag_kind
                    + ', "D8", "' + note + '" },\n }; return flags; }\n')
        tree = {"src/VP-V/core/ProductCatalog.h": cat}
        tree.update({M + folder + "/" + k: v for k, v in files.items()})
        return [h for h in N1.scan(make_tree(tree)) if h["site"] == "X8"]

    def test_c7_p4_view_accessor_needs_a_view_flag(self):
        # gate-15c-X8-rows0-1-P4 fixtures: the call-site form is accepted only with a ViewIsActual / ExternalView flag of that
        # (row, product); NotRead, no flag or a flag of another row never excuse; the judge's own definition is not a call site.
        call = {"T.cpp": "auto s = VpDetailRestore::SceneRestartOf(params.sequence, params.sceneReader);"}
        self.assertFalse(self._view_tree(1, "kP4SourceStats", "ViewIsActual", "repair/texture_restore", call))
        self.assertFalse(self._view_tree(1, "kP4SourceStats", "ExternalView", "repair/texture_restore", call))
        self.assertTrue(self._view_tree(1, "kP4SourceStats", "NotRead", "repair/texture_restore", call))
        self.assertTrue(self._view_tree(1, "kP4SourceStats", None, "repair/texture_restore", call))
        self.assertTrue(self._view_tree(1, "kP4SourceStats", "ViewIsActual", "repair/texture_restore",
                                        {"SceneRestart.h": "inline SceneRestartAnswer SceneRestartOf(uint64_t sequence, F r);"
                                                           " bool p = store->PeekScene(sequence, scene);"}))
        self.assertTrue(self._view_tree(1, "kP4SourceStats", "ViewIsActual", "repair/texture_restore",
                                        {"T.cpp": "// SceneRestartOf(params.sequence, r);"}))   # a comment is not a call

    def test_c7_p13_view_accessor_only_in_the_note_file(self):
        # gate-15c-X8-row11-P13 fixtures: the broad pl_frame form is accepted only with the ViewIsActual flag AND in the file the
        # flag note names; the same signature in another member file, a NotRead flag or no flag leave the X8 hit.
        sig = "bool CflModule::Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& p, pl_frame& r);"
        note = "render-time source pl_frame (scaling/chroma_upscale/ChromaCflGpu.cpp CflModule::Apply)"
        f = "scaling/chroma_upscale"
        self.assertFalse(self._view_tree(11, "kP13SourceRing", "ViewIsActual", f, {"ChromaCflGpu.cpp": sig}, note))
        self.assertTrue(self._view_tree(11, "kP13SourceRing", "ViewIsActual", f, {"basic/BasicChromaGpu.cpp": sig}, note))
        self.assertTrue(self._view_tree(11, "kP13SourceRing", "NotRead", f, {"ChromaCflGpu.cpp": sig}, note))
        self.assertTrue(self._view_tree(11, "kP13SourceRing", None, f, {"ChromaCflGpu.cpp": sig}, note))
        self.assertTrue(self._view_tree(11, "kP13SourceRing", "ViewIsActual", f, {"ChromaCflGpu.cpp": sig}, "no file named"))

    def test_c7_p3_params_field_only_with_the_view_flag_in_the_note_file(self):
        # gate-15c-X8-row2-P3-r2 fixtures (a)-(d).
        use = {"VpDebander.cpp": "const bool haveField = params.field != nullptr;"}
        note = "live matcher field read at render (repair/deband/VpDebander.cpp Params.field)"
        f = "repair/deband"
        self.assertTrue(self._view_tree(2, "kP3AnalysisField", None, f, use, note))                          # (a) no flag
        self.assertTrue(self._view_tree(2, "kP3AnalysisField", "NotRead", f, use, note))                     # (b) NotRead
        self.assertTrue(self._view_tree(2, "kP3AnalysisField", "ViewIsActual", f, use,
                                        "live matcher field (repair/deband/Other.cpp)"))                     # (c) other file
        self.assertFalse(self._view_tree(2, "kP3AnalysisField", "ViewIsActual", f, use, note))               # (d)

    def test_d5_axis_fraction_shift_counts_like_the_literal(self):
        # CHK-SHIFT-AXISFRAC: `>> kAxisFractionBits` (= 6) is the same producer decode as `>> 6`
        vfa = M + "input/source_analysis/VpFrameAnalysis.cpp"
        for line in ("v = plane[x] >> kAxisFractionBits;", "v = plane[x] >> Vpv::AnalysisDomain::kAxisFractionBits;",
                     "v = plane[x] >> 6;"):
            root = make_tree({vfa: line})
            self.assertEqual([h["site"] for h in N1.scan(root) if h["site"] == "D5"], ["D5"], line)
        root = make_tree({vfa: "v = plane[x] >> kAxisFractionBitsMax; w = plane[x] << kAxisFractionBits;"})
        self.assertFalse([h for h in N1.scan(root) if h["site"] == "D5"])

    def test_d1_and_x7_narrowed_planted_fixtures(self):
        # 15b A5: D1 catches m_prevGin / ema[7] (not scalar `double guard`); X7 catches `own grain split` (not CheckFit).
        tdm = M + "repair/temporal_detail/TemporalDetailModel.h"
        tdv2 = M + "repair/temporal_detail/v2/TdV2Gpu.cpp"
        cfl = M + "scaling/chroma_upscale/ChromaCflGpu.cpp"
        root = make_tree({
            tdm: "double guard = 1.0;\n",
            tdv2: "auto fit = GrainSplit::Gpu::CheckFit(s, w, h, b, sc, cu, 0, seq);\n",
        })
        self.assertFalse([h for h in N1.scan(root) if h["site"] in ("D1", "X7")])
        root2 = make_tree({
            tdm: "m_prevGin = 0.5;\nema[7] = 1.0;\n",
            tdv2: 'const char* s = "own grain split";\n',
            cfl: 'const char* s = "own grain split";\n',
        })
        hs = sorted((h["site"], h["file"]) for h in N1.scan(root2) if h["site"].startswith(("D1", "X7")))
        self.assertEqual(hs, [("D1", tdm), ("D1", tdm), ("X7", tdv2), ("X7", cfl)])

    def test_x3_x5_x6_planted_fixtures(self):
        # W4-4: planted fixtures prove X3 (TR/DP STATS_BODY), X5 (AdaptiveDownscale MEASURE_BODY), X6 (flat-block test) stay active.
        root = make_tree({
            M + "repair/texture_restore/TextureRestore.cpp": "const char* STATS_BODY = \"x\";\n",
            M + "scaling/output/AdaptiveDownscale.cpp": "const char* MEASURE_BODY = \"x\";\n",
            M + "input/source_analysis/SourceResolutionDetector.cpp": "if (hi - lo <= flat) {}\n",
        })
        self.assertEqual({h["site"] for h in N1.scan(root)}, {"X3", "X5", "X6"})

    def test_oracle_non_test_caller_is_violation(self):
        # 15b A5 (WAIVER-15B-A5): calling any listed CPU reference oracle from a non-test prod file MUST fail with C-oracle;
        # the oracle's own definition inside its own file does not trigger rule c.
        re_h = M + "input/source_analysis/regions/RegionEvidence.h"
        td_h = M + "repair/temporal_detail/TemporalDetailModel.h"
        cfl_h = M + "scaling/chroma_upscale/ChromaCfl.h"
        gs_h = M + "repair/grain_split/GrainSplit.h"
        clean = make_tree({
            re_h: "inline GrainProduct ComputeGrain(const Plane& luma) { g.split = GrainSplit::Compute(luma, 1.0, 16); return g; }\n",
            td_h: "inline Analysis Analyse(const Plane& y) { auto sp = GrainSplit::Compute(y, 1.0, 16); return {}; }\n",
            cfl_h: "inline Result Upsample(const Plane& y) { auto yc = GrainSplit::Compute(y, 1.0, 16); return {}; }\n",
            gs_h: "inline Plane V3Half(const Plane& y) { o = HalfLuma::MeanF(a, b, c, d); return o; }\n",
        })
        self.assertFalse([h for h in N1.scan(clean) if h["rule"] == "c"])
        caller = M + "repair/deband/StrayCaller.cpp"
        for call in ("auto g = RegionEvidence::ComputeGrain(y, rc, 16);",
                     "auto a = TemporalDetail::Detail::Analyse(y, 1.0, 16);",
                     "auto r = ChromaUpscale::Upsample(y, cb, cr);",
                     "auto h = GrainSplit::V3Half(y);"):
            bad = make_tree({caller: call + "\n"})
            cs = [h for h in N1.scan(bad) if h["rule"] == "c" and h["site"] == "C-oracle"]
            self.assertEqual([h["file"] for h in cs], [caller], call)

    def test_rule_b_entry_in_baseline_fails_strict(self):
        # 15d J4 (WAIVER-JPROD-N1B): --strict MUST fail unconditionally if ANY b| entry exists in private_copies_baseline.json.
        base = {"entries": [{"key": "b|X8|src/VP-V/modules/repair/x#kP10GrainSplit", "rule": "b",
                             "site": "X8", "max_hits": 1, "reason": "r", "refs": "x"}]}
        viol, _ = N1.compare([], base)
        self.assertTrue(any(v.startswith("RULE-B-BASELINE") for v in viol), viol)
        root = make_tree({M + "repair/x/A.cpp": "int ok = 1;\n"})
        os.makedirs(os.path.join(root, "tools"), exist_ok=True)
        with open(os.path.join(root, N1.BASELINE), "w", encoding="utf-8") as fh:
            json.dump(base, fh)
        self.assertEqual(N1.main(["--strict", "--root", root]), 1)

    def test_rule_d_capture_passes_and_output_fails(self):
        # 15d J1 (WAIVER-JPROD-CHK): RegisterOwnerFill in modules/input/capture/ passes rule d, while in modules/output/ it fails.
        cat = ('inline const std::vector<ProductRow>& ProductRows(){ static const std::vector<ProductRow> rows = {'
               ' { kP13SourceRing, "input/capture (queue + early upload)", 0, "" } }; }')
        reg = "dispatcher->RegisterOwnerFill(kP13SourceRing, fill);\n"
        root = make_tree({
            "src/VP-V/core/ProductCatalog.h": cat,
            M + "input/capture/EarlyUpload.cpp": reg,
            M + "output/dither/BadRegister.cpp": reg,
        })
        ds = [h["file"] for h in N1.scan(root) if h["rule"] == "d"]
        self.assertEqual(ds, [M + "output/dither/BadRegister.cpp"])

    def test_bad_root_is_exit_2(self):
        self.assertEqual(N1.main(["--root", tempfile.mkdtemp()]), 2)


class TestCopies(unittest.TestCase):
    """Rule t (W6 fix B2, coordinator 11-29): copies of Bill's test helpers in VP-V tests folders must be declared."""

    BILL = "src/VideoProcessor-ConfigTests/ConfigEditorWindowTests.cpp"
    VPV = M + "control/config/tests/VpvConfigTests.cpp"
    HELPER = ("static QByteArray readBytes(const QString& path)\n{\n    QFile file(path);\n"
              "    if (!file.open(QIODevice::ReadOnly)) return QByteArray();\n    return file.readAll();\n}\n")

    def tree(self, declared=None, vpv_text=None):
        files = {self.BILL: "// Bill\n" + self.HELPER + "void BillTest() { readBytes(\"x\"); }\n",
                 self.VPV: vpv_text if vpv_text is not None else "// VP-V\n" + self.HELPER,
                 M + "control/config/ConfigProd.cpp": self.HELPER}   # production files are not rule t's scope
        root = make_tree(files)
        if declared is not None:
            os.makedirs(os.path.join(root, "tools"), exist_ok=True)
            with open(os.path.join(root, N1.DECLARED), "w", encoding="utf-8") as fh:
                json.dump({"declared": declared}, fh)
        return root

    def entry(self, **over):
        e = {"file": self.VPV, "symbol": "readBytes", "origin": self.BILL + ":2 readBytes", "reason": "pure move",
             "decision": "owner 11-29"}
        e.update(over)
        return e

    def test_undeclared_copy_fails_strict(self):
        root = self.tree()
        hits = N1.scan_test_copies(root)
        self.assertEqual([(h["file"], h["symbol"]) for h in hits], [(self.VPV, "readBytes")])
        self.assertEqual(N1.main(["--strict", "--root", root]), 1)

    def test_declared_copy_passes(self):
        root = self.tree([self.entry()])
        self.assertEqual(N1.compare_test_copies(N1.scan_test_copies(root), N1.load_declared(root))[0], [])
        self.assertEqual(N1.main(["--strict", "--root", root]), 0)

    def test_removing_the_declaration_turns_it_red(self):
        # Mutation: the same tree with the entry deleted (or its symbol changed) fails again.
        self.assertEqual(N1.main(["--strict", "--root", self.tree([])]), 1)
        self.assertEqual(N1.main(["--strict", "--root", self.tree([self.entry(symbol="readByte")])]), 1)

    def test_declaration_needs_reason_and_decision(self):
        for field in ("file", "symbol", "origin", "reason", "decision"):
            for blank in ("", "   "):
                with self.subTest(field=field, blank=repr(blank)):
                    viol = N1.compare_test_copies([], {"declared": [self.entry(**{field: blank})]})[0]
                    self.assertTrue(any(v.startswith("DECLARED-INCOMPLETE") and v.endswith("lacks " + field) for v in viol), viol)
        # Origin with empty file path before ':' is also incomplete.
        viol = N1.compare_test_copies([], {"declared": [self.entry(origin=":2 readBytes")]})[0]
        self.assertTrue(any(v.startswith("DECLARED-INCOMPLETE") and v.endswith("lacks origin") for v in viol), viol)

    def test_duplicate_declaration_is_rejected(self):
        dup_exact = [self.entry(), self.entry()]
        viol = N1.compare_test_copies([], {"declared": dup_exact})[0]
        self.assertTrue(any(v.startswith("DECLARED-DUPLICATE") for v in viol), viol)
        self.assertEqual(N1.main(["--strict", "--root", self.tree(dup_exact)]), 1)
        # Same (file, symbol, origin_file) with a different origin line number is also a duplicate.
        dup_same_origin_file = [self.entry(), self.entry(origin=self.BILL + ":99 readBytes")]
        viol2 = N1.compare_test_copies([], {"declared": dup_same_origin_file})[0]
        self.assertTrue(any(v.startswith("DECLARED-DUPLICATE") for v in viol2), viol2)
        self.assertEqual(N1.main(["--strict", "--root", self.tree(dup_same_origin_file)]), 1)

    def test_origin_file_mismatch_is_rejected(self):
        wrong_origin = [self.entry(origin="src/VideoProcessor-Test/OtherBillTests.cpp:2 readBytes")]
        root = self.tree(wrong_origin)
        viol = N1.compare_test_copies(N1.scan_test_copies(root), N1.load_declared(root))[0]
        self.assertTrue(any(v.startswith("UNDECLARED-TEST-COPY") for v in viol), viol)
        self.assertEqual(N1.main(["--strict", "--root", root]), 1)
        # Matching origin file (even if the line number shifted) passes.
        shifted_line = [self.entry(origin=self.BILL + ":999 readBytes")]
        self.assertEqual(N1.main(["--strict", "--root", self.tree(shifted_line)]), 0)

    def test_declared_entry_without_a_copy_is_only_reported(self):
        # An entry for a branch that has not landed (TD A2's copies) does not fail; it is listed as not in this tree.
        viol, stale = N1.compare_test_copies([], {"declared": [self.entry()]})
        self.assertEqual(viol, [])
        self.assertEqual(len(stale), 1)

    def test_a_different_body_with_the_same_name_is_not_a_copy(self):
        own = ("// VP-V\nstatic QByteArray readBytes(const QString& p)\n{\n"
               "    return QByteArray::fromStdString(LoadAll(p).toStdString() + std::string(40, 'x'));\n}\n")
        self.assertEqual(N1.scan_test_copies(self.tree(vpv_text=own)), [])

    def test_a_near_identical_copy_is_a_copy(self):
        import difflib
        # Real non-whitespace token edit so SequenceMatcher ratio lies strictly in [T_SIMILARITY, 1.0).
        near = "// VP-V\n" + self.HELPER.replace("file", "fh")
        bill_body = N1.function_defs(self.HELPER)[0][1]
        near_body = N1.function_defs(near)[0][1]
        self.assertNotEqual(bill_body, near_body, "must exercise difflib, not exact-match fast path")
        ratio = difflib.SequenceMatcher(None, near_body, bill_body, autojunk=False).ratio()
        self.assertGreaterEqual(ratio, N1.T_SIMILARITY)
        self.assertLess(ratio, 1.0)
        hits = N1.scan_test_copies(self.tree(vpv_text=near))
        self.assertEqual(len(hits), 1)
        self.assertGreaterEqual(hits[0]["ratio"], N1.T_SIMILARITY)
        self.assertLess(hits[0]["ratio"], 1.0)
        # Negative control: a similar-looking body with ratio strictly below T_SIMILARITY (0.90) is not flagged.
        below = ("// VP-V\nstatic QByteArray readBytes(const QString& path)\n{\n"
                 "    QFile fh(path);\n"
                 "    if (!fh.open(QIODevice::ReadOnly | QIODevice::Text)) return {};\n"
                 "    return fh.readAll();\n}\n")
        below_body = N1.function_defs(below)[0][1]
        neg_ratio = difflib.SequenceMatcher(None, below_body, bill_body, autojunk=False).ratio()
        self.assertGreater(neg_ratio, 0.70)
        self.assertLess(neg_ratio, N1.T_SIMILARITY)
        self.assertEqual(N1.scan_test_copies(self.tree(vpv_text=below)), [])

    def test_raw_strings_and_char_literals_are_stripped(self):
        raw_and_chars = (
            'const char* kGlsl = R"GLSL(\n'
            'static QByteArray readBytes(const QString& path) {\n'
            '    QFile file(path);\n'
            '    if (!file.open(QIODevice::ReadOnly)) return QByteArray();\n'
            '    return file.readAll();\n'
            '{\n'
            ')GLSL";\n'
            "static int countBraces(char c) {\n"
            "    if (c == '{' || c == '}' || c == '\"') return 1'000'000;\n"
            "    return 0;\n"
            "}\n"
        )
        # A copy only inside a raw string must not trigger; braces in raw strings/char literals must not break parsing.
        self.assertEqual(N1.scan_test_copies(self.tree(vpv_text=raw_and_chars)), [])
        # A real copy placed after the raw string and char-literal function is still detected at its exact line number.
        with_copy = raw_and_chars + "\n" + self.HELPER
        expected_line = raw_and_chars.count("\n") + 2
        hits = N1.scan_test_copies(self.tree(vpv_text=with_copy))
        self.assertEqual(len(hits), 1)
        self.assertEqual(hits[0]["symbol"], "readBytes")
        self.assertEqual(hits[0]["line"], expected_line)

    def test_is_vpv_test_catches_tests_outside_tests_folder(self):
        outside = M + "repair/RepairStackOrderTests.cpp"
        self.assertTrue(N1._is_vpv_test(outside))
        self.assertTrue(N1._is_vpv_test(M + "repair/SingleTest.cpp"))
        self.assertFalse(N1._is_vpv_test(M + "control/config/ConfigProd.cpp"))
        root = make_tree({
            self.BILL: "// Bill\n" + self.HELPER,
            outside: "// VP-V test outside /tests/\n" + self.HELPER,
            M + "control/config/ConfigProd.cpp": self.HELPER,
        })
        hits = N1.scan_test_copies(root)
        self.assertEqual([(h["file"], h["symbol"]) for h in hits], [(outside, "readBytes")])
        self.assertEqual(N1.main(["--strict", "--root", root]), 1)

    def test_repo_registry_entries_are_complete(self):
        decl = N1.load_declared(REPO)
        entries = decl.get("declared")
        self.assertTrue(entries, "the declared-copies registry exists")
        for entry in entries:
            for field in ("file", "symbol", "origin", "reason", "decision"):
                self.assertTrue(str(entry.get(field, "")).strip(), f"missing {field} in {entry}")
        names = {d["symbol"] for d in entries}
        for sym in ("readBytes", "requireControl", "selectData", "MakeTemporaryConfigPath",
                    "SnapshotTestLog", "BuildOrFail", "Wide", "WriteFile"):
            self.assertIn(sym, names)
        self.assertEqual(N1.compare_test_copies([], decl)[0], [])


if __name__ == "__main__":
    unittest.main(verbosity=1)
