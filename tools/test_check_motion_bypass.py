# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
import contextlib
import importlib.util
import io
import os
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
spec = importlib.util.spec_from_file_location("check_motion_bypass", os.path.join(HERE, "check_motion_bypass.py"))
cmb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cmb)

SAD_KERNEL = """\
float best = 1e9;
for (int dy = -4; dy <= 4; ++dy)
    for (int dx = -4; dx <= 4; ++dx) {
        float s = 0.0;
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                s += abs(cur_luma[y * 16 + x] - prev_luma[(y + dy) * 20 + (x + dx)]);
        best = min(best, s);
    }
"""

# Files of the doc 85 rows marked "not motion" (spatial / hash / timing / shared products): none may hit.
NOT_MOTION_NAMES = ("PulldownDetector", "HalfLuma", "LaneGpuLightKernel", "DitherNeed", "Subtitle", "ChromaCfl",
                    "BasicChroma", "RenderAhead", "RepeatReuse", "AlphaCadence", "InterpolationTimeline",
                    "GrainCameraRefine", "RegionEvidence", "SceneDetector", "LedMeasurement", "SourceResolutionDetector",
                    "ActivePictureEvidence", "FieldRefineRef", "CameraGuidanceGpu")


def _w(root, rel, text):
    p = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", encoding="utf-8") as f:
        f.write(text)


def _run(root):
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = cmb.main(["--root", root])
    return rc, buf.getvalue()


