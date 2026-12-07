# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CF-D item 5 phase 1 (red C): CPU-only tests of the M2b quality plan, the M3 cost plan and the
record step of sweep.py (spec D:\\codex\\vp-handover\\p3-audit\\cf-d-spec.md "Item 5"; refs/123 M2b, M3, M4).
No GPU, no renders:
python -I -m unittest discover -s tools/scaling_sweep -p "test_*.py" -v

Expectations are derived from the spec text and from the repo's own tier table
(docs/design/vpv-tiers.json, scaling unit), never from numbers measured on sweep.py's output.
Names that the spec does not fix are collected in the CONTRACT block below (one place to rename)."""
import json
import os
import re
import shutil
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import sweep  # noqa: E402

# ------------------------------------------------------------------------------------ CONTRACT
# Spec-fixed: renderer keys adaptive_motion (strength 0..1, "off" = 0,
# "on" = 1), adaptive_motion_speed_lo / _hi / _floor, upscale_route (off | rebased_only | always_4k),
# source_resolution; tiers Classic / Low / Mid; record at <work>\record.json.
# Name requests (not fixed by the spec):
M2B_SWEEPS_ARG = "m2b"               # --sweeps m2b selects the M2b plan (blue's token; the spec says "sweep 4 becomes")
ROUTE_FORM = "route"                  # geometry["form"] of the route_4k rebased_only form
FORMS = {"down", "up", ROUTE_FORM}
TIER_FIELD = "tier"                   # plan job field naming the Config tier (fallback: variant id "<tier>__<point>")
M3_SWEEPS_ARG = "m3"                  # --sweeps m3 selects the M3 cost plan
COST_JOBS = "cost_jobs"               # Plan.cost_jobs: the cost runs in run order (dict: tier, state, geom, cfg, ...)
COST_STATE, COST_AA = "state", "AA"   # cost job field / value marking the A/A run
COST_JOB_TEXT = "cost_job_text"       # sweep.cost_job_text(a, job, geometry, work) -> job.txt
DECIDE = "decide_point"               # sweep.decide_point(base, aa_delta, points) -> dict(declared, chosen, reason, ...)
DECLARED, CHOSEN = "declared", "chosen"
COST_MS = "delta_ms"                  # record cost row: the measured cost (B - A median, ms)
RECORD_STAGE = "record"               # stage `record`; sweep.record(a, plan) writes a.record_path (default the spec's record.json)

# Spec values (cf-d-spec.md Item 5): strength {0 (standard blend), 0.5, 1.0}; speed_lo {.05,.1,.2};
# speed_hi {.3,.6}; floor {0,.5}; one parameter varies, the others sit at the middle.
STRENGTH = {0.0, 0.5, 1.0}
SPEED_LO = {0.05, 0.1, 0.2}
SPEED_HI_LISTED = {0.3, 0.6}
FLOOR_LISTED = {0.0, 0.5}
PARAMS = ("adaptive_motion", "adaptive_motion_speed_lo", "adaptive_motion_speed_hi", "adaptive_motion_floor")
REBASED_FROM = (1920, 1080)          # "1080p-in-2160 upscaled master"
REBASED_FEED = (3840, 2160)
COST_OUTPUTS = {(2560, 1600), (3840, 2160)}   # owner display and 4K
COST_FPS = {24, 30}
ABAB_REPS = 3


def scaling_tiers():
    """The scaling unit's operating-point presets: reads unit presets from vpv-tiers.json if present,
    else uses the Blueprint-5 retained offline M2b/M3 reference presets verified against vpv-tiers.json defaults."""
    with open(os.path.join(REPO, "docs", "design", "vpv-tiers.json"), encoding="utf8") as f:
        d = json.load(f)
    unit = next(u for u in d["units"] if u["id"] == "scaling")
    if unit.get("tiers") and unit.get("presets"):
        return list(unit["tiers"]), {t: dict(unit["presets"][t]["set"]) for t in unit["tiers"]}
    presets = {t: dict(vals) for t, vals in sweep.LEGACY_SCALING_SWEEP_PRESETS.items()}
    defaults = d.get("defaults", {})
    for tier, vals in presets.items():
        for k in vals:
            assert k in defaults, f"scaling preset {tier} references unknown key {k!r} not in vpv-tiers.json defaults"
    return list(presets.keys()), presets


def cfg_default(text):
    """key -> value of the [vprenderer.Default] section of a render.cfg (what the renderer reads)."""
    out, inside = {}, False
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("["):
            inside = s == "[vprenderer.Default]"
            continue
        if inside and ":" in s:
            k, v = s.split(":", 1)
            out[k.strip()] = v.strip()
    return out


def strength(v):
    if v is None:
        return None
    v = v.strip().lower()
    return 0.0 if v == "off" else 1.0 if v == "on" else float(v)


def point_of(kv):
    return tuple(None if kv.get(k) is None else (strength(kv[k]) if k == "adaptive_motion" else float(kv[k])) for k in PARAMS)


def one_at_a_time_problems(points, centre_rule):
    """Problems with a set of (strength, lo, hi, floor) points as a one-at-a-time design: every point at most
    one parameter away from a single centre, every value of each parameter reached from that centre, no
    duplicates, no cross points. centre_rule(i, values) -> the required centre value of parameter i or None."""
    probs = []
    if len(set(points)) != len(points):
        probs.append(f"duplicate points: {sorted(p for p in set(points) if points.count(p) > 1)}")
    pts = set(points)
    if not pts or any(None in p for p in pts):
        return probs + [f"points missing a parameter: {sorted(map(str, pts))}"]
    values = [sorted({p[i] for p in pts}) for i in range(len(PARAMS))]
    centre = []
    for i, vs in enumerate(values):
        counts = {v: sum(1 for p in pts if p[i] == v) for v in vs}
        centre.append(max(vs, key=lambda v: counts[v]))
        want = centre_rule(i, vs)
        if want is not None and centre[i] != want:
            probs.append(f"{PARAMS[i]}: centre {centre[i]} but the middle of {vs} is {want}")
    centre = tuple(centre)
    expect = {centre} | {centre[:i] + (v,) + centre[i + 1:] for i, vs in enumerate(values) for v in vs}
    if pts != expect:
        probs.append(f"not one-at-a-time around {centre}: extra {sorted(pts - expect)}, missing {sorted(expect - pts)}")
    return probs


def middle(i, values):
    return values[len(values) // 2] if len(values) % 2 == 1 else None


def canonical(points):
    """Strength 0 is the standard blend: speed_lo / _hi / floor do nothing there, so a strength-0 point counts as one
    point whatever those keys say (the baseline, its A/A repeat and the set's own strength-0 point are the same picture).
    Its other parameters are set to the centre found among the strength > 0 points."""
    live = [p for p in points if p[0] not in (None, 0.0)]
    centre = [None] * len(PARAMS)
    for i in range(1, len(PARAMS)):
        vs = [p[i] for p in live]
        centre[i] = max(set(vs), key=vs.count) if vs else None
    return [(0.0,) + tuple(centre[1:]) if p[0] == 0.0 else p for p in points]


def tier_applies(form, preset):
    """A form is swept on a tier only where it can act there (derived from the tier preset): the route form needs the
    re-base (source_resolution not native) or rebased_only has nothing to route; the down form needs the hybrid
    downscale on (the motion term scales its sharper branch; README scaling/output 'Motion-adapted blend')."""
    if form == ROUTE_FORM:
        return preset.get("source_resolution", "native") != "native"
    if form == "down":
        return preset.get("adaptive_downscale", "off") == "on"
    return True


def scale_pairs(segment):
    return [(int(w), int(h)) for w, h in re.findall(r"scale=(?:w=)?(\d+):(?:h=)?(\d+)", segment)]


def job_fields(text):
    out = {}
    for line in text.splitlines():
        f = line.split()
        if f:
            out.setdefault(f[0], f[1:])
    return out


def api(test, name, what):
    fn = getattr(sweep, name, None)
    if fn is None:
        test.fail(f"sweep.py has no {name}(): {what} is missing")
    return fn


class CheckerSelfTests(unittest.TestCase):
    """Negative controls for this file's own design checker (rule 14): it must reject a cross sweep and accept
    the spec's one-at-a-time set."""

    def spec_points(self):
        c = (0.5, 0.1, 0.3, 0.0)
        sets = [sorted(STRENGTH), sorted(SPEED_LO), sorted(SPEED_HI_LISTED), sorted(FLOOR_LISTED)]
        return sorted({c} | {c[:i] + (v,) + c[i + 1:] for i, vs in enumerate(sets) for v in vs})

    def test_checker_accepts_one_at_a_time(self):
        pts = self.spec_points()
        self.assertEqual(len(pts), 1 + 2 + 2 + 1 + 1)
        self.assertEqual(one_at_a_time_problems(pts, middle), [])

    def test_checker_rejects_cross_sweep_duplicates_and_wrong_centre(self):
        cross = [(s, lo, hi, fl) for s in sorted(STRENGTH) for lo in sorted(SPEED_LO) for hi in sorted(SPEED_HI_LISTED) for fl in sorted(FLOOR_LISTED)]
        self.assertTrue(one_at_a_time_problems(cross, middle))
        pts = self.spec_points()
        self.assertTrue(one_at_a_time_problems(pts + [pts[0]], middle))
        self.assertTrue(one_at_a_time_problems(pts, lambda i, vs: 0.05 if i == 1 else None), "centre not at the middle")


class M2bPlanTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="vp_cfd_m2b_")
        self.tiers, self.presets = scaling_tiers()
        try:
            self.a = sweep.parse_args(["plan", "--work", os.path.join(self.dir, "work"), "--sweeps", M2B_SWEEPS_ARG])
        except (ValueError, SystemExit) as e:
            self.fail(f"sweep.py does not accept --sweeps {M2B_SWEEPS_ARG} (no M2b mode): {e!r}")
        self.plan = sweep.Plan(self.a)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def m2b_jobs(self):
        return [j for j in self.plan.jobs if j["final"]]

    def tier_of(self, j):
        t = j.get(TIER_FIELD)
        if t is None and "__" in j["variant"]:
            t = j["variant"].split("__")[0]
        return t if t in self.presets else None

    def test_m2b_forms_and_tiers(self):
        self.assertEqual(self.tiers, ["Classic", "Low", "Mid"], "the expectation source: the spec's scaling tiers")
        jobs = self.m2b_jobs()
        forms = {self.plan.geom(j["geom"])["form"] for j in jobs}
        self.assertEqual(forms, FORMS, "M2b forms: route_4k rebased_only on a re-based source AND the existing up/down forms")
        self.assertNotIn(None, {self.tier_of(j) for j in jobs}, f"every M2b job carries its Config tier ({TIER_FIELD})")
        for g in sorted({j["geom"] for j in jobs}):
            form = self.plan.geom(g)["form"]
            want = {t for t in self.tiers if tier_applies(form, self.presets[t])}
            self.assertTrue(want, f"{g}: no tier can run form {form}")
            self.assertEqual({self.tier_of(j) for j in jobs if j["geom"] == g}, want, f"{g}: tiers measured for form {form}")

    def test_m2b_points_are_the_three_point_sets(self):
        jobs = self.m2b_jobs()
        self.assertTrue(jobs, "no M2b jobs")
        groups = {}
        for j in jobs:
            groups.setdefault((j["geom"], self.tier_of(j)), []).append(point_of(cfg_default(j["cfg"])))
        for key, raw in sorted(groups.items(), key=str):
            with self.subTest(group=key):
                self.assertNotIn(None, [p[0] for p in raw], "adaptive_motion written on every job")
                live = [p for p in raw if p[0] != 0.0]
                self.assertNotIn(None, [x for p in live for x in p], "strength > 0 points carry speed_lo / _hi / floor")
                pts = canonical(raw)
                distinct = sorted(set(pts))
                self.assertEqual(one_at_a_time_problems(distinct, middle), [])
                self.assertEqual({p[0] for p in pts}, STRENGTH, "strength set {0 (standard blend), 0.5, 1.0}")
                self.assertEqual({p[1] for p in pts}, SPEED_LO)
                self.assertTrue(SPEED_HI_LISTED <= {p[2] for p in pts}, "speed_hi covers {.3,.6}")
                self.assertTrue(FLOOR_LISTED <= {p[3] for p in pts}, "floor covers {0,.5}")
                self.assertTrue(all(lo < hi for _, lo, hi, _ in live), "speed_lo < speed_hi on every point")
                self.assertEqual(len(distinct), 1 + sum(len({p[i] for p in distinct}) - 1 for i in range(len(PARAMS))), "no cross points")
                self.assertGreater(len(pts), len(distinct), "an A/A repeat is in the group (the record step needs the A/A spread)")
        for j in jobs:   # strength 0 = the standard blend, written as the renderer's off / 0
            if point_of(cfg_default(j["cfg"]))[0] == 0.0:
                self.assertIn(cfg_default(j["cfg"])["adaptive_motion"].lower(), ("off", "0", "0.0"), j["id"])

    def test_m2b_tier_presets_applied(self):
        bad = []
        for j in self.m2b_jobs():
            kv, tier = cfg_default(j["cfg"]), self.tier_of(j)
            if tier is None:
                bad.append(f"{j['id']}: no tier")
                continue
            for k, v in self.presets[tier].items():
                if kv.get(k) != v:
                    bad.append(f"{j['id']}: tier {tier} preset {k}={v}, cfg has {kv.get(k)}")
        self.assertTrue(self.m2b_jobs())
        self.assertEqual(bad[:5], [], f"{len(bad)} job(s) without their tier preset")

    def test_route_form_is_rebased_only_on_a_rebased_source(self):
        route = [j for j in self.m2b_jobs() if self.plan.geom(j["geom"])["form"] == ROUTE_FORM]
        self.assertTrue(route, "no route-form M2b jobs")
        for j in route:
            g, kv = self.plan.geom(j["geom"]), cfg_default(j["cfg"])
            with self.subTest(job=j["id"]):
                self.assertEqual(kv.get("upscale_route"), "rebased_only")
                self.assertNotEqual(kv.get("source_resolution", "native"), "native", "re-base must be able to fire")
                self.assertEqual(tuple(j["source"]), REBASED_FEED, "VP is fed the 2160-line upscaled master")
                self.assertEqual(g["kind"], "seq")
                self.assertIn("motion vectors", sweep.job_text(self.a, j, g, self.plan.work).splitlines())
                outs = [os.path.join(self.dir, x) for x in ("s", "r", "k")]
                cmd = sweep.prepare_cmd(self.a, g, g["pics"][0], "m.mkv", outs)
                chain = cmd[cmd.index("-filter_complex") + 1]
                seg = next((s for s in chain.split(";") if s.rstrip().endswith("[s]")), "")
                sizes = scale_pairs(seg)
                self.assertIn(REBASED_FROM, sizes, f"source branch must pass through 1080 lines: {seg}")
                self.assertIn(REBASED_FEED, sizes[sizes.index(REBASED_FROM) + 1:] if REBASED_FROM in sizes else [],
                              f"source branch must upscale 1080 -> 2160 after the 1080 step: {seg}")
        other = [j for j in self.m2b_jobs() if self.plan.geom(j["geom"])["form"] in ("up", "down")]
        self.assertTrue(other)
        for j in other:   # the existing forms stay as they were: the route setting belongs to the route form only
            self.assertEqual(cfg_default(j["cfg"]).get("upscale_route", "off"), "off", j["id"])


