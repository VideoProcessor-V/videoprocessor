# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D B item 2: the 4K route runs after the chroma rebuild (91 tail F 11-11; 115 SCALING 13; refs/104 U0).

docs/design/slots.json (authoritative) and src/VP-V/core/PipelineSlots.h (its mirror) must both carry
scaling.chroma_upscale 120 < scaling.route_4k 125 < scaling.refine 127, scaling.shared 129 (host placeholder,
clear of the route and refine) and motion.vector_delivery 130 unchanged, and tools/vpv_tests/slot_matrix.py must
stay green with them (its duplicate-order rule, and its generated outputs regenerated). RED on 953515e85: the
orders there are route 100, refine 110, shared 125.

Run: python -I tools/test_slot_route_order.py
"""
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

_TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(_TOOLS)
SLOT_MATRIX = os.path.join(_TOOLS, "vpv_tests", "slot_matrix.py")
SLOTS_JSON = os.path.join(ROOT, "docs", "design", "slots.json")
PIPELINE_SLOTS_H = os.path.join(ROOT, "src", "VP-V", "core", "PipelineSlots.h")

DESIGNED = {
    "scaling.chroma_upscale": 120,
    "scaling.route_4k": 125,
    "scaling.refine": 127,
    "scaling.shared": 129,
    "motion.vector_delivery": 130,
}


def _load_slot_matrix():
    s = importlib.util.spec_from_file_location("slot_matrix_cfd", SLOT_MATRIX)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


def json_orders():
    with open(SLOTS_JSON, encoding="utf-8") as fh:
        return {s["id"]: s["order"] for s in json.load(fh)["slots"]}


def header_orders():
    """{name: order} from the one-entry-per-line PipelineSlots.h table (the drift check parses the same form)."""
    with open(PIPELINE_SLOTS_H, encoding="utf-8") as fh:
        text = fh.read()
    rows = re.findall(r'\{\s*Id::\w+\s*,\s*"([^"]+)"\s*,\s*Side::\w+\s*,\s*(\d+)\s*,', text)
    return {name: int(order) for name, order in rows}


class RouteAfterChromaOrder(unittest.TestCase):
    def check_orders(self, orders, where):
        for sid, order in DESIGNED.items():
            self.assertEqual(orders.get(sid), order, "%s: %s designed order" % (where, sid))
        self.assertLess(orders["scaling.chroma_upscale"], orders["scaling.route_4k"], where + ": chroma before the route")
        self.assertLess(orders["scaling.route_4k"], orders["scaling.refine"], where + ": route before refine")
        self.assertLess(orders["scaling.rebase"], orders["scaling.route_4k"], where + ": re-base before the route")
        self.assertLess(orders["repair.texture_restore"], orders["scaling.route_4k"], where + ": texture restore before the route")

    def test_slots_json_has_the_designed_orders(self):
        self.check_orders(json_orders(), "slots.json")

    def test_pipeline_slots_header_has_the_designed_orders(self):
        orders = header_orders()
        self.assertGreaterEqual(len(orders), 30, "PipelineSlots.h table parsed")
        self.check_orders(orders, "PipelineSlots.h")

    def test_header_mirrors_slots_json_for_every_slot(self):
        self.assertEqual(header_orders(), json_orders())

    def test_no_two_slots_share_an_order(self):
        orders = json_orders()
        seen = {}
        for sid, order in orders.items():
            seen.setdefault(order, []).append(sid)
        self.assertEqual({o: s for o, s in seen.items() if len(s) > 1}, {})


class SlotMatrixStaysGreen(unittest.TestCase):
    def test_build_reports_no_problem_on_the_real_slots(self):
        recs, problems = _load_slot_matrix().build()
        self.assertEqual(problems, [])
        by_id = {r["id"]: r["order"] for r in recs}
        self.assertEqual(by_id["scaling.route_4k"], DESIGNED["scaling.route_4k"])

    def test_check_mode_passes_so_generated_outputs_follow_the_new_orders(self):
        r = subprocess.run([sys.executable, "-I", SLOT_MATRIX, "--check"], capture_output=True, text=True, cwd=ROOT)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("slot_matrix check: ok", r.stdout)

    def test_negative_control_a_duplicate_order_is_reported(self):
        # The route at refine's order on a copy of slots.json: slot_matrix must name the duplicate.
        m = _load_slot_matrix()
        with open(SLOTS_JSON, encoding="utf-8") as fh:
            data = json.load(fh)
        refine = next(s for s in data["slots"] if s["id"] == "scaling.refine")["order"]
        next(s for s in data["slots"] if s["id"] == "scaling.route_4k")["order"] = refine
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        path = os.path.join(d, "slots.json")
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(data, fh)
        saved = m.SLOTS
        m.SLOTS = type(saved)(path)
        try:
            _, problems = m.build()
        finally:
            m.SLOTS = saved
        self.assertIn("duplicate order %d" % refine, problems)


if __name__ == "__main__":
    unittest.main()
