# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D C round 2 (red): the M3 cost mode reads VpScaleRender's PassTimers readout, FAILS a pair whose runs carry no
readout (never a null cost), and a route job without the route-fired proof is flagged. CPU only: VpScaleRender is
replaced by a fake that writes the vp.log lines the real tool writes (tools/vp-scale-render/VpScaleRenderCore.h,
CF-D C round 2) around the real PassTimers Accumulator::Readout text (src/VP-V/core/PassTimers.h).
python -I -B -m unittest discover -s tools/scaling_sweep -p "test_*.py" -v"""
import contextlib
import io
import json
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import sweep  # noqa: E402

# Blue's names (commit 30111d6e8): parse_timers(text), parse_route(text), cost(a, plan), cost_rows(plan), render(a, plan).
PREFIX = "VpScaleRender: timers| "


def readout(gpu_pass, gpu_group, cpu_work):
    """Accumulator::Readout text: heading, per-kind totals ("  %s total %.3f ms avg per timed frame") and rows
    ("    %7.3f ms avg %7.3f max (%llu)  %s  %7.3f recent %7.3f recent max"). One row per kind, so total == row."""
    out = ["Timers (GPU passes sampled 1 in 8; waits excluded from work):"]
    for label, ms, name in (("GPU pass", gpu_pass, "VP adaptive upscale: blend"), ("GPU group", gpu_group, "scaling.route_4k"),
                            ("CPU work", cpu_work, "render thread: present")):
        out.append(f"  {label} total {ms:.3f} ms avg per timed frame")
        out.append(f"    {ms:7.3f} ms avg {ms * 2:7.3f} max (120)  {name}  {ms:7.3f} recent {ms * 2:7.3f} recent max")
    return out


def vp_log(timers=None, route_applied=None, stale=None):
    """The tail of a VpScaleRender vp.log: optional earlier renderer readout (unbracketed), the bracketed readout or the
    UNAVAILABLE line, then the route summary (route_applied None = no summary line at all)."""
    L = ["VpScaleRender: source resolution: native"]
    if stale:
        L += readout(*stale)
    if timers is None:
        L.append("VpScaleRender: pass timers UNAVAILABLE (no readout from the renderer)")
    else:
        L.append("VpScaleRender: pass timers begin")
        L += [PREFIX + r for r in readout(*timers)]
        L.append("VpScaleRender: pass timers end")
    if route_applied is not None:
        last = "4K route: rebased_only 1920x1080 -> 3840x2160" if route_applied else "4K route: off"
        L.append(f"VpScaleRender: route summary: lines={max(route_applied, 1)} applied={route_applied} last={last}")
    return "\n".join(L) + "\n"


class ParseTests(unittest.TestCase):
    def test_parses_the_bracketed_readout(self):
        t = sweep.parse_timers(vp_log(timers=(1.25, 0.5, 3.0), stale=(9.0, 9.0, 9.0)))
        self.assertIsNotNone(t, "the bracketed readout must parse")
        self.assertAlmostEqual(t["gpu_pass_ms"], 1.25)
        self.assertAlmostEqual(t["gpu_group_ms"], 0.5)
        self.assertAlmostEqual(t["gpu_ms"], 1.75, msg="GPU cost = pass + group totals of the bracketed readout, not the stale one")
        self.assertIn(1.25, [r[0] for r in t["rows"]])

    def test_unavailable_readout_is_none(self):
        # Negative control of the parser: the UNAVAILABLE line (or nothing) is no readout.
        self.assertIsNone(sweep.parse_timers(vp_log(timers=None)))
        self.assertIsNone(sweep.parse_timers("VpScaleRender: source resolution: native\n"))

    def test_route_summary(self):
        self.assertIsNone(sweep.parse_route(vp_log(timers=(1, 1, 1))), "no summary line -> None")
        self.assertEqual(sweep.parse_route(vp_log(timers=(1, 1, 1), route_applied=3))["applied"], 3)
        self.assertEqual(sweep.parse_route(vp_log(timers=(1, 1, 1), route_applied=0))["applied"], 0)


class FakeTool:
    """Stands in for VpScaleRender: reads the job's `log` line and writes vp.log from log_for(job_path)."""

    def __init__(self, log_for):
        self.log_for = log_for
        self.calls = []

    def write(self, job_path):
        self.calls.append(job_path)
        with open(job_path, encoding="utf8") as f:
            log = next(line.split(" ", 1)[1].strip() for line in f if line.startswith("log "))
        with open(log, "w", encoding="utf8") as f:
            f.write(self.log_for(job_path))

    def popen(self, cmd, **kw):
        self.write(cmd[1])
        p = mock.Mock()
        p.poll.return_value = 0
        p.returncode = 0
        return p

    def run(self, cmd, **kw):
        self.write(cmd[1])
        return mock.Mock(returncode=0, stdout="", stderr="")


class CostModeTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="vp_cfd_m3t_")
        self.a = sweep.parse_args(["plan", "--work", os.path.join(self.dir, "work"), "--sweeps", "m3"])
        self.plan = sweep.Plan(self.a)
        self.assertTrue(self.plan.cost_jobs)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def job_of(self, job_path):
        d = os.path.dirname(job_path)
        return next(cj for cj in self.plan.cost_jobs if os.path.normcase(cj["dir"]) == os.path.normcase(d))

    def run_cost(self, log_for):
        tool = FakeTool(log_for)
        out = io.StringIO()
        with mock.patch.object(sweep.subprocess, "Popen", tool.popen), mock.patch.object(sweep, "wait_quiet", lambda a: None), \
                mock.patch.object(sweep, "gpu_clocks", lambda: dict(sm_mhz=1485, mem_mhz=5500, pstate="P0")), \
                contextlib.redirect_stdout(out):
            rc = sweep.cost(self.a, self.plan)
        self.assertEqual(len(tool.calls), len(self.plan.cost_jobs), "every cost job ran once")
        return rc, sweep.cost_rows(self.plan), out.getvalue()

    def good_log(self, job_path):
        cj = self.job_of(job_path)
        on = cj["pair"] == "route" and cj["state"] == "B"
        return vp_log(timers=(2.0 if cj["state"] == "B" else 1.0, 0.0, 0.5), route_applied=1 if on else 0)

    def test_present_timers_are_measured(self):
        # Negative control for the next test: with every readout present the pairs are measured from the parsed ms.
        rc, rows, _ = self.run_cost(self.good_log)
        self.assertEqual(rc, 0)
        for k, row in rows.items():
            self.assertEqual(row["verdict"], "measured", k)
            self.assertAlmostEqual(row["a_ms"], 1.0)
            self.assertAlmostEqual(row["delta_ms"], 1.0)

    def test_missing_timers_fail_the_pair_visibly(self):
        victim = self.plan.cost_jobs[1]   # one B run of the first pair

        def log_for(job_path):
            if self.job_of(job_path) is victim:
                return vp_log(timers=None, route_applied=0)
            return self.good_log(job_path)
        rc, rows, out = self.run_cost(log_for)
        self.assertNotEqual(rc, 0, "a run without a readout fails the cost stage")
        self.assertIn(victim["id"], out, "the failed run is named on the console")
        key = (victim["tier"], victim["rate"], tuple(victim["out"]), victim["pair"])
        self.assertEqual(rows[key]["verdict"], "failed")
        self.assertIsNone(rows[key]["delta_ms"], "no cost number for a failed pair")
        with open(os.path.join(victim["dir"], "cost.json"), encoding="utf8") as f:
            self.assertTrue(json.load(f)["error"])
        others = [r for k, r in rows.items() if k != key]
        self.assertTrue(others and all(r["verdict"] == "measured" for r in others), "only the victim's pair fails")

    def test_route_run_without_route_proof_fails(self):
        route_b = [cj for cj in self.plan.cost_jobs if cj["pair"] == "route" and cj["state"] == "B"]
        self.assertTrue(route_b)
        for proof, label in ((None, "no summary line"), (0, "summary says the route never ran")):
            with self.subTest(case=label):
                for cj in self.plan.cost_jobs:
                    p = os.path.join(cj["dir"], "cost.json")
                    if os.path.exists(p):
                        os.remove(p)

                def log_for(job_path, proof=proof):
                    cj = self.job_of(job_path)
                    if cj is route_b[0]:
                        return vp_log(timers=(2.0, 0.0, 0.5), route_applied=proof)
                    return self.good_log(job_path)
                rc, rows, out = self.run_cost(log_for)
                self.assertNotEqual(rc, 0)
                self.assertIn(route_b[0]["id"], out)
                key = (route_b[0]["tier"], route_b[0]["rate"], tuple(route_b[0]["out"]), "route")
                self.assertEqual(rows[key]["verdict"], "failed")


class RenderRouteProofTests(unittest.TestCase):
    """M2b route-form jobs: VpScaleRender rc 0 is not enough; the route must have fired (route summary applied > 0)."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="vp_cfd_m2bt_")
        self.a = sweep.parse_args(["render", "--work", os.path.join(self.dir, "work"), "--sweeps", "m2b", "--n-seq-masters", "1"])
        self.plan = sweep.Plan(self.a)
        self.route = [j for j in self.plan.jobs if self.plan.geom(j["geom"])["form"] == "route"]
        self.assertTrue(self.route)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def run_render(self, route_applied):
        def log_for(job_path):
            j = next(x for x in self.plan.jobs if os.path.normcase(x["dir"]) == os.path.normcase(os.path.dirname(job_path)))
            on = self.plan.geom(j["geom"])["form"] == "route"
            return vp_log(timers=(1, 0, 1), route_applied=route_applied if on else 0)
        tool = FakeTool(log_for)
        out = io.StringIO()
        with mock.patch.object(sweep.subprocess, "run", tool.run), mock.patch.object(sweep, "wait_quiet", lambda a: None), \
                contextlib.redirect_stdout(out):
            rc = sweep.render(self.a, self.plan)
        return rc, out.getvalue()

    def test_route_job_without_proof_is_flagged(self):
        for proof in (None, 0):
            with self.subTest(route_applied=proof):
                for j in self.plan.jobs:
                    p = os.path.join(j["dir"], "done.txt")
                    if os.path.exists(p):
                        os.remove(p)
                rc, out = self.run_render(proof)
                self.assertEqual(rc, 1)
                for j in self.route:
                    self.assertIn(j["id"], out.split("FAILED jobs:")[-1], "every unproven route job is listed as failed")
                    self.assertFalse(os.path.exists(os.path.join(j["dir"], "done.txt")), "an unproven route job is not marked done")

    def test_route_job_with_proof_passes(self):
        # Negative control: the same jobs with the route-fired summary are accepted.
        rc, out = self.run_render(2)
        self.assertEqual(rc, 0, out[-2000:])
        for j in self.route:
            self.assertTrue(os.path.exists(os.path.join(j["dir"], "done.txt")))


if __name__ == "__main__":
    unittest.main()