class CheckMotionBypassTest(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.root = self.td.name

    def tearDown(self):
        self.td.cleanup()

    def test_clean_on_the_current_tree(self):
        rc, out = _run(ROOT)
        self.assertEqual(rc, 0, out)
        self.assertIn("0 new", out)

    def test_red_a_new_private_sad_search_outside_motion_fails(self):
        _w(self.root, "src/VideoProcessor-Lib/vprenderer/PrivateSearch.glsl", SAD_KERNEL)
        rc, out = _run(self.root)
        self.assertEqual(rc, 1, out)
        self.assertIn("NEW sad src/VideoProcessor-Lib/vprenderer/PrivateSearch.glsl", out)

    def test_red_other_private_estimators_fail(self):
        cases = {
            "src/VP-V/modules/repair/a/Nv.cpp": "auto s = new NvOpticalFlow::Engine(dev);\n",
            "src/VP-V/modules/repair/a/Nv2.cpp": "NvOFAPICreateInstance(NV_OF_API_VERSION, &api);\n",
            "src/VP-V/modules/repair/a/Hint.cpp": "auto e = std::make_unique<HintedEngine>(dev);\n",
            "src/VP-V/modules/repair/a/Bm.h": "double SearchSadBlock(const float* a, const float* b);\n",
            "src/VP-V/modules/repair/a/Bm2.h": "int BlockMatchPyramid(int levels);\n",
            "src/VP-V/modules/repair/a/Pc.cpp": "auto peak = PhaseCorrelate(a, b);\n",
            "src/VP-V/modules/repair/a/Fft.cpp": "auto cross_power = X * conj(Y);\n",
            "shaders/PrivateSad.hlsl": "float sad(float2 v) { return 0; }\n",
        }
        for rel, text in cases.items():
            with self.subTest(rel=rel):
                with tempfile.TemporaryDirectory() as td:
                    _w(td, rel, text)
                    rc, out = _run(td)
                    self.assertEqual(rc, 1, out)

    def test_an_engine_constant_is_not_a_session_but_an_engine_still_is(self):
        # Coordinator rule 9b (2026-11-08): NvOpticalFlow::Engine::Grid (a static constant) is not an NVOF session; the red cases stay red.
        _w(self.root, "src/VP-V/modules/repair/a/Const.h", "const int g = NvOpticalFlow::Engine::Grid;\nint h = NvOpticalFlow::Engine :: Grid;\n")
        rc, out = _run(self.root)
        self.assertEqual(rc, 0, out)
        for text in ("NvOpticalFlow::Engine engine;\n", "std::unique_ptr<NvOpticalFlow::Engine> e;\n", "NvOpticalFlow::HintedEngine h(dev);\n"):
            with self.subTest(text=text):
                with tempfile.TemporaryDirectory() as td:
                    _w(td, "src/VP-V/modules/repair/a/Red.cpp", text)
                    rc, out = _run(td)
                    self.assertEqual(rc, 1, out)

    def test_inside_motion_comments_tests_and_spatial_code_are_not_hits(self):
        _w(self.root, "src/VP-V/modules/motion/estimation/Own.glsl", SAD_KERNEL)
        _w(self.root, "src/VP-V/modules/repair/a/Prose.cpp", "// a BestShift or PhaseCorrelate in a comment\n/* NvOFInit(\n SearchSad */\n")
        _w(self.root, "src/VP-V/modules/repair/a/tests/T.cpp", SAD_KERNEL)
        _w(self.root, "src/VP-V/modules/repair/a/Spatial.cpp", "texture += std::abs(value - previous);\ndifference += std::abs(cells[i] - previousCells[i]);\n")
        rc, out = _run(self.root)
        self.assertEqual(rc, 0, out)

    def test_an_allow_listed_file_cannot_grow_a_second_search(self):
        entry = cmb.ALLOW[0]
        lines = "\n".join("double v%d = BestShift(a, b, 3);" % i for i in range(entry["max_hits"] + 1)) + "\n"
        _w(self.root, entry["file"], lines)
        rc, out = _run(self.root)
        self.assertEqual(rc, 1, out)
        self.assertIn("over the allowed ceiling", out)

    def test_red_second_nvof_session_inside_motion_fails(self):
        # S10J B-1: blanket motion/ exemption for NVOF session creation is lifted; a planted session fails.
        cases = {
            "src/VP-V/modules/motion/estimation/global_model/Rogue.cpp":
                "auto s = std::make_unique<NvOpticalFlow::Engine>();\n",
            "src/VP-V/modules/motion/estimation/RogueNew.cpp":
                "auto* s = new NvOpticalFlow::HintedEngine();\n",
            "src/VP-V/modules/motion/estimation/RogueVal.cpp":
                "NvOpticalFlow::Engine localEngine;\n",
            "src/VP-V/modules/motion/estimation/RogueApi.cpp":
                "NvOFAPICreateInstanceD3D11(NV_OF_API_VERSION, &api);\n",
        }
        for rel, text in cases.items():
            with self.subTest(rel=rel):
                with tempfile.TemporaryDirectory() as td:
                    _w(td, rel, text)
                    rc, out = _run(td)
                    self.assertEqual(rc, 1, out)
                    self.assertIn("NEW nvof_session", out)

        # Ceiling enforcement on the allowed in-motion session owners (MotionAheadProducer.cpp = 1, NvOpticalFlow.cpp = 1). CFA-4
        # (owner 2026-12-05, OD:1176): the long pair runs on the producer's ONE session; the HintedEngine rows are gone with its files.
        for entry in cmb.MOTION_NVOF_ALLOW:
            with self.subTest(file=entry["file"]):
                with tempfile.TemporaryDirectory() as td:
                    lines = "\n".join(
                        "auto e%d = std::make_unique<NvOpticalFlow::Engine>();" % i
                        for i in range(entry["max_hits"] + 1)
                    ) + "\n"
                    _w(td, entry["file"], lines)
                    rc, out = _run(td)
                    self.assertEqual(rc, 1, out)
                    self.assertIn("over the allowed ceiling", out)

        # Negative control: non-construction references inside motion/ (static constants, pointer decls, comments) still pass.
        _w(self.root, "src/VP-V/modules/motion/estimation/Ref.h",
           "std::unique_ptr<NvOpticalFlow::Engine> ptr;\n"
           "constexpr int g = NvOpticalFlow::Engine::Grid;\n"
           "// std::make_unique<NvOpticalFlow::Engine>()\n")
        rc, out = _run(self.root)
        self.assertEqual(rc, 0, out)

    def test_the_producer_keeps_one_nvof_construction_site_with_its_camera_sub_session(self):
        # P-NVOF-SPLIT bypass spec (owner decision 2026-12-05): the camera stream is a SUB-SESSION of the one motion source, created
        # through the producer's ONE engine factory. The ceiling stays 1, pinned literally here (the generic ceiling case above
        # follows whatever max_hits says, so a raised ceiling would pass it).
        rel = "src/VP-V/modules/motion/estimation/MotionAheadProducer.cpp"
        entry = [e for e in cmb.MOTION_NVOF_ALLOW if e["file"] == rel]
        self.assertEqual(len(entry), 1)
        self.assertEqual(entry[0]["max_hits"], 1, "the producer's NVOF construction ceiling stays 1")
        self.assertIn("camera sub-session", entry[0]["reason"])
        factory = ("std::unique_ptr<NvOpticalFlow::Engine> Producer::MakeEngine()\n"
                   "{\n    return std::make_unique<NvOpticalFlow::Engine>();\n}\n")
        # Red: the factory plus a SECOND construction site (the P-NVOF-SPLIT camera engine made directly) fails over the ceiling.
        with tempfile.TemporaryDirectory() as td:
            _w(td, rel, factory + "void Producer::OpenCamera()\n{\n    cameraEngine = std::make_unique<NvOpticalFlow::Engine>();\n}\n")
            rc, out = _run(td)
            self.assertEqual(rc, 1, out)
            self.assertIn("over the allowed ceiling", out)
        # Negative control: both sessions through the one factory (the route the spec asks for) pass.
        with tempfile.TemporaryDirectory() as td:
            _w(td, rel, factory + "void Producer::Open()\n{\n    engine = MakeEngine();\n    cameraEngine = MakeEngine();\n}\n")
            rc, out = _run(td)
            self.assertEqual(rc, 0, out)

    def test_allow_list_entries_are_documented_and_the_not_motion_rows_never_hit(self):
        self.assertEqual(len(cmb.ALLOW), 2)
        # CFA-4 (tests), derived: the two remaining NVOF session owners in motion/ are the producer (the ONE session, its camera
        # sub-session through the same factory) and the NvOpticalFlow::Engine wrapper's loader; the long-pair rows S10J-B1-2
        # (LongPairService.cpp) and S10J-B1-4 (NvOpticalFlowHinted.cpp) go with the second session (was 4).
        self.assertEqual(len(cmb.MOTION_NVOF_ALLOW), 2)
        self.assertEqual(sorted(e["row"] for e in cmb.MOTION_NVOF_ALLOW), ["S10J-B1-1", "S10J-B1-3"])
        self.assertEqual(sorted(e["file"].rsplit("/", 1)[-1] for e in cmb.MOTION_NVOF_ALLOW),
                         ["MotionAheadProducer.cpp", "NvOpticalFlow.cpp"])
        for e in cmb.ALLOW + cmb.MOTION_NVOF_ALLOW:
            for key in ("file", "patterns", "max_hits", "row", "reason"):
                self.assertTrue(e.get(key), (e, key))
            self.assertTrue(os.path.isfile(os.path.join(ROOT, *e["file"].split("/"))), e["file"])
            self.assertGreater(len(e["reason"]), 40)
        hits = cmb.scan(ROOT)
        for h in hits:
            self.assertFalse(any(n in h["file"] for n in NOT_MOTION_NAMES), h)
        new, used, stale = cmb.evaluate(hits)
        self.assertEqual(new, [])
        self.assertEqual(stale, [], "an allow-list entry without a hit can be deleted")


if __name__ == "__main__":
    unittest.main()
