# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""M1 tests (real assertions; each metric is also shown to FAIL on a case it must reject). Run: python m1_test.py"""
import os, sys, json, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np
import m1_model as mm, m1_metrics as me, m1_proof as pr, m1_prep_coded as pc

RNG = np.random.RandomState(7)


class Model(unittest.TestCase):
    def test_partition_of_unity_and_flat(self):
        for k in mm.KERNELS:
            r = mm.resample(np.full((9, 11), 300.0), k, (18, 22))
            self.assertLess(np.abs(r - 300.0).max(), 1e-9, k)

    def test_blend_law_endpoints(self):
        a, b = RNG.rand(8, 8), RNG.rand(8, 8)
        np.testing.assert_allclose(mm.blend(a, b, w_base=1.0), a)            # w = 1 -> sharp
        np.testing.assert_allclose(mm.blend(a, b, w_base=0.0), b)            # w = 0 -> alias-safe
        np.testing.assert_allclose(mm.blend(a, b, 0.5, 0.5, 1, 1, 1), a + 0.75 * (b - a))
        np.testing.assert_allclose(mm.blend(a, b, 1, 1, 1, 0.0, 1), b)       # motion_term 0 = alias-safe lean

    def test_sharp_is_sharper_than_safe_on_an_edge(self):
        step = np.tile((np.arange(32) >= 16) * 800.0, (8, 1))
        s, c = mm.resample(step, "lanczos3", (16, 64)), mm.resample(step, "catmull_rom", (16, 64))
        self.assertGreater(s.max() - 800.0, c.max() - 800.0 - 1e-9)           # more overshoot (ringing) from lanczos3
        self.assertGreater(s.max(), 800.0)

    def test_hybrid_between_branches(self):
        img = RNG.rand(12, 12) * 1000
        s, c = mm.resample(img, "lanczos3", (24, 24)), mm.resample(img, "catmull_rom", (24, 24))
        h = mm.hybrid(img, (24, 24), w_base=0.5)
        self.assertLessEqual(np.abs(h - (s + c) / 2).max(), 1e-9)

    def test_edge_ramp(self):
        e = mm.edge_term(np.array([0.0, 0.5, 1.0]), 0.2, 0.8)
        self.assertEqual(e[0], 0.0); self.assertEqual(e[2], 1.0); self.assertAlmostEqual(e[1], 0.5)


class V2Grain(unittest.TestCase):
    def setUp(self):
        base = np.full((256, 256), 400.0)
        self.ref = base + RNG.randn(256, 256) * 6.0                          # flat grain
        self.tex = self.ref.copy(); self.tex[:, :] += 60 * np.sin(np.arange(256) / 3.0)[None, :]

    def keep(self, out):
        return me.grain_keep(self.ref, out)["flat"]

    def test_identity_is_in_band(self):
        k = self.keep(self.ref)
        self.assertTrue(k["ok"]); self.assertAlmostEqual(k["keep"], 1.0, places=6)

    def test_smoothed_fails_low(self):
        k = self.keep(me.box(self.ref, 5))
        self.assertFalse(k["ok"]); self.assertEqual(k["side"], "low")

    def test_added_grain_fails_high(self):                                   # the two-sided part (old metric was symmetric 0.05 only on tiles)
        k = self.keep(self.ref + RNG.randn(256, 256) * 6.0)
        self.assertFalse(k["ok"]); self.assertEqual(k["side"], "high")

    def test_selection_from_reference_not_output(self):
        flat_out = np.full_like(self.ref, 400.0)                             # output has NO grain; reference tiles still count
        self.assertGreater(me.grain_keep(self.ref, flat_out)["flat"]["n"], 0)
        self.assertFalse(me.grain_keep(self.ref, flat_out)["flat"]["ok"])

    def test_dark_flat_class(self):
        r = np.full((128, 128), 40.0) + RNG.randn(128, 128) * 4.0
        self.assertIn("dark_flat", me.grain_keep(r, r))