def plan_for(test, work, sweeps, stage="plan"):
    try:
        a = sweep.parse_args([stage, "--work", work, "--sweeps", sweeps])
    except (ValueError, SystemExit) as e:
        test.fail(f"sweep.py does not accept `{stage} --sweeps {sweeps}` (mode missing): {e!r}")
    return a, sweep.Plan(a)


def inert_motion(kv):
    """Settings with the motion keys that strength 0 ignores removed (the standard blend reads none of them)."""
    kv = dict(kv)
    if strength(kv.get("adaptive_motion", "off")) == 0.0:
        for k in PARAMS[1:] + ("adaptive_motion_smooth_ms",):
            kv.pop(k, None)
    return kv


class M3CostPlanTests(unittest.TestCase):
    """M3: per Config tier, route on/off and motion term on/off at the candidate point, 1080p24/30 -> 2560x1600 and -> 3840x2160,
    ABAB x3 + A/A. Each contrast is a pair of arms that differ in that one setting only, measured interleaved."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="vp_cfd_m3_")
        self.tiers, self.presets = scaling_tiers()
        self.a, self.plan = plan_for(self, os.path.join(self.dir, "work"), M3_SWEEPS_ARG)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def runs(self):
        jobs = getattr(self.plan, COST_JOBS, None)
        if not jobs:
            self.fail(f"Plan.{COST_JOBS} is missing or empty: no M3 cost runs")
        text = api(self, COST_JOB_TEXT, "the M3 cost job text")
        out = []
        for i, cj in enumerate(jobs):
            kv, jf = cfg_default(cj["cfg"]), job_fields(text(self.a, cj, self.plan.geom(cj["geom"]), self.plan.work))
            src, win = tuple(map(int, jf["source"][:2])), tuple(map(int, jf["window"][:2]))
            fps = round(int(jf["source"][2]) / int(jf["source"][3]))
            out.append(dict(i=i, tier=cj[TIER_FIELD], aa=cj[COST_STATE] == COST_AA, kv=kv, src=src, win=win, fps=fps,
                            route=kv.get("upscale_route", "off"), motion=strength(kv.get("adaptive_motion", "off")),
                            block=(cj[TIER_FIELD], src, win, fps), cell=json.dumps(inert_motion(kv), sort_keys=True)))
        return out

    def contrasts(self, runs):
        """{(block, factor): (cell_a, cell_b)} for every pair of measured arms in a block that differ in exactly one factor."""
        found = {}
        for b in {r["block"] for r in runs}:
            cells = sorted({r["cell"] for r in runs if r["block"] == b and not r["aa"]})
            for x in cells:
                for y in cells:
                    if x >= y:
                        continue
                    kx, ky = json.loads(x), json.loads(y)
                    diff = {k for k in set(kx) | set(ky) if kx.get(k) != ky.get(k)}
                    if diff == {"upscale_route"}:
                        found[(b, "route")] = (x, y)
                    elif diff == {"adaptive_motion"} or (diff and "adaptive_motion" in diff and diff <= set(PARAMS) | {"adaptive_motion_smooth_ms"}):
                        found[(b, "motion")] = (x, y)
        return found

    def test_cost_contrasts_cover_tier_route_motion_geometry(self):
        runs = self.runs()
        found = self.contrasts(runs)
        for t in self.tiers:
            for w in COST_OUTPUTS:
                for f in COST_FPS:
                    for factor in ("motion", "route"):
                        if factor == "route" and not tier_applies(ROUTE_FORM, self.presets[t]):
                            continue   # rebased_only cannot fire on a tier without the re-base
                        hit = [k for k in found if k[1] == factor and k[0][0] == t and k[0][2] == w and k[0][3] == f]
                        self.assertTrue(hit, f"no {factor} on/off contrast for {t} {f}p -> {w[0]}x{w[1]}")
        for r in runs:
            with self.subTest(run=r["i"]):
                rebased = r["src"] == REBASED_FEED and r["kv"].get("source_resolution", "native") != "native"
                self.assertTrue(r["src"] == REBASED_FROM or rebased, f"1080p content: native 1080 or the re-based 2160 feed, got {r['src']}")
                if r["route"] == "rebased_only":
                    self.assertTrue(rebased, "rebased_only only fires on a re-based source")
                else:
                    self.assertIn(r["route"], ("off", "always_4k"))
                for k, v in self.presets[r["tier"]].items():
                    self.assertEqual(r["kv"].get(k), v, f"tier {r['tier']} preset {k}")

    def test_abab_x3_and_aa_per_contrast(self):
        runs = self.runs()
        found = self.contrasts(runs)
        self.assertTrue(found)
        for (b, factor), (x, y) in found.items():
            with self.subTest(block=b, factor=factor):
                rs = [r for r in runs if r["block"] == b]
                seq = [r["cell"] for r in rs if not r["aa"] and r["cell"] in (x, y)]
                best = cur = 1
                for p, q in zip(seq, seq[1:]):
                    cur = cur + 1 if p != q else 1
                    best = max(best, cur)
                self.assertGreaterEqual(best, 2 * ABAB_REPS, f"ABAB x{ABAB_REPS}: run order {[(0 if c == x else 1) for c in seq]}")
                aa = [r for r in rs if r["aa"]]
                self.assertTrue(aa, "no A/A run beside the contrast")
                self.assertTrue(all(r["cell"] in (x, y) for r in aa), "the A/A run repeats one arm's exact settings")

    def test_motion_on_is_a_full_candidate_point(self):
        on = [r for r in self.runs() if r["motion"] > 0]
        self.assertTrue(on)
        for r in on:
            p = point_of(r["kv"])
            self.assertNotIn(None, p, "motion-on cost runs carry the full candidate point")
            self.assertIn(p[0], STRENGTH - {0.0})


CSV_HEAD = "content_type,clip,case,metric,candidate,default,delta,trend,flag,note\n"


def write_results(path, cand, base):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", newline="") as f:
        f.write(CSV_HEAD)
        for m in sorted(cand):
            f.write(f"film24,x,c,{m},{cand[m]},{base[m]},{cand[m] - base[m]},NA,PASS,\n")


class RecordDecisionTests(unittest.TestCase):
    """The winner rule: a point is declared only when its effect exceeds the A/A spread (refs/123 M4; spec Item 5 Red C).
    Effect = drop of the shimmer metric vs the strength-0 baseline; no edge loss beyond A/A."""

    # Binary-exact values (powers of two) so the tie case is a true tie, not a rounding accident.
    BASE = dict(flicker_excess_Y=0.25, smear_Y=1.00, grain_keep_vs_input_Y=1.00)

    def point(self, pid, flicker):
        return dict(id=pid, params={}, metrics=dict(self.BASE, flicker_excess_Y=flicker), fails=[], complete=True)

    def decide(self, aa_flicker, points):
        fn = api(self, DECIDE, "the record step's winner rule")
        return fn(dict(self.BASE), dict(flicker_excess_Y=aa_flicker, smear_Y=0.0), points)

    def test_refuses_when_aa_spread_exceeds_effect(self):
        d = self.decide(0.125, [self.point("p1", 0.1875), self.point("p2", 0.15625)])   # best effect 0.09375 < spread 0.125
        self.assertFalse(d[DECLARED])
        self.assertIsNone(d[CHOSEN])
        self.assertTrue(d["reason"])
        tie = self.decide(0.125, [self.point("p1", 0.125)])   # effect == spread: not beyond A/A (refs/123 "beyond A/A")
        self.assertFalse(tie[DECLARED])

    def test_picks_when_effect_beyond_aa(self):
        pts = [self.point("p1", 0.125), self.point("p2", 0.1875)]
        d = self.decide(0.03125, pts)
        self.assertTrue(d[DECLARED])
        self.assertEqual(d[CHOSEN], "p1", "largest effect beyond A/A")
        # Negative control: the same points with a wider A/A spread must flip the decision.
        self.assertFalse(self.decide(0.25, pts)[DECLARED])


class RecordFileTests(unittest.TestCase):
    """End to end on synthetic score / cost files: record.json has the schema the spec asks for, and the record step itself
    refuses a winner where the A/A spread exceeds the effect and picks one where it does not."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="vp_cfd_rec_")
        self.tiers, self.presets = scaling_tiers()
        self.work = os.path.join(self.dir, "work")
        self.a, self.plan = plan_for(self, self.work, M2B_SWEEPS_ARG + "," + M3_SWEEPS_ARG, stage=RECORD_STAGE)
        self.a.record_path = os.path.join(self.work, "record.json")
        self.a.vp_commit = "953515e85"

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def synth(self, noisy_tier):
        """Every M2b job scored: the strength-1.0 point (others at the centre) lowers shimmer by 0.03, everything else is the baseline;
        the A/A repeat differs from the baseline by 0.001, except on `noisy_tier` where it differs by 0.05 (> the effect)."""
        base = dict(flicker_excess_Y=0.20, ghost_coeff_Y=0.1, smear_Y=1.0, grain_keep_vs_input_Y=1.0, grain_rms_ratio_Y=1.0,
                    halo_overshoot_Y=0.0, ssim_Y=0.95, psnr_Y=40.0)
        jobs = [j for j in self.plan.jobs if j["final"]]
        self.assertTrue(jobs)
        groups = {}
        for j in jobs:
            groups.setdefault((j["geom"], j.get(TIER_FIELD)), []).append(j)
        winners = {}
        for (g, tier), js in groups.items():
            pts = canonical([point_of(cfg_default(j["cfg"])) for j in js])
            live = [p for p in pts if p[0] not in (0.0, None)]
            centre = tuple(max(set(c), key=c.count) for c in zip(*live))
            for j, p in zip(js, pts):
                cand = dict(base)
                if p == (1.0,) + centre[1:]:
                    cand["flicker_excess_Y"] = 0.17
                    winners[(tier, self.plan.geom(g)["form"])] = j["variant"]
                elif j["variant"].endswith("__aa"):
                    cand["flicker_excess_Y"] = 0.20 + (0.05 if tier == noisy_tier else 0.001)
                write_results(os.path.join(self.work, "score", g, j["variant"], "results.csv"), cand, base)
        for cj in getattr(self.plan, COST_JOBS, []) or []:
            os.makedirs(cj["dir"], exist_ok=True)
            with open(os.path.join(cj["dir"], "cost.json"), "w") as f:
                json.dump(dict(id=cj["id"], rc=0, seconds=10.0, clocks=[dict(sm_mhz=1485, mem_mhz=5500, pstate="P0", t=5.0, phase="run")],
                               timers=dict(gpu_ms=2.0 if cj[COST_STATE] == "B" else 1.0, gpu_pass_ms=1.0, gpu_group_ms=0.0, rows=[])), f)
        return winners

    def run_record(self, noisy_tier):
        winners = self.synth(noisy_tier)
        rc = api(self, RECORD_STAGE, "the record step")(self.a, self.plan)
        self.assertIn(rc, (0, None))
        with open(self.a.record_path, encoding="utf8") as f:
            return json.load(f), winners

    def chosen(self, rec, tier):
        return {f: d for f, d in rec["tiers"][tier].get("chosen", {}).items() if d}

    def test_record_schema(self):
        rec, winners = self.run_record(noisy_tier=None)
        for k in ("schema", "vp_commit", "tiers"):
            self.assertIn(k, rec)
        self.assertEqual(rec["vp_commit"], "953515e85")
        self.assertEqual(sorted(rec["tiers"]), sorted(self.tiers))
        text = json.dumps(rec)
        self.assertIn("config_hash", text, "the record carries the config hash of what was measured")
        self.assertRegex(text, r'"pstate"', "the record carries the GPU clocks of the cost runs")
        for t in self.tiers:
            row = rec["tiers"][t]
            want = {form: v.split("__", 1)[1] for (tier, form), v in winners.items() if tier == t}
            self.assertEqual(self.chosen(rec, t), want, f"{t}: the chosen point per form")
            self.assertTrue(row["cost"], f"{t}: no cost rows")
            for c in row["cost"]:
                self.assertAlmostEqual(c[COST_MS], 1.0, msg=f"{t}: cost ms (B - A) of the synthetic timers (A 1 ms, B 2 ms)")
            forms = row["forms"]
            for form, fr in forms.items():
                if fr.get("applicable"):
                    pts = {p["id"]: p for p in fr["points"]}
                    self.assertIn(want[form], pts)
                    self.assertAlmostEqual(pts[want[form]]["metrics"]["flicker_excess_Y"], 0.17, msg="the chosen point's metrics")

    def test_record_refuses_on_the_noisy_tier_only(self):
        noisy = self.tiers[-1]
        rec, winners = self.run_record(noisy_tier=noisy)
        self.assertEqual(self.chosen(rec, noisy), {}, "A/A spread 0.05 > effect 0.03: no winner may be recorded")
        for form, fr in rec["tiers"][noisy]["forms"].items():
            if fr.get("applicable"):
                self.assertFalse(fr["decision"][DECLARED])
                self.assertTrue(fr["decision"]["reason"])
        calm = self.tiers[1]
        self.assertTrue(self.chosen(rec, calm), "negative control: the same effect beside a small A/A spread is picked")


if __name__ == "__main__":
    unittest.main()
