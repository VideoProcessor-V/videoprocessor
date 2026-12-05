# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
import contextlib
import importlib.util
import io
import json
import os
import re
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
spec = importlib.util.spec_from_file_location(
    "check_shared_units", os.path.join(HERE, "check_shared_units.py"))
csu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(csu)


def _w(root, rel, text):
    p = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", encoding="utf-8") as f:
        f.write(text)


def _run(argv):
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = csu.main(argv)
    return rc, buf.getvalue()


def _unit(result, uid):
    return next(c for c in result["computations"] if c["id"] == uid)


class CheckSharedUnitsTest(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.root = self.td.name
        _w(self.root, "src/VP-V/modules/repair/grain_split/Own.h",
           "void a();\ngaussian_blur(x);\n")
        _w(self.root, "src/VP-V/modules/repair/grain_split/shared/BandFromBase.h",
           "gaussian_blur(shared);\n")
        _w(self.root, "src/VP-V/modules/repair/other/Dup.h",
           "int x;\n\ngaussian_blur(y);\nauto h = half_luma;\n")
        _w(self.root, "src/VP-V/modules/repair/tests/T.cpp",
           "gaussian_blur(z);\n")

    def tearDown(self):
        self.td.cleanup()

    def test_scan(self):
        r = csu.scan(self.root)
        g = _unit(r, "U2")
        self.assertEqual([(h["file"], h["line"]) for h in g["hits"]],
                         [("src/VP-V/modules/repair/other/Dup.h", 3)])
        self.assertEqual(g["inside_owner"], 2)
        h = _unit(r, "U3")
        self.assertEqual(h["hits"][0]["line"], 4)
        files = {x["file"] for c in r["computations"] for x in c["hits"]}
        self.assertFalse(any("/tests/" in f for f in files))
        self.assertFalse(any("grain_split" in f for f in files))

    def test_every_unit_registered(self):
        ids = [e["id"] for e in csu.REGISTRY]
        self.assertEqual(sorted(ids, key=lambda u: int(u[1:])),
                         ["U%d" % i for i in range(1, 17)] + ["U18", "U19", "U20", "U21", "U22", "U23", "U24", "U25", "U26", "U27", "U28"])
        self.assertNotIn("U17", ids)   # U17 was never defined: reserved, unused (refs/126 s2)   # U21: SID source geometry; U22: SK-W must-land check 2 (one motion engine instance); U27: near-dup D5 bicubic

    # SW-COREMISC item 5 (FS-7): core/Radix2Fft.h is shared unit U28 (radix2_fft), the ONE radix-2 FFT that replaced four private
    # copies in the SID chain. Registered with its owner stem: the owner's own lines are inside the owner, a private copy of the same
    # code elsewhere (the namespace renamed, as the four copies were) is a duplicate, and the real callers' forms (copied from
    # ChainChromaEstimator.h / ChainResidualSpectrum.h) are no duplicate. Checked on the REAL owner header, whatever signatures the
    # registry uses.
    def test_u28_radix2_fft_owner_private_copy_and_consumers(self):
        entry = next((e for e in csu.REGISTRY if e["id"] == "U28"), None)
        self.assertIsNotNone(entry, "U28 radix2_fft is registered")
        self.assertEqual(entry["name"], "radix2_fft")
        owners = entry["owning_unit"] if isinstance(entry["owning_unit"], list) else [entry["owning_unit"]]
        self.assertTrue(any(csu._inside("src/VP-V/core/Radix2Fft.h", o) for o in owners), owners)
        with open(os.path.join(ROOT, "src", "VP-V", "core", "Radix2Fft.h"), "r", encoding="utf-8") as f:
            owner_text = f.read()
        copy = "src/VP-V/modules/input/source_analysis/identity/chain/PrivateFft.h"
        user = "src/VP-V/modules/input/source_analysis/identity/chain/FftUser.h"
        user_lines = [
            "#include <VP-V/core/Radix2Fft.h>",
            "VpCore::Radix2Fft::BuildBitReverse(n, fftBitRev.data());",
            "VpCore::Radix2Fft::BuildStageTwiddles(n, fftTwRe.data(), fftTwIm.data());",
            "VpCore::Radix2Fft::Plan tw;",
            "tw.Ensure(static_cast<size_t>(outFftN));",
            "VpCore::Radix2Fft::WindowedSegmentSpectrum(line + start, winLen, win.data(), re.size(), tw.bitRev.data(), tw.twRe.data(),",
            "VpCore::Radix2Fft::AccumulatePower(re.data(), im.data(), 0, half, half, true, outPsd.data());",
        ]
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/core/Radix2Fft.h", owner_text)
            _w(r, copy, owner_text.replace("Radix2Fft", "PrivateFft"))
            _w(r, user, "\n".join(user_lines) + "\n")
            u = _unit(csu.scan(r, baseline={"units": {}}), "U28")
        self.assertGreater(u["inside_owner"], 0, "the owner's own code matches its signatures")
        self.assertFalse([h for h in u["hits"] if h["file"] == "src/VP-V/core/Radix2Fft.h"], "the owner is never an outside hit")
        self.assertGreater(len([h for h in u["hits"] if h["file"] == copy and h["role"] == "duplicate"]), 0,
                           "a private copy of the FFT is a duplicate")
        self.assertFalse([h for h in u["hits"] if h["file"] == user and h["role"] == "duplicate"],
                         "the callers' use of the shared unit is no duplicate")

    def test_sid_call_sites_name_the_fft_unit_u28(self):
        # FS-7: nine SID call-site comments named the FFT unit U27 (U27 is bicubic_catmull_rom); every line that names
        # core/Radix2Fft.h together with a unit id names U28.
        chain = os.path.join(ROOT, "src", "VP-V", "modules", "input", "source_analysis", "identity", "chain")
        unit_id = re.compile(r"\bU\d+\b")
        bad = []
        seen = 0
        for name in ("ChainChromaEstimator.h", "ChainResidualSpectrum.h", "InterlacedForensics.h", "NeuralSrWitness.h"):
            with open(os.path.join(chain, name), "r", encoding="utf-8", errors="replace") as f:
                for i, line in enumerate(f, 1):
                    ids = unit_id.findall(line)
                    if "Radix2Fft.h" in line and ids:
                        seen += 1
                        if ids != ["U28"]:
                            bad.append("%s:%d %s" % (name, i, line.strip()))
        self.assertGreater(seen, 0, "the call sites name the unit")
        self.assertEqual(bad, [])

    def test_default_run_exits_zero_even_with_duplicates(self):
        rc, out = _run(["--root", self.root])
        self.assertEqual(rc, 0)
        self.assertIn("Total duplicates", out)
        rc, out = _run(["--json", "--root", self.root])
        self.assertEqual(rc, 0)
        d = json.loads(out)
        self.assertEqual(d["total_outside"], 2)

    # ---- roles --------------------------------------------------------------------------------
    def test_roles(self):
        _w(self.root, "src/VP-V/modules/repair/c/Cons.h",
           "double h = VpUnit::BandFromBase::HalfSigma(s);\n")
        _w(self.root, "src/VP-V/core/ProductCatalog.h", "gaussian_blur(decl);\n")
        _w(self.root, "src/VP-V/modules/repair/c/Cmt.h", "// gaussian_blur is described here\n")
        _w(self.root, "src/VP-V/modules/drive/led_x/Led.cpp", "gaussian_blur(led);\n")
        _w(self.root, "src/VideoProcessor-Lib/vprenderer/BillFile.h", "gaussian_blur(bill);\n")
        _w(self.root, "src/VideoProcessor-Lib/vprenderer/VpOwn.h", "gaussian_blur(vpown);\n")
        r = csu.scan(self.root, baseline={"units": {}})
        role = {h["file"].rsplit("/", 1)[-1]: h["role"] for h in _unit(r, "U2")["hits"]}
        self.assertEqual(role["Cons.h"], "consumer")
        self.assertEqual(role["ProductCatalog.h"], "declaration")
        self.assertEqual(role["Cmt.h"], "declaration")
        self.assertEqual(role["Led.cpp"], "output_domain")
        self.assertEqual(role["BillFile.h"], "bill")
        self.assertEqual(role["VpOwn.h"], "duplicate")
        self.assertEqual(role["Dup.h"], "duplicate")
        self.assertEqual(_unit(r, "U2")["duplicates"], 2)
        self.assertEqual(r["total_by_role"]["bill"], 1)

    def test_known_false_positive_and_residual(self):
        base = {"units": {"U2": {"blocking": True, "baseline_duplicates": 1, "known_false_positive": [
            {"file": "src/VP-V/modules/repair/other/Dup.h", "pattern": "gaussian_blur",
             "reason": "test fp"}]}}}
        r = csu.scan(self.root, baseline=base)
        u = _unit(r, "U2")
        self.assertEqual(u["roles"]["known_false_positive"], 1)
        self.assertEqual(u["duplicates"], 0)
        self.assertEqual(u["hits"][0]["reason"], "test fp")
        base["units"]["U2"]["known_false_positive"][0]["kind"] = "residual"
        u = _unit(csu.scan(self.root, baseline=base), "U2")
        self.assertEqual(u["duplicates"], 1)
        self.assertEqual(u["hits"][0]["reason"], "test fp")

    def test_widened_signatures_find_real_duplicate_forms(self):
        _w(self.root, "src/VP-V/modules/repair/w/K.h",
           "sum += std::exp(-0.5 * k * k / (s * s));\n"
           "int r = (int)std::ceil(3.0 * sigma);\n"
           "double v = GAUSS_R;\n"
           "double hs = HalfSigma(s);\n"
           "#include <VP-V/modules/repair/grain_split/GrainSplit.h>\n"
           "float w = gp_w(i);\n"
           "float l = laplacian(x);\n"
           "dst[x] = (a + b + c + d + 2u) >> 2;\n"
           "dst[x] = min(255u, sum >> 4);\n")
        r = csu.scan(self.root, baseline={"units": {}})
        lines2 = {h["line"] for h in _unit(r, "U2")["hits"] if h["file"].endswith("K.h")}
        self.assertTrue({1, 2, 3, 4, 5, 6} <= lines2, lines2)
        self.assertIn(7, {h["line"] for h in _unit(r, "U5")["hits"]})
        lines3 = {h["line"] for h in _unit(r, "U3")["hits"] if h["file"].endswith("K.h")}
        self.assertTrue({8, 9} <= lines3, lines3)

    def test_u15_field_refine_signatures(self):
        # DMVR / BDOF / error surface match anywhere, PROF only as a word: a code line outside the owner is a duplicate; a comment-only line (the W1-RES "BDOF/PROF offsets dropped"
        # notes), the owner's own files, a word that merely contains the letters, and the accessor are not.
        _w(self.root, "src/VP-V/modules/motion/other/Dmvr.h", "float e = DMVR_cost(x);\nfloat s = errorSurface[i];\n")
        _w(self.root, "src/VP-V/modules/motion/other/Cmt.h", "// the per-pixel BDOF/PROF offsets are dropped (doc 72)\n")
        _w(self.root, "src/VP-V/modules/motion/other/Word.h", "int profile = 1; int professional = 2;\n")
        _w(self.root, "src/VP-V/modules/motion/other/Cons.h", "auto r = vpu_field_refine_offsets(x);\n")
        _w(self.root, "src/VP-V/modules/motion/estimation/refine/Own.h", "float bdof = 1;\n")
        u = _unit(csu.scan(self.root, baseline={"units": {}}), "U15")
        got = {(h["file"].rsplit("/", 1)[-1], h["role"]) for h in u["hits"]}
        self.assertIn(("Dmvr.h", "duplicate"), got)
        self.assertIn(("Cmt.h", "declaration"), got)
        self.assertEqual(sorted(h["line"] for h in u["hits"] if h["file"].endswith("Dmvr.h")), [1, 2])
        self.assertFalse(any(f in ("Word.h", "Cons.h", "Own.h") for f, _ in got), got)
        self.assertEqual(u["duplicates"], 2)
        self.assertEqual(u["inside_owner"], 1)

    def test_u22_motion_engine_instance_signatures(self):
        # SK-W must-land check 2: an NVOF engine instantiated, held by value or aliased, or a VectorStore<...> created, outside motion/estimation is a
        # second engine / a second vector store. Each of these forms is a duplicate outside the owner; the same lines inside the owner, the engine's
        # own static helpers (Engine::InputFormat), a pointer or reference to an engine and a comment-only line are not.
        _w(self.root, "src/VP-V/modules/motion/other/New.h", "auto* e = new NvOpticalFlow::Engine();\n")
        _w(self.root, "src/VP-V/modules/motion/other/Make.h", "auto a = std::make_unique<NvOpticalFlow::Engine>();\nauto b = std::make_shared<NvOpticalFlow::HintedEngine>();\n")
        _w(self.root, "src/VP-V/modules/motion/other/Value.h", "NvOpticalFlow::Engine engine;\nvoid F() { NvOpticalFlow::HintedEngine local; }\n")
        _w(self.root, "src/VP-V/modules/motion/other/Alias.h", "using Eng = NvOpticalFlow::Engine;\ntypedef NvOpticalFlow::Engine Eng2;\n")
        _w(self.root, "src/VP-V/modules/motion/other/Store.h", "VectorStore<int> s{ 4 };\nusing Fields = VpMotion::VectorStore<int>;\n")
        _w(self.root, "src/VP-V/modules/motion/other/Ok.h", "auto f = NvOpticalFlow::Engine::InputFormat();\nNvOpticalFlow::Engine* p = nullptr;\nconst NvOpticalFlow::Engine& r = *p;\n// new NvOpticalFlow::Engine in a comment\n")
        _w(self.root, "src/VP-V/modules/motion/estimation/Own.h", "NvOpticalFlow::Engine engine;\nVectorStore<int> s;\n")
        u = _unit(csu.scan(self.root, baseline={"units": {}}), "U22")
        by_file = {}
        for h in u["hits"]:
            by_file.setdefault(h["file"].rsplit("/", 1)[-1], []).append((h["line"], h["role"]))
        self.assertEqual(by_file["New.h"], [(1, "duplicate")])
        self.assertEqual(by_file["Make.h"], [(1, "duplicate"), (2, "duplicate")])
        self.assertEqual(by_file["Value.h"], [(1, "duplicate"), (2, "duplicate")])
        self.assertEqual(by_file["Alias.h"], [(1, "duplicate"), (2, "duplicate")])
        self.assertEqual(by_file["Store.h"], [(1, "duplicate"), (2, "duplicate")])
        self.assertEqual(by_file["Ok.h"], [(4, "declaration")], by_file)
        self.assertNotIn("Own.h", by_file)
        self.assertEqual(u["duplicates"], 9)
        self.assertEqual(u["inside_owner"], 2)

    def test_u22_second_p2_slot_and_hand_made_session_counts(self):
        # SK-MV: a second P2 slot (the one store of the NVOF pairs) and Sessions::Opened / Closed calls outside the owning folder are duplicates;
        # a shared_ptr or reference to the slot (a view holder) and the same lines inside the owner are not.
        _w(self.root, "src/VP-V/modules/motion/other/Slot.h",
           "auto s = std::make_shared<VpMotion::P2Slot>(16);\nVpMotion::P2Slot own;\nstd::shared_ptr<VpMotion::P2Slot> ok;\nVpMotion::P2Slot& r = *ok;\n")
        _w(self.root, "src/VP-V/modules/motion/other/Count.h", "NvOpticalFlow::Sessions::Opened(NvOpticalFlow::SessionKind::Engine, 1);\nSessions::Closed(k, a);\n")
        _w(self.root, "src/VP-V/modules/motion/estimation/OwnSlot.h", "VpMotion::P2Slot own;\nSessions::Opened(k, a);\n")
        u = _unit(csu.scan(self.root, baseline={"units": {}}), "U22")
        by_file = {}
        for h in u["hits"]:
            by_file.setdefault(h["file"].rsplit("/", 1)[-1], []).append((h["line"], h["role"]))
        self.assertEqual(by_file["Slot.h"], [(1, "duplicate"), (2, "duplicate")], by_file)
        self.assertEqual(by_file["Count.h"], [(1, "duplicate"), (2, "duplicate")], by_file)
        self.assertNotIn("OwnSlot.h", by_file)

    def test_u22_by_value_parameters_and_using_namespace_forms(self):
        # A by-value parameter (an engine copied or moved into a function), `using namespace NvOpticalFlow;` (a bare Engine is then the same type)
        # and a using-declaration are duplicates outside the owner; a reference or pointer parameter is not.
        _w(self.root, "src/VP-V/modules/motion/other/Param.h",
           "void A(NvOpticalFlow::Engine e);\nvoid B(int x, NvOpticalFlow::HintedEngine e, int y);\nvoid C(NvOpticalFlow::Engine& r);\nvoid D(NvOpticalFlow::Engine* p);\n")
        _w(self.root, "src/VP-V/modules/motion/other/Using.h",
           "using namespace NvOpticalFlow;\nusing namespace VpMotion::NvOpticalFlow;\nusing NvOpticalFlow::Engine;\nusing NvOpticalFlow::HintedEngine;\n")
        _w(self.root, "src/VP-V/modules/motion/estimation/OwnUsing.h", "using namespace NvOpticalFlow;\nvoid A(NvOpticalFlow::Engine e);\n")
        u = _unit(csu.scan(self.root, baseline={"units": {}}), "U22")
        by_file = {}
        for h in u["hits"]:
            by_file.setdefault(h["file"].rsplit("/", 1)[-1], []).append((h["line"], h["role"]))
        self.assertEqual(by_file["Param.h"], [(1, "duplicate"), (2, "duplicate")], by_file)
        self.assertEqual(by_file["Using.h"], [(1, "duplicate"), (2, "duplicate"), (3, "duplicate"), (4, "duplicate")], by_file)
        self.assertNotIn("OwnUsing.h", by_file)

    def test_scene_facts_reads_no_validity_source(self):
        # Coordinator ruling 2026-11-08: scene EVENTS (cut / fade / flash) are scene facts, classified from P4 through ClassifyEvents; SceneFactsOf
        # must NOT read VpIndicator::TemporalValid or any other validity source. Vector validity comes ONLY from the P5a MotionValidity facade.
        path = os.path.join(ROOT, "src", "VP-V", "modules", "control", "skeleton", "SkeletonModule.cpp")
        with open(path, encoding="utf-8") as f:
            text = f.read()
        # U7-accuracy (WAIVER-U7ACC-SCENE-FACTS): SceneFactsOf delegates to SceneFactsFor (the body, shared with the seal's FillScene), whose
        # sequence verdict comes from SceneVerdictLocked; all three bodies are held to the same rule.
        def body_of(signature):
            start = text.find(signature)
            self.assertGreaterEqual(start, 0, signature + " not found")
            open_at = text.find("{", start)
            depth, i = 0, open_at
            while i < len(text):
                if text[i] == "{":
                    depth += 1
                elif text[i] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            body = text[open_at:i]
            return "\n".join(l for l in body.splitlines() if not l.strip().startswith("//"))
        bodies = {name: body_of(sig) for name, sig in (
            ("SceneFactsOf", "bool SkeletonModule::SceneFactsOf("),
            ("SceneFactsFor", "bool SceneFactsFor(HostState& st"),
            ("SceneVerdictLocked", "SceneVerdictLocked(HostState& st"))}
        for name, code in bodies.items():
            for forbidden in ("TemporalValid", "Indicator", "Resync::", "StampOf", "seal.Current", "MotionValidity", "kFull", "kContinuity"):
                self.assertNotIn(forbidden, code, name + " reads a validity source: " + forbidden)
        self.assertIn("SceneFactsFor(", bodies["SceneFactsOf"])
        # The events are classified with NO full / continuity input: the literal call, so a validity argument cannot be slipped in.
        self.assertIn("ClassifyEvents(a, c, false, false)", bodies["SceneFactsFor"])

    # ---- strict + baseline --------------------------------------------------------------------
    def _baseline(self, blocking, n):
        _w(self.root, "tools/shared_units_baseline.json", json.dumps(
            {"schema": 1, "units": {"U2": {"blocking": blocking, "baseline_duplicates": n,
                                           "known_false_positive": []}}}))

    def test_strict_passes_at_baseline_and_fails_above(self):
        self._baseline(True, 1)
        rc, out = _run(["--strict", "--root", self.root])
        self.assertEqual(rc, 0)
        self.assertIn("STRICT: pass", out)
        self._baseline(True, 0)
        rc, out = _run(["--strict", "--root", self.root])
        self.assertEqual(rc, 1)
        self.assertIn("STRICT: FAIL U2 1 > baseline 0", out)

    def test_strict_ignores_non_blocking_units(self):
        self._baseline(False, 0)
        rc, _ = _run(["--strict", "--root", self.root])
        self.assertEqual(rc, 0)

    def test_write_baseline_records_and_refuses_to_raise_blocking(self):
        self._baseline(False, 0)
        rc, _ = _run(["--write-baseline", "--root", self.root])
        self.assertEqual(rc, 0)
        d = json.load(open(os.path.join(self.root, "tools", "shared_units_baseline.json")))
        self.assertEqual(d["units"]["U2"]["baseline_duplicates"], 1)
        self.assertFalse(d["units"]["U2"]["blocking"])
        self._baseline(True, 0)
        rc, out = _run(["--write-baseline", "--root", self.root])
        self.assertEqual(rc, 1)
        self.assertIn("refusing to raise", out)
        d = json.load(open(os.path.join(self.root, "tools", "shared_units_baseline.json")))
        self.assertEqual(d["units"]["U2"]["baseline_duplicates"], 0)

    def test_extensionless_owner_stem_owns_its_header(self):
        self.assertTrue(csu._inside("src/VP-V/core/OnePole.h", "src/VP-V/core/OnePole"))
        self.assertTrue(csu._inside("src/VP-V/core/OnePole", "src/VP-V/core/OnePole"))
        self.assertFalse(csu._inside("src/VP-V/core/OnePoleX.h", "src/VP-V/core/OnePole"))
        self.assertFalse(csu._inside("src/VP-V/core/Other.h", "src/VP-V/core/OnePole"))

    # ---- review fixes -------------------------------------------------------------------------
    def test_star_continuation_counts_only_inside_a_block_comment(self):
        _w(self.root, "src/VP-V/modules/repair/c/Star.h",
           """double a = 1;\n    * std::exp(-0.5 * x);\n/* note\n * std::exp(-0.5 * y)\n */\n// std::exp(-0.5 * z)\n""")
        r = csu.scan(self.root, baseline={"units": {}})
        role = {h["line"]: h["role"] for h in _unit(r, "U2")["hits"] if h["file"].endswith("Star.h")}
        self.assertEqual(role[2], "duplicate")
        self.assertEqual(role[4], "declaration")
        self.assertEqual(role[6], "declaration")

    def test_arg_parse_failure_exits_2_under_strict(self):
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(csu.main(["--strict", "--nonsense"]), 2)
            self.assertEqual(csu.main(["--nonsense"]), 0)

    def test_accessor_plus_private_signature_is_a_duplicate(self):
        _w(self.root, "src/VP-V/modules/repair/c/Mix.h",
           """double a = VpUnit::BandFromBase::Weight(1, 2.0, 3);\ndouble b = VpUnit::BandFromBase::Weight(1, 2.0, 3) + std::exp(-0.5 * k * k);\n""")
        r = csu.scan(self.root, baseline={"units": {}})
        role = {h["line"]: h["role"] for h in _unit(r, "U2")["hits"] if h["file"].endswith("Mix.h")}
        self.assertEqual(role.get(2), "duplicate")
        self.assertNotIn(1, role)   # line 1 has no private signature left once the accessor is removed (not even a hit)

    def test_u3_lane_api_calls_are_not_duplicates(self):
        # The owner's lane API (VpLaneProducts::HalfLuma*) and the P1 product id called outside the owner are consumers;
        # a private box average next to them is still a duplicate.
        _w(self.root, "src/VP-V/core/Lane.h",
           "auto n = VpLaneProducts::HalfLumaBytes(src);\n"
           "VpLaneProducts::HalfLumaRows(view, half, 0, h);\n"
           "return Read(lease, kP1HalfLuma, seq, VpLaneProducts::HalfLumaBytes(src));\n"
           "auto m = VpLaneProducts::HalfLumaBytes(src) + ((a + b + c + d + 2) >> 2);\n")
        r = csu.scan(self.root, baseline={"units": {}})
        role = {h["line"]: h["role"] for h in _unit(r, "U3")["hits"] if h["file"].endswith("Lane.h")}
        self.assertEqual(role.get(1), "consumer")
        self.assertEqual(role.get(2), "consumer")
        self.assertEqual(role.get(3), "consumer")
        self.assertEqual(role.get(4), "duplicate")

    def test_build_baseline_missing_value_and_unknown_keys(self):
        result = csu.scan(self.root, baseline={"units": {}})
        old = {"schema": 1, "note": "keep me", "units": {"U2": {"blocking": True, "known_false_positive": []}}}
        with self.assertRaises(ValueError):
            csu.build_baseline(result, old)   # blocking, no baseline_duplicates -> 0, and U2 has 1 duplicate
        old["units"]["U2"]["blocking"] = False
        new = csu.build_baseline(result, old)
        self.assertEqual(new["note"], "keep me")
        self.assertEqual(new["units"]["U2"]["baseline_duplicates"], 1)

    # ---- refs/126 B0 --------------------------------------------------------------------------
    def test_new_units_registered_with_signatures(self):
        _w(self.root, "src/VP-V/modules/repair/other/N.h",
           "auto b = blockiness;\nauto z = zncc(a);\nint q = dead_zone;\nauto c = ComposeField(a);\n")
        r = csu.scan(self.root)
        for uid, line in (("U13", 1), ("U16", 2), ("U18", 3), ("U14", 4)):
            self.assertIn(line, [h["line"] for h in _unit(r, uid)["hits"]], uid)

    def test_owner_exclude_makes_the_owner_scope_file_level(self):
        _w(self.root, "src/VP-V/modules/motion/estimation/Eng.cpp", "global_motion(a);\n")
        _w(self.root, "src/VP-V/modules/motion/estimation/matcher/DejudderWarp.cpp", "global_motion(b);\n")
        g = _unit(csu.scan(self.root), "U10")
        self.assertEqual([(h["file"].rsplit("/", 1)[-1], h["role"]) for h in g["hits"]],
                         [("DejudderWarp.cpp", "duplicate")])
        self.assertEqual(g["inside_owner"], 1)

    def test_cut_share_private_judge_is_a_u7_hit(self):
        _w(self.root, "src/VP-V/modules/repair/other/Cut.h", "constexpr double kCutShare = 0.5;\n")
        self.assertEqual(_unit(csu.scan(self.root), "U7")["duplicates"], 1)

    def test_confirmed_cut_status_text_is_a_known_false_positive_only_on_its_line(self):
        # WAIVER-GEM-W1-U7-T1: CompensationWhyName's "a confirmed scene cut" names a fact passed in (the scene product's verdict through
        # PairValidAt), it judges nothing. The repo baseline's anchor covers exactly that name-table line: a scene-cut computation in the
        # same file, or the literal with code after it, is still a duplicate.
        rel = "src/VP-V/modules/motion/estimation/DitherVectorSource.h"
        repo = next(e for e in csu.load_baseline(ROOT)["units"]["U7"]["known_false_positive"] if e["file"] == rel)
        self.assertTrue(repo["reason"].startswith("WAIVER-GEM-W1-U7-T1:"))
        u7 = next(u for u in csu.REGISTRY if u["id"] == "U7")
        with open(os.path.join(ROOT, *rel.split("/")), encoding="utf-8") as f:
            repo_hits = [l for l in f.read().splitlines() if any(s.search(l) for s in u7["signatures"])]
        self.assertTrue(repo_hits, "the status text is still in the repo file")
        for l in repo_hits:
            self.assertRegex(l, repo["pattern"], "every U7 hit of the repo file is the anchored status text")
        _w(self.root, "tools/shared_units_baseline.json", json.dumps(
            {"schema": 1, "units": {"U7": {"blocking": True, "baseline_duplicates": 0, "known_false_positive": [repo]}}}))
        _w(self.root, rel,
           "\t\tcase CompensationWhy::ConfirmedCut: return \"a confirmed scene cut\";\n"
           "\t\tconst bool sceneCut = histDiff > 0.5;\n"
           "\t\tcase CompensationWhy::ConfirmedCut: return \"a confirmed scene cut\"; if (scene_cut) x = 0;\n")
        hits = [(h["line"], h["role"]) for h in _unit(csu.scan(self.root), "U7")["hits"]]
        self.assertEqual(hits, [(1, "known_false_positive"), (2, "duplicate"), (3, "duplicate")])
        rc, out = _run(["--strict", "--root", self.root])
        self.assertEqual(rc, 1, out[-400:])

    def test_contract_lists_are_declarations(self):
        _w(self.root, "src/VP-V/modules/repair/temporal_detail/products/TdProductContracts.h", "block_stats\n")
        self.assertEqual(_unit(csu.scan(self.root), "U4")["duplicates"], 0)

    def test_case_label_lines_are_declarations_statements_are_not(self):
        # PREC2-S3A MUST 5: a line of case labels naming a catalog id is a declaration; a label followed by code is still scanned.
        _w(self.root, "src/VP-V/core/Classes.h",
           "    case kP7CameraFit: case kP11RegionBlockStats: case kCodingEvidence:\n"
           "    case kP11RegionBlockStats:   // the region block stats id\n"
           "    case kP11RegionBlockStats: return block_stats(x);\n"
           "    switch (id) { case kP11RegionBlockStats: block_mean(y); }\n")
        hits = [(h["line"], h["role"]) for h in _unit(csu.scan(self.root), "U4")["hits"]]
        self.assertEqual(hits, [(1, "declaration"), (2, "declaration"), (3, "duplicate"), (4, "duplicate")])

    def test_repo_known_false_positives_each_carry_a_reason(self):
        for uid, u in csu.load_baseline(ROOT)["units"].items():
            for k in u.get("known_false_positive", []):
                self.assertTrue(k.get("reason", "").strip(), "%s %s" % (uid, k.get("file")))

    # ---- the real repository ------------------------------------------------------------------
    # frozen floor (refs/126 B0, 2026-11-12): blocking units may only shrink from here
    FLOOR = {"U1": 20, "U2": 27, "U3": 19, "U4": 5, "U5": 1, "U6": 0, "U7": 6, "U10": 19, "U13": 0,
             "U14": 0, "U16": 0, "U18": 0, "U20": 0, "U23": 12, "U24": 73, "U25": 76, "U26": 25}
    RAISED_BY_B0 = {"U7": 6, "U10": 19}   # WAIVER-JOB1-U7 (X2 real copies, 0 -> 6, target 0 at B6, expires at B6); U10 13 -> 19 = X1 Dispatch lines un-suppressed (audit B0, target 0 at B6)

    def _reference_baseline(self):
        for ref in ("integ/batch1",):
            try:
                mb = subprocess.run(["git", "-C", ROOT, "merge-base", "HEAD", ref],
                                    capture_output=True, text=True, timeout=30)
                if mb.returncode != 0:
                    continue
                sh = subprocess.run(["git", "-C", ROOT, "show",
                                     mb.stdout.strip() + ":tools/shared_units_baseline.json"],
                                    capture_output=True, text=True, timeout=30)
                if sh.returncode == 0:
                    return json.loads(sh.stdout)["units"]
            except (OSError, subprocess.SubprocessError, ValueError):
                pass
        return None

    def test_repo_baseline_passes_strict_and_only_shrinks(self):
        rc, out = _run(["--strict", "--root", ROOT])
        self.assertEqual(rc, 0, out[-600:])
        cur = csu.load_baseline(ROOT)["units"]
        for uid, floor in self.FLOOR.items():
            self.assertTrue(cur[uid]["blocking"], "%s lost blocking" % uid)
            self.assertLessEqual(cur[uid]["baseline_duplicates"], floor, "baseline of %s rose" % uid)
        old = self._reference_baseline()   # the merge-base with integ/batch1 (absent file: floor table only)
        if old:
            for uid, o in old.items():
                if uid in cur and o.get("blocking"):
                    self.assertTrue(cur[uid]["blocking"], "%s lost blocking" % uid)
                    self.assertLessEqual(cur[uid]["baseline_duplicates"],
                                         max(o["baseline_duplicates"], self.RAISED_BY_B0.get(uid, 0), self.FLOOR.get(uid, 0) if uid in ("U2", "U3") else 0),   # U2/U3: patterns widened by WAIVER-SCHK-OWNER (near-dup survey), FLOOR is the new ceiling
                                         "baseline of %s rose" % uid)


class NearDupUnitPatternsTest(unittest.TestCase):
    """U23-U26 and the widened U2/U3 signatures (near-dup survey ND02/ND03/ND05/ND06/ND07)."""
    CASES = {"U23": "double a = 1.0 - std::exp(-dt / tau);", "U24": "auto s = 1.4826 * Median(v);",
             "U25": "float t = Smoothstep(a, b, x);", "U26": "float y = 0.2126f * r;",
             "U2": "constexpr double kSigmaFine = 1.0;", "U3": "uint32_t v = lq_tile_sum(x);"}

    def test_each_pattern_fires(self):
        reg = {u["id"]: u for u in csu.REGISTRY}
        for uid, line in self.CASES.items():
            self.assertTrue(any(r.search(line) for r in reg[uid]["signatures"]), uid)

    def test_u24_owner_calls_are_consumers_private_order_statistics_duplicates(self):
        # C6-2 U24: a RobustStats:: call is a consumer; a bare nth_element, a private Median or an inline 1.4826 stays a
        # duplicate, also on a line that also calls the owner. A vpu_median_upper call is a consumer (a signature since C8);
        # VP_MAD_TO_SIGMA and the include are no hit at all; the shaders header is part of the owner.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/c/Rs.cpp"
            _w(r, f, "double m = RobustStats::Median(v, RobustStats::MedianRule::Upper);\n"
                     "std::nth_element(v.begin(), v.begin() + n / 2, v.end());\n"
                     "double s = RobustStats::MadSigma(RobustStats::MadAboutOf(p, n, m));\n"
                     "double t = 1.4826 * Median(w);\n"
                     "double u = RobustStats::Median(v) + Median(w);\n"
                     "#include <VP-V/core/RobustStatsShaders.h>\n"
                     "vec2 med = vec2(vpu_median_upper(xs, nn), vpu_median_upper(ys, nn));\n"
                     "PutD(S_SIGMA, max(gMinScale, VP_MAD_TO_SIGMA * med));\n")
            _w(r, "src/VP-V/core/RobustStatsShaders.h", "static const double VP_MAD_TO_SIGMA = 1.4826L;\n")
            res = _unit(csu.scan(r, baseline={"units": {}}), "U24")
            role = {h["line"]: h["role"] for h in res["hits"] if h["file"] == f}
            self.assertEqual(role, {1: "consumer", 2: "duplicate", 3: "consumer", 4: "duplicate", 5: "duplicate",
                                    7: "consumer"})
            self.assertFalse([h for h in res["hits"] if h["file"].endswith("RobustStatsShaders.h")])
            self.assertEqual(res["inside_owner"], 1)

    def test_u24_size_half_idiom_and_pasted_gpu_median_definition_are_duplicates(self):
        # C6-2 C8 (review MUST-1, SHOULD-2): sorted[x.size() / 2] is a private Upper median; a vpu_median_ CALL is a
        # consumer, a `float vpu_median_...(` DEFINITION outside the owner is a pasted copy.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/c/Half.h"
            _w(r, f, "rec->grain = rms[rms.size() / 2];\n"
                     "auto m = s->v[s->v.size()/2u];\n"
                     "vec2 med = vec2(vpu_median_upper(xs, n), vpu_median_upper(ys, n));\n"
                     "float vpu_median_upper(float a[9], int n)\n"
                     "float m = vpu_median_upper(xs, n);\n"
                     "auto h = v[n / 2];\n"
                     "size_t k = v.size() / 2;\n")
            res = _unit(csu.scan(r, baseline={"units": {}}), "U24")
            role = {h["line"]: h["role"] for h in res["hits"] if h["file"] == f}
            self.assertEqual(role, {1: "duplicate", 2: "duplicate", 3: "consumer", 4: "duplicate", 5: "consumer"})

    def test_u24_floor_index_quantile_idiom_is_a_duplicate(self):
        # 102b U24-FLOORINDEX-QUANTILE-COPIES: sorted[size_t(q * (size() - 1))] (the two copies moved in C9, verbatim, and
        # the reversed operand order) is a private FloorIndex Quantile; the owner call is a consumer; a last-element or
        # 2-D index without the q * (size() - 1) product is no hit.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/c/Q.h"
            _w(r, f, "const auto at = [&](double q) { return sorted[static_cast<size_t>(q * static_cast<double>(sorted.size() - 1))]; };\n"
                     "const double thr = sorted[static_cast<size_t>(0.3 * static_cast<double>(sorted.size() - 1))];\n"
                     "double p = v[static_cast<size_t>((v.size() - 1) * q)];\n"
                     "const double t = RobustStats::Quantile(e, 0.3, RobustStats::RankRule::FloorIndex);\n"
                     "double last = v[v.size() - 1];\n"
                     "float f = px[static_cast<size_t>(y) * w + x];\n")
            res = _unit(csu.scan(r, baseline={"units": {}}), "U24")
            role = {h["line"]: h["role"] for h in res["hits"] if h["file"] == f}
            self.assertEqual(role, {1: "duplicate", 2: "duplicate", 3: "duplicate", 4: "consumer"})

    def test_u24_floor_index_quantile_with_a_local_count_is_a_duplicate(self):
        # C6-2 C11 (gate SHOULD-1): sorted[size_t(q * (n - 1))] with a local count, both operand orders and the
        # static_cast<double>(n - 1) form, is a private FloorIndex Quantile; 2-D indexes (a '+' in the index), a plain
        # last element and the owner call are not duplicates.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/c/Qn.h"
            _w(r, f, "const double p = s[static_cast<size_t>(0.9 * static_cast<double>(n - 1))];\n"
                     "auto v = t[size_t(q * (count - 1))];\n"
                     "auto w = t[size_t((m_n - 1) * q)];\n"
                     "subY = SubPel(costs[(by - 1) * n + bx], best, costs[(by + 1) * n + bx]);\n"
                     "const int64_t d = int64_t(half[size_t(y - 1) * hw_ + x]) - 2 * int64_t(s);\n"
                     "double last = v[n - 1];\n"
                     "const double t = RobustStats::Quantile(e, 0.9, RobustStats::RankRule::FloorIndex);\n")
            res = _unit(csu.scan(r, baseline={"units": {}}), "U24")
            role = {h["line"]: h["role"] for h in res["hits"] if h["file"] == f}
            self.assertEqual(role, {1: "duplicate", 2: "duplicate", 3: "duplicate", 7: "consumer"})

    def test_u26_owner_api_is_a_consumer_bare_weights_are_duplicates(self):
        # C6-3 K1: LumaCoeff::LumaOf( and the VP_LUMA_*_TEXT macros are consumers; a bare 0.2126 or a private LumaOf stays a
        # duplicate, also next to an accessor. OnePole::AlphaFor calls are not U23 hits at all.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/c/Luma.cpp"
            _w(r, f, "float y = LumaCoeff::LumaOf(r, g, b, kr, kb);\n"
                     "float w = 0.2126f * r;\n"
                     "\"float y = \" VP_LUMA_DOT_PARAM_GLSL_TEXT \";\"\n"
                     "float z = LumaCoeff::LumaOf(r, g, b, kr, kb) + 0.0722f * b;\n"
                     "inline float LumaOf(float r, float g, float b);\n"
                     "double a = OnePole::AlphaFor(dt, tau, OnePole::DtRule::AsGiven);\n")
            res = csu.scan(r, baseline={"units": {}})
            role = {h["line"]: h["role"] for h in _unit(res, "U26")["hits"] if h["file"] == f}
            self.assertEqual(role.get(1), "consumer")
            self.assertEqual(role.get(2), "duplicate")
            self.assertNotIn(3, role)   # the macro names carry no signature: not a hit
            self.assertEqual(role.get(4), "duplicate")
            self.assertEqual(role.get(5), "duplicate")
            self.assertFalse([h for h in _unit(res, "U23")["hits"] if h["file"] == f])


class RampAllowTest(unittest.TestCase):
    """C6-1 U25: RampMath:: calls are consumers; a bare or other-namespace Smoothstep/Clamp01 stays a duplicate."""
    def test_rampmath_calls_are_consumers_bare_calls_duplicates(self):
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/ramp_use/Use.cpp"
            _w(r, f, "double a = RampMath::Smoothstep(a, b, x);\n"
                     "double b = Smoothstep(a, b, x);\n"
                     "double c = RampMath::Smoothstep(a, b, x, RampMath::SmoothRule::Unguarded) * RampMath::Clamp01NanToZero(v);\n"
                     "double d = GrainSplit::Clamp01(v);\n"
                     "double e = RampMath::Ramp(v, lo, hi) + RampMath::Clamp01(w);\n")
            role = {h["line"]: h["role"] for h in _unit(csu.scan(r, baseline={"units": {}}), "U25")["hits"]}
            self.assertEqual(role.get(2), "duplicate")
            self.assertEqual(role.get(4), "duplicate")
            for line in (1, 3, 5):
                self.assertNotEqual(role.get(line), "duplicate", line)

    def test_explicit_template_calls_are_counted_and_rampmath_ones_are_consumers(self):
        # C6-1 U25 C8: Smoothstep<T>( / Clamp01<double>( / Ramp<float>( are the same calls as the bare forms.
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/ramp_use/Tpl.h"
            _w(r, f, "return Smoothstep<T>(T(lo), T(hi), x);\n"
                     "double a = Clamp01 <double>(v);\n"
                     "float b = Ramp<float>(v, lo, hi);\n"
                     "return RampMath::Smoothstep<T>(T(lo), T(hi), x, RampMath::SmoothRule::StepWhenNotAscending);\n"
                     "double c = RampMath::Clamp01<double>(v) + RampMath::Ramp<double>(v, lo, hi);\n"
                     "std::vector<double> v; auto m = std::max<double>(a, b);\n")
            role = {h["line"]: h["role"] for h in _unit(csu.scan(r, baseline={"units": {}}), "U25")["hits"]}
            for line in (1, 2, 3):
                self.assertEqual(role.get(line), "duplicate", line)
            self.assertEqual(role.get(4), "consumer")
            self.assertEqual(role.get(5), "consumer")
            self.assertNotIn(6, role)


class FocusAcquireAllowTest(unittest.TestCase):
    """L-FOCUS: Acquire(kP11RegionBlockStats) is a consumer read of the published product; a line that computes block
    statistics and only mentions the id stays counted."""
    def test_acquire_argument_allowed_computation_still_counted(self):
        with tempfile.TemporaryDirectory() as r:
            f = "src/VP-V/modules/repair/focus/Use.cpp"
            _w(r, f, "auto* b = memo.Acquire(VpSkeleton::kP11RegionBlockStats, form);\n"
                     "auto* c = memo.Acquire(kP11RegionBlockStats, form);\n"
                     "float blockMean = Sum(p) / n; // kP11RegionBlockStats\n")
            h = _unit(csu.scan(r), "U4")["hits"]
            self.assertEqual([x["line"] for x in h if x["role"] == "duplicate"], [3])


class BicubicNearDupD5Test(unittest.TestCase):
    """W4-4 near-dup D5 (Rule 20): private CatmullRom / KeysWeights / rw_cubic copies outside WarpSampler fail strict;
    VpComposed:: calls and ScalerKernels::CatmullRomTapWeights are allowed."""
    def test_private_bicubic_copies_flagged_and_shared_consumers_allowed(self):
        with tempfile.TemporaryDirectory() as r:
            _w(r, "src/VP-V/modules/motion/estimation/composed/WarpSampler.h",
               "inline const char* CubicGlslClamped() { return \"vec4 rw_cubic(vec2 pos){}\"; }\n")
            f = "src/VP-V/modules/repair/other/PrivateWarp.cpp"
            _w(r, f,
               "void f() { double w[4]; VpComposed::CubicWeights(0.5, w); }\n"
               "void g() { double w[4]; ScalerKernels::CatmullRomTapWeights(0.5, w); }\n"
               "void h() { double w[4]; CatmullRomWeights(0.5, w); }\n"
               "void k() { double w[4]; KeysWeights(0.5, w); }\n"
               "const char* glsl = \"vec4 rw_cubic(vec2 pos) { return vec4(0.0); }\";\n")
            role = {h["line"]: h["role"] for h in _unit(csu.scan(r, baseline={"units": {}}), "U27")["hits"]}
            self.assertEqual(role.get(3), "duplicate")
            self.assertEqual(role.get(4), "duplicate")
            self.assertEqual(role.get(5), "duplicate")
            self.assertNotEqual(role.get(1), "duplicate")
            self.assertNotEqual(role.get(2), "duplicate")



def _file_roles(root, uid, rel, baseline=None):
    """{line: role} of one unit's hits in one file (no baseline: nothing is a known false positive)."""
    r = csu.scan(root, baseline={"units": {}} if baseline is None else baseline)
    return {h["line"]: h["role"] for h in _unit(r, uid)["hits"] if h["file"] == rel}


class Gates2PrecisionTest(unittest.TestCase):
    """P3-GATES-2 job 2A, rules R1-R7: each re-classifies a hit that only NAMES something (declaration) or reads a unit's own
    answer (consumer). None drops a hit, and a real copy beside the named thing stays a duplicate (negative controls)."""

    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.root = self.td.name

    def tearDown(self):
        self.td.cleanup()

    def _roles(self, uid, rel, lines, baseline=None):
        _w(self.root, rel, "".join(l + "\n" for l in lines))
        return _file_roles(self.root, uid, rel, baseline)

    def test_r1_signature_only_in_a_trailing_comment_is_a_declaration(self):
        # Route4k.h:82 (U1): the code part names no grain computation; only the trailing comment says "grain level".
        rel = "src/VP-V/modules/scaling/route_4k/Route4k.h"
        roles = self._roles("U1", rel, [
            "\t\tint p10gOriginPx[2] = { 0, 0 };   // B2: the grain level grid's origin in delivered-raster pixels",
            "\t\tint a = Use(\"k\", 1);   // the grain level knob",                # even quote count before //: a comment
            "\t\tint b = Use(\"a\\\"b\", 2);   // the grain level knob",          # an escaped quote is not counted
            "\t\tfloat g = grainLevel * k; // note",                             # control: the code part computes it
            "\t\tconst char* u = \"x//y\"; float grain_level = a * b;",          # control: // inside a string is no comment
            "\t\tconst char* v = \"see // grain level\";",                       # control: the signature sits in a string, not a comment
            "\t\tif (c == '\"') s = \"a//b\"; float g = grain_level * k;",           # control (R14 L1): a '"' char literal opens no string
        ])
        self.assertEqual(roles, {1: "declaration", 2: "declaration", 3: "declaration",
                                 4: "duplicate", 5: "duplicate", 6: "duplicate", 7: "duplicate"})

    def test_r1_known_false_positive_still_matches_the_full_line(self):
        # "kfp matching keeps the full text": an anchor written against the comment still covers a code-part hit.
        rel = "src/VP-V/modules/repair/other/Kfp.h"
        kfp = {"file": rel, "pattern": r"anchored-note", "reason": "test anchor"}
        roles = self._roles("U1", rel, [
            "float grain_level = a * b; // anchored-note",
            "float grain_level = a * b; // other note",
        ], baseline={"units": {"U1": {"known_false_positive": [kfp]}}})
        self.assertEqual(roles, {1: "known_false_positive", 2: "duplicate"})

    def test_r2_string_table_rows_are_declarations(self):
        # FallbackPlainText.h rows: only string literals, commas and braces, opening with '{'.
        rel = "src/VP-V/modules/repair/other/PlainText.h"
        u1 = self._roles("U1", rel, [
            "\t\t\t{ \"grain.level_view\", \"Grain level guidance is unavailable for this frame\" },",
            "\t\t\t{ \"grain_level\" }",
            "\t\t\t{ \"grain_level\", \"noise level\",",                         # open row continued on the next line
            "\t\t\t{\"grain_level\",\"x\"}, // a row with a comment",
            "\t\t\"float grain_level = a*b;\"",                                   # control: GLSL text, not a row
            "\t\t\t{ x, \"grain_level\" },",                                     # control: a non-literal item
            "\t\t\t{ \"grain_level\" }, wiener(x),",                             # control: code after the row
            "\t\t\t{ \"u1\", \"float g = grain_level * k;\" },",                   # control (R14 B2): shader code in a literal
            "\t\t\t{ \"grain\", \"vec3 n = v; float noise_level = dot(n, n);\" },",  # control (R14 B2): ';' and '=' in a literal
            "\t\t\t{ \"grain_level\", \"a == b\" },",                              # '==' alone is text, not an assignment
        ])
        self.assertEqual(u1, {1: "declaration", 2: "declaration", 3: "declaration", 4: "declaration",
                              5: "duplicate", 6: "duplicate", 7: "duplicate", 8: "duplicate", 9: "duplicate",
                              10: "declaration"})
        rel7 = "src/VP-V/modules/repair/other/PlainText7.h"
        u7 = self._roles("U7", rel7, [
            "\t\t\t{ \"motion.u7_scene\", \"Scene cut guidance is temporarily unavailable\" },",
            "\t\t\t{ \"scene_cut\", sceneCutText },",                            # control: a non-literal item
        ])
        self.assertEqual(u7, {1: "declaration", 2: "duplicate"})

    def test_r3_hub_registration_rows_are_declarations(self):
        # HubBootstrap.h:52 (U1): X(module id, register fn) names a module; it computes nothing.
        rel = "src/VP-V/core/hub/HubRows.h"
        roles = self._roles("U1", rel, [
            "\tX(\"repair.grain_split.grain_level\", GrainSplit::LevelGpu::RegisterGrainLevelModule) \\",
            "\tX( \"repair.grain_level\" , RegisterGrainLevel )",
            "\tX(\"a.b\", F) + grain_level",                                     # control: code after the row
            "\tX(\"repair.grain_level\", Make(grain_level))",                     # control: the second item is a call
            "\tY(\"repair.grain_level\", RegisterGrainLevel) \\",                 # control: not the X-macro
        ])
        self.assertEqual(roles, {1: "declaration", 2: "declaration", 3: "duplicate", 4: "duplicate", 5: "duplicate"})

    def test_r4_field_name_lists_are_declarations(self):
        # MotionWarmup.h:114 (U6) and :122 (U8): settings fields listed into a sink loop compute nothing.
        rel = "src/VP-V/modules/repair/other/Warmup.h"
        u6 = self._roles("U6", rel, [
            "\t\t\t\tm.textureTolerance, m.cutHistogram, m.fadeFloor, m.verifyShare,",
            "\t\t\t\tm.pixelFastFrom, m.cutHistogram })",
            "\t\t\t\tm.cutHistogram, h[i] += 1,",                                # control: an operator
            "\t\t\t\ta.histogram = Build(x),",                                   # control: an assignment and a call
            "\t\t\t\tm.cutHistogram, Histogram(x),",                             # control: a call item
        ])
        self.assertEqual(u6, {1: "declaration", 2: "declaration", 3: "duplicate", 4: "duplicate", 5: "duplicate"})
        rel8 = "src/VP-V/modules/repair/other/Warmup8.h"
        u8 = self._roles("U8", rel8, [
            "\t\t\t\tm.sourceWarpCatmull, m.generalRates, m.pictureArea, m.opticalFlow,",
            "\t\t\t\tm.pictureArea }",
            "\t\t\t\tm.pictureArea, PictureArea(r),",                            # control: a call
        ])
        self.assertEqual(u8, {1: "declaration", 2: "declaration", 3: "duplicate"})

    def test_r5_last_cause_of_the_block_stats_product_is_a_consumer(self):
        # VpDebander.cpp / DetailPulse.cpp: the skeleton's decline text for kP11RegionBlockStats reads the product's state.
        rel = "src/VP-V/modules/repair/other/Crop.cpp"
        roles = self._roles("U4", rel, [
            "\t\t\t\t\tconst std::string detail = params.memo->LastCause(VpSkeleton::kP11RegionBlockStats);",
            "\t\t\t\tconst std::string d = cropped ? memo.LastCause(kP11RegionBlockStats) : std::string();",
            "\t\tauto s = LastCause(kP11RegionBlockStats) + BlockMean(x);",      # control: a block mean beside it
            "\t\tauto t = FirstCause(kP11RegionBlockStats);",                    # control: not a skeleton call of the list
        ])
        self.assertEqual(roles, {1: "consumer", 2: "consumer", 3: "duplicate", 4: "duplicate"})

    def test_r6_plural_scene_cuts_labels_are_declarations_judges_still_duplicates(self):
        # R14 B1: hits are never dropped. A plural "scene cuts" line that only names a count / line / label of U7's answers
        # (StatusText.h, LvrHostAccess.inl, HdrInference.cpp, VectorEngine.cpp) is a declaration; a line that compares,
        # increments, assigns into or appends to the plural is a private judge and stays a duplicate.
        rel = "src/VP-V/modules/repair/other/Status.h"
        roles = self._roles("U7", rel, [
            "\tconstexpr const char* kSceneCuts = \"scene_cuts\";",
            "\t\tLine<Char> sceneCuts;",
            "\t\tc.name = \"input.scene (scene cuts for Bill resets)\";",
            "\t\t\tsceneDemand_.Ensure(host, this, kSceneDemandMotionCutVeto, \"motion.cut_veto (scene cuts)\",",
            "\t\tconst bool sceneCut = d > t;",                                  # controls: the singular judge forms
            "\t\tscene_cut_detect(x);",
            "\t\tSceneCutState state;",
            "\t\tbool sceneCutDetected = Judge(x);",
            "\t\tint sceneCutsSeen = 0;",                                        # not the plural word: still a hit
            "\t\tif (std::abs(meanNow - meanPrev) > kCutStep) ++sceneCuts;",     # controls (R14 B1): judges on the plural
            "\t\tsceneCuts.push_back(histDistance > 0.3);",
            "\t\tm_sceneCuts[i] = d > t;",
            "\t\tsceneCuts += n;",
        ])
        self.assertEqual(roles, {1: "declaration", 2: "declaration", 3: "declaration", 4: "declaration",
                                 5: "duplicate", 6: "duplicate", 7: "duplicate", 8: "duplicate", 9: "duplicate",
                                 10: "duplicate", 11: "duplicate", 12: "duplicate", 13: "duplicate"})
        u7 = next(u for u in csu.REGISTRY if u["id"] == "U7")
        self.assertTrue(any(s.search("Line<Char> sceneCuts;") for s in u7["signatures"]), "the plural is still a signature hit")

    def test_r7_u7_own_unavailability_entry_is_a_consumer(self):
        # LvrHostAccess.inl:1656 / :2887: U7's own fallback entry (product-id class, like kP10gGrainLevel).
        rel = "src/VP-V/modules/repair/other/Host.inl"
        roles = self._roles("U7", rel, [
            "\ts->SyncFallback(FallbackCatalog::SceneCutU7Unknown(persistent, answer.why));",
            "\tu7UnknownFallbackEngaged = s->fallbacks.Engaged(\"input.scene_cut_u7_unknown\");",
            "\tbool b = FallbackCatalog::SceneCutU7Unknown(a, w) || fadeDetect(x);",   # control: a fade judge beside it
            "\tbool c = OtherCatalog::SceneCutU7Unknown(a, w);",                      # control: not the fallback catalog
            "\tbool e = s->fallbacks.Engaged(\"input.scene_cut_u7_unknown_v2\");",      # control: not the entry's exact id
        ])
        self.assertEqual(roles, {1: "consumer", 2: "consumer", 3: "duplicate", 4: "duplicate", 5: "duplicate"})

    def test_r14_l1_u7_plural_assignments_are_duplicates(self):
        # R14-L1: plain/reassigned U7 plural `sceneCuts` / `scene_cuts` writes are private judges (duplicate),
        # while string-literal constants, address-of member wiring, and display-name literals stay declarations.
        rel = "src/VP-V/modules/repair/other/SceneCutAssign.cpp"
        roles = self._roles("U7", rel, [
            "\tsceneCuts = 1;",
            "\tsceneCuts = other;",
            "\tscene_cuts = 1;",
            "\tscene_cuts = other;",
            "\tstate.sceneCuts = count;",
            "\tint sceneCuts = 1;",
            "\tconstexpr const char* kSceneCuts = \"scene_cuts\";",
            "\tconstexpr const wchar_t* kWideSceneCuts = L\"scene_cuts\";",
            "\tline = &lines.sceneCuts;",
            "\tc.name = \"foo (scene cuts)\";",
        ])
        self.assertEqual(roles, {
            1: "duplicate", 2: "duplicate", 3: "duplicate", 4: "duplicate", 5: "duplicate", 6: "duplicate",
            7: "declaration", 8: "declaration", 9: "declaration", 10: "declaration",
        })

    def test_r14_l1_u7_plural_branches_and_ternary_are_duplicates(self):
        # R14-L1: branching, looping, boolean-combining, or ternary-selecting on U7 plural `sceneCuts` / `scene_cuts`
        # is a duplicate, while key-lookup checks and benign label/member declarations stay declarations.
        rel = "src/VP-V/modules/repair/other/SceneCutBranch.cpp"
        roles = self._roles("U7", rel, [
            "\tif (sceneCuts)",
            "\tif (!sceneCuts)",
            "\tif (ready && sceneCuts)",
            "\twhile (sceneCuts)",
            "\tsceneCuts ? a : b;",
            "\tif (scene_cuts)",
            "\tif (sceneCuts && ready)",
            "\tif (ready || !state.sceneCuts)",
            "\twhile (!scene_cuts)",
            "\tint out = state.sceneCuts ? a : b;",
            "\telse if (ModuleStatusText::KeyEquals(entry.key, kSceneCuts))",
            "\tLine<Char> sceneCuts;",
            "\tline = &lines.sceneCuts;",
            "\tc.name = \"foo (scene cuts)\";",
            "\tconstexpr const char* kSceneCuts = \"scene_cuts\";",
        ])
        self.assertEqual(roles, {
            1: "duplicate", 2: "duplicate", 3: "duplicate", 4: "duplicate", 5: "duplicate",
            6: "duplicate", 7: "duplicate", 8: "duplicate", 9: "duplicate", 10: "duplicate",
            11: "declaration", 12: "declaration", 13: "declaration", 14: "declaration", 15: "declaration",
        })

    def test_r14_l2_string_table_rows_with_control_keywords_are_duplicates(self):
        # R14-L2: string-table rows whose literals contain control keywords (if/for/while/switch/else) carry code
        # and must not be classified as declarations; benign labels and `a == b` stay declarations.
        rel = "src/VP-V/modules/repair/other/RowControl.h"
        roles = self._roles("U1", rel, [
            "\t{\"if (grain_level == 0)\"},",
            "\t{\"grain_level\", \"if (x == 0)\"},",
            "\t{\"grain_level\", \"for (int i = 0; i < n; ++i)\"},",
            "\t{\"grain_level\", \"for (auto x : xs)\"},",
            "\t{\"while (grain_level > 0)\"},",
            "\t{\"grain_level\", \"switch (mode)\"},",
            "\t{\"grain_level\", \"else { fallback() }\"},",
            "\t{\"grain_level\", \"else if (active)\"},",
            "\t{ \"grain_level\", \"a == b\" },",
            "\t{ \"grain.level_view\", \"Grain level guidance for this frame\" },",
            "\t{ \"grain_level\", \"Show if noise_level holds while active or else default\" },",
            "\t{ \"grain_level\", \"switchable grain_level label\" },",
        ])
        self.assertEqual(roles, {
            1: "duplicate", 2: "duplicate", 3: "duplicate", 4: "duplicate",
            5: "duplicate", 6: "duplicate", 7: "duplicate", 8: "duplicate",
            9: "declaration", 10: "declaration", 11: "declaration", 12: "declaration",
        })
        for code_row in (
            '{"if (grain_level == 0)"}',
            '{"grain_level", "if (x == 0)"}',
            '{"for (int i = 0; i < n; ++i)"}',
            '{"for (auto x : xs)"}',
            '{"while (grain_level > 0)"}',
            '{"switch (mode)"}',
            '{"else { fallback() }"}',
            '{"else if (active)"}',
        ):
            self.assertTrue(csu._row_has_code(code_row), code_row)
        for label_row in (
            '{ "grain_level", "a == b" }',
            '{ "grain.level_view", "Grain level guidance for this frame" }',
            '{ "grain_level", "Show if noise_level holds while active or else default" }',
            '{ "grain_level", "switchable grain_level label" }',
        ):
            self.assertFalse(csu._row_has_code(label_row), label_row)

    def test_r14_l2_string_table_rows_with_boolean_connectives_and_comparisons_are_duplicates(self):
        # R14-L2: string-table rows whose literals contain boolean connectives (&& / ||) or spaced comparisons
        # (< / >) carry code and must not be classified as declarations; plain labels and `a == b` stay declarations.
        rel = "src/VP-V/modules/repair/other/RowBoolCmp.h"
        roles = self._roles("U1", rel, [
            "\t{\"a && grain_level\"},",
            "\t{\"grain_level\", \"a || b\"},",
            "\t{\"grain_level < 10\"},",
            "\t{\"grain_level > 0\"},",
            "\t{ \"grain_level\", \"a == b\" },",
            "\t{ \"grain_level\", \"format<float> grain level display\" },",
            "\t{ \"grain_level\", \"grain & noise level label\" },",
            "\t{ \"grain.level_view\", \"Grain level guidance is unavailable for this frame\" },",
        ])
        self.assertEqual(roles, {
            1: "duplicate", 2: "duplicate", 3: "duplicate", 4: "duplicate",
            5: "declaration", 6: "declaration", 7: "declaration", 8: "declaration",
        })
        for code_row in (
            '{"a && grain_level"}',
            '{"a || b"}',
            '{"grain_level < 10"}',
            '{"grain_level > 0"}',
        ):
            self.assertTrue(csu._row_has_code(code_row), code_row)
        for label_row in (
            '{ "grain_level", "a == b" }',
            '{ "grain_level", "format<float> grain level display" }',
            '{ "grain_level", "grain & noise level label" }',
            '{ "grain.level_view", "Grain level guidance is unavailable for this frame" }',
        ):
            self.assertFalse(csu._row_has_code(label_row), label_row)


class KnownFalsePositiveLivenessTest(unittest.TestCase):
    """R14 B3: every known_false_positive entry of the repo baseline covers at least one current hit. A dead entry is a latent
    exemption that would silently cover a future real copy in its file. Entries are matched first-match, in list order, by unit,
    file (exact or folder prefix) and pattern on the full line, so an entry shadowed by an earlier one is dead too. A "residual"
    entry is live when it is the first match of a hit that stays a duplicate."""

    def test_repo_known_false_positive_entries_each_cover_a_current_hit(self):
        baseline = csu.load_baseline(ROOT)
        result = csu.scan(ROOT, baseline=baseline)
        cache, dead = {}, []
        for c in result["computations"]:
            entries = baseline.get("units", {}).get(c["id"], {}).get("known_false_positive", [])
            live = [False] * len(entries)
            for h in c["hits"]:
                if h["role"] not in ("known_false_positive", "duplicate"):
                    continue
                if h["file"] not in cache:
                    with open(os.path.join(ROOT, *h["file"].split("/")), encoding="utf-8", errors="replace") as f:
                        cache[h["file"]] = f.read().splitlines()
                line = cache[h["file"]][h["line"] - 1]
                for i, e in enumerate(entries):
                    f = e.get("file", "")
                    if not (h["file"] == f or (f.endswith("/") and h["file"].startswith(f))):
                        continue
                    if e.get("pattern") and not re.search(e["pattern"], line):
                        continue
                    want = "duplicate" if e.get("kind") == "residual" else "known_false_positive"
                    if h["role"] == want:
                        live[i] = True
                    break
            dead += ["%s %s %s" % (c["id"], e.get("file"), e.get("pattern")) for e, ok in zip(entries, live) if not ok]
        self.assertEqual(dead, [], "%d dead known_false_positive entries:\n  " % len(dead) + "\n  ".join(dead))

if __name__ == "__main__":
    unittest.main()
