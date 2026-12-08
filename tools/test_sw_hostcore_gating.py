# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""SW-HOSTCORE item 6 (CORE-10): OnQueueFlush, OnStateAccepted, BeforeReset and BeforeResetLiveQueue
(src/VP-V/host/LvrHostAccess.inl) fanned out NotifyQueue / NotifyLifecycle and touched VP-V state on the Original
pathway. CONTRACT (swc-hostcore-spec.md item 6): each returns early when OriginalPathwayOf(...) "like the other
VPV-GATED hooks", i.e. a `// VPV-GATED` definition whose body check_hook_gating verifies (the positive early return
comes before every effect: no RendererOf, FindImpl, Notify* or member write ahead of it).

These bodies compile only into the renderer DLLs and no test export reaches them, so the gate is checked with the
repository's own verifier (check_hook_gating.gated_markers, the same function the gate runs) on the real file.
RED on e25669215: none of the four carries the marker (gated_markers has no entry for them).
Run: python -I tools/test_sw_hostcore_gating.py
"""
import importlib.util
import os
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
spec = importlib.util.spec_from_file_location("check_hook_gating", os.path.join(HERE, "check_hook_gating.py"))
chg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chg)

HOST = "src/VP-V/host/LvrHostIngressAndQueue.cpp"
HOOKS = ("OnQueueFlush", "OnStateAccepted", "BeforeReset", "BeforeResetLiveQueue")


def _markers(root, rel):
    return chg.gated_markers(chg.Tree(root), [rel])


class OriginalGatedHostHooksTest(unittest.TestCase):
    def test_four_hooks_are_verified_vpv_gated(self):
        gated = _markers(ROOT, HOST)
        for name in HOOKS:
            defs = [d for d in gated.get(name, []) if d[0] == HOST]
            self.assertEqual(len(defs), 1, "%s: expected one // VPV-GATED definition in %s, found %r" % (name, HOST, defs))
            self.assertTrue(defs[0][2], "%s: the Original early return is not the first effect of the body (unverified)" % name)

    def test_neighbouring_gated_hook_still_verified(self):
        # Guard (passes on e25669215): the house form the four must follow (OnBacklogDrop) is read as verified here.
        defs = [d for d in _markers(ROOT, HOST).get("OnBacklogDrop", []) if d[0] == HOST]
        self.assertEqual(len(defs), 1)
        self.assertTrue(defs[0][2])


class VerifierNegativeControlTest(unittest.TestCase):
    """The verifier used above can fail: a marked hook whose body acts before the Original return is unverified."""

    def _one(self, body):
        with tempfile.TemporaryDirectory() as td:
            rel = "src/VP-V/host/Fixture.inl"
            path = os.path.join(td, *rel.split("/"))
            os.makedirs(os.path.dirname(path))
            with open(path, "w", encoding="utf-8") as fh:
                fh.write("// VPV-GATED\nvoid VpvHostAccess::BeforeReset(LibplaceboVideoRenderer& r)\n{\n" + body + "}\n")
            return [d[2] for d in _markers(td, rel).get("BeforeReset", [])]

    def test_effect_before_the_return_is_unverified(self):
        body = ("\tRendererState& rs = VpvHostStore::RendererOf(r);\n"
                "\tconst bool originalPathway = OriginalPathwayOf(r);\n"
                "\tif (originalPathway)\n\t\treturn;\n"
                "\trs.m_pulldownResetRequested.store(true, std::memory_order_release);\n")
        self.assertEqual(self._one(body), [False])

    def test_no_return_is_unverified(self):
        body = ("\tRendererState& rs = VpvHostStore::RendererOf(r);\n"
                "\trs.m_pulldownResetRequested.store(true, std::memory_order_release);\n")
        self.assertEqual(self._one(body), [False])

    def test_house_form_is_verified(self):
        body = ("\tconst bool originalPathway = OriginalPathwayOf(r);\n"
                "\tif (originalPathway)\n\t\treturn;\n"
                "\tRendererState& rs = VpvHostStore::RendererOf(r);\n"
                "\trs.m_pulldownResetRequested.store(true, std::memory_order_release);\n")
        self.assertEqual(self._one(body), [True])


if __name__ == "__main__":
    unittest.main()