class V3Btb(unittest.TestCase):
    def setUp(self):
        self.ref = np.full((128, 128), 500.0)
        self.ref[40:80, 40:80] = 30.0                                        # block below black (64)
        self.ref[10:14, 10:14] = 1000.0                                      # small block above white (940)

    def test_identity_kept(self):
        self.assertAlmostEqual(me.btb_wtw_regional(self.ref, self.ref)["kept"], 1.0, places=9)

    def test_clipped_arm_loses(self):
        clipped = np.clip(self.ref, 64, 940)
        self.assertLess(me.btb_wtw_regional(self.ref, clipped)["kept"], 0.05)

    def test_gate_relative_to_control(self):
        ctl = me.btb_wtw_regional(self.ref, self.ref)
        self.assertTrue(me.btb_wtw_gate(ctl, ctl)["ok"])
        bad = me.btb_wtw_regional(self.ref, np.clip(self.ref, 64, 940))
        self.assertFalse(me.btb_wtw_gate(bad, ctl)["ok"])

    def test_resampler_spreads_but_region_survives(self):
        """Why per-pixel is wrong: a 4x4 isolated excursion spreads under lanczos3, yet the regional share stays > 0.5."""
        ref = np.full((64, 64), 500.0); ref[30:34, 30:34] = 1000.0
        out = mm.resample(mm.resample(ref, "lanczos3", (128, 128)), "lanczos3", (64, 64))
        self.assertGreater(me.btb_wtw_regional(ref, out)["kept"], 0.5)

    def test_no_region(self):
        self.assertIsNone(me.btb_wtw_regional(np.full((32, 32), 500.0), np.full((32, 32), 500.0))["kept"])


class Chroma(unittest.TestCase):
    def test_decimate_and_metrics(self):
        c = RNG.rand(64, 64) * 1000
        d = me.decimate2(c)
        self.assertEqual(d.shape, (32, 32))
        m = me.chroma_metrics(c, c, c, c)
        self.assertEqual(m["psnr_cb"], 99.0); self.assertAlmostEqual(m["grad_ratio_cr"], 1.0)
        sm = me.chroma_metrics(me.box(c, 5), c, c, c)
        self.assertLess(sm["psnr_cb"], 40.0); self.assertLess(sm["grad_ratio_cb"], 1.0)


class V4Precision(unittest.TestCase):
    def test_f32_within_one_12bit_lsb_and_f16_fails(self):
        for k in ("lanczos3", "catmull_rom"):
            r = me.ramp_precision(mm.resample, k)
            self.assertLessEqual(r["f32_err"], 1.0, k)                       # 1 LSB at 12-bit
            self.assertGreater(r["f16_err"], 1.0, k)                         # the test can fail


class V1V5(unittest.TestCase):
    def test_blend_proof(self):
        good = "x\nAdaptive upscale: faithful branch from the source picture\n"
        bad = good + "Adaptive upscale: not applied on the last frame (prescale ratio not 1 or 2)\n"
        self.assertTrue(pr.require_blend(good, True)["ok"])
        self.assertFalse(pr.require_blend(bad, True)["ok"])
        self.assertFalse(pr.require_blend("nothing\n", True)["ok"])          # U5 situation: line never seen
        self.assertTrue(pr.require_blend("nothing\n", False)["ok"])
        self.assertFalse(pr.require_blend(good, False)["ok"])

    def test_output_differs(self):
        s = RNG.rand(32, 32) * 1000
        self.assertFalse(pr.output_differs(s, s)["ok"])
        self.assertTrue(pr.output_differs(s + 5.0, s)["ok"])

    def test_settle_proposal_from_u5_evidence(self):
        p = pr.settle_proposal(3.0, 1.0, 106, 131, 23, 3.8)
        self.assertTrue(p["refuse"]); self.assertGreater(p["settle_s"], 3.0); self.assertEqual(p["hold"], 2.0)
        q = pr.settle_proposal(3.0, 1.0, 5, 131, 80, 3.0)
        self.assertFalse(q["refuse"]); self.assertEqual(q["hold"], 1.0)


class Prep(unittest.TestCase):
    def test_counts(self):
        self.assertGreaterEqual(len(pc.picture_frames()), 24)
        self.assertEqual(len(pc.pan_frames()), 24)
        self.assertEqual(pc.pan_frames(), list(range(pc.pan_frames()[0], pc.pan_frames()[0] + 24)))
        self.assertLessEqual(max(pc.picture_frames()), pc.START + pc.COUNT - 1)
        self.assertLessEqual(pc.pan_frames()[-1], pc.START + pc.COUNT - 1)
        self.assertEqual(len(set(pc.picture_frames())), len(pc.picture_frames()))

    def test_ladder_has_8bit_first_then_10bit(self):
        self.assertEqual(pc.LADDER[0][0:2], ("x264", "yuv420p"))
        self.assertTrue(any(l[0] == "x265" and l[1] == "yuv420p10le" for l in pc.LADDER))

    def test_coded_outputs_if_present(self):
        m = r"D:\codex\scaling-sweep-m1\manifest.json"
        if not os.path.exists(m):
            self.skipTest("encodes not finished")
        d = json.load(open(m))
        self.assertEqual(len(d["coded"]), len(pc.MASTERS) * len(pc.LADDER))
        for c in d["coded"]:
            self.assertGreater(c.get("bytes", 0), 0, c["path"])


if __name__ == "__main__":
    unittest.main(verbosity=1)
