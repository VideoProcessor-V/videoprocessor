#!/usr/bin/env python3
# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Scaling sweeps through VpScaleRender, scored by the common eval harness (tools/eval on test/eval-harness).

Sweeps: 1 downscale (hybrid w_base x faithful), 2 upscale (8b grid, direct and 2-stage route),
3 one-axis / anamorphic, 4 motion-adapted vs optimal (sequences), 5 camera model on/off (--camera-model-key,
doubles sweeps 1, 2, 4).  Stages: plan | prepare | render | score | report; each takes --dry-run.
Read-only on D:\\nn-corpus; writes only under --work.  See README.md.
  python -I tools/scaling_sweep/sweep.py plan --dry-run
"""
import argparse
import csv
import hashlib
import json
import os
import re
import shutil
import statistics
import struct
import subprocess
import sys
import time
import zlib

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
DEFAULT_WORK = r"D:\codex\scaling-sweep"
DEFAULT_HARNESS = os.path.join(REPO, "tools", "eval")   # in-tree since the harness merged
VP_ROOT = REPO   # the built train tree this script lives in
CANVAS = (3840, 2160)
SEQ_FRAMES = 24
STILL_RATE, SEQ_RATE = (24000, 1001), (24, 1)

MASTERS = [  # 4K masters (read-only corpus), same list as tools/upscale_study
    ("boat", r"D:\nn-corpus\trimmed\boat4k\reference_ffv1.mkv"),
    ("chimera", r"D:\nn-corpus\trimmed\chimera4k\reference_ffv1.mkv"),
    ("foodmarket", r"D:\nn-corpus\trimmed\foodmarket4k\reference_ffv1.mkv"),
    ("meridian", r"D:\nn-corpus\trimmed\meridian4k_existing\reference_ffv1.mkv"),
    ("sintel", r"D:\nn-corpus\trimmed\sintel4k\reference_ffv1.mkv"),
    ("sollevante", r"D:\nn-corpus\trimmed\sollevante4k\reference_ffv1.mkv"),
    ("tos", r"D:\nn-corpus\trimmed\tos4k\reference_ffv1.mkv"),
]
W_BASES = ["0", "0.1", "0.2", "0.3", "0.5", "0.7", "1.0"]
UP_W_BASES = ["0", "0.25", "0.5", "0.75", "1.0"]
AXIS_W_BASES = ["0", "1.0"]
MOTION_LO, MOTION_HI, MOTION_FLOOR, MOTION_SMOOTH = ["0.05", "0.1", "0.2"], ["0.3", "0.6"], ["0", "0.5"], ["250"]
GUARDS = ["grain_rms_ratio_Y", "grain_keep_vs_input_Y", "grain_lag1_delta_Y", "grain_lag1_vs_input_Y",
          "halo_overshoot_Y", "flicker_excess_Y", "ghost_coeff_Y", "smear_Y"]
GATING = ["psnr_Y", "ssim_Y", "lpips", "halo_overshoot_Y", "grain_rms_ratio_Y", "grain_keep_vs_input_Y",
          "flicker_excess_Y", "ghost_coeff_Y", "smear_Y"]
SWEEP_NAMES = {1: "downscale", 2: "upscale", 3: "one-axis", 4: "motion", 5: "m2b", 6: "m3-cost"}
SWEEP_TOKENS = {"m2b": 5, "m3": 6}   # --sweeps m2b,m3 (CF-D C phase 1: refs/123 M2b motion arm, M3 cost)

# --- CF-D C phase 1 (refs/123 M2b / M3 / M4, N6, N7) -------------------------------------------------------------
TIERS_JSON = os.path.join(REPO, "docs", "design", "vpv-tiers.json")
DEFAULT_TIERS = ["Classic", "Low", "Mid"]
M2B_FORMS = ["up", "down", "route"]
# M2b point sets (spec Item 5): one parameter varies, the others sit at the middle (index len // 2 of its set).
M2B_SETS = {"strength": ["0", "0.5", "1.0"], "speed_lo": ["0.05", "0.1", "0.2"], "speed_hi": ["0.3", "0.6"], "floor": ["0", "0.5"]}
M2B_KEYS = {"strength": "adaptive_motion", "speed_lo": "adaptive_motion_speed_lo", "speed_hi": "adaptive_motion_speed_hi",
            "floor": "adaptive_motion_floor"}
M2B_SMOOTH_MS = "250"
# Metrics (all from tools/eval/eval_metrics.py through eval_harness; nothing is computed here):
#   shimmer: flicker_excess_Y (flicker_excess: tile-mean temporal variance vs the reference) and ghost_coeff_Y (ghost_coeff:
#            regression on the motion mask = moving pixels); edge on moving areas: smear_Y (smear: gradient energy ratio out/ref
#            inside the dilated motion mask, < 1 = softened); grain: grain_keep_vs_input_Y (flat tiles, vs the coded input).
M2B_METRICS = ["flicker_excess_Y", "ghost_coeff_Y", "smear_Y", "grain_keep_vs_input_Y", "grain_rms_ratio_Y", "halo_overshoot_Y",
               "ssim_Y", "psnr_Y"]
# refs/123 N7 item 7: grain keep >= 0.95 on flat tiles (>= 0.90 texture, not scored by the harness), two-sided: mirrored around 1.
GRAIN_KEEP_FLAT = (0.95, 1.05)
# "No edge loss" = smear_Y falls by no more than the harness's own tolerance for it (tools/eval/eval_report.py RULES: smear near1, 0.03)
# or the A/A spread, whichever is larger.
SMEAR_TOL = 0.03
# M3 cost: rates and outputs are TOOL geometry lists (the product derives them); ABAB x3 + one A/A run per pair.
COST_RATES = [24, 30]
COST_OUTPUTS = [(2560, 1600), (3840, 2160)]
COST_REPS = 3
REBASE_FROM = (1920, 1080)   # M2b route / M3 re-based sources: the master is cut to this, then upscaled to the 2160 container
RECORD_SCHEMA = "cfd-m2b-m4/1"
DEFAULT_RECORD = r"D:\codex\scaling-sweep\cfd-m2b-m4\record.json"


def load_settings():
    with open(os.path.join(HERE, "sweep_settings.json"), encoding="utf8") as f:
        return json.load(f)


S = load_settings()


def split_shaders(d):
    d = dict(d)
    return d, d.pop("shaders", [])


def refuse_work(path):
    """None when --work is acceptable, else the refusal text (E:, F: and D:\\nn-corpus are read-only sources)."""
    p = os.path.abspath(path).replace("/", "\\").lower().rstrip("\\")
    if p.startswith(("e:\\", "f:\\")) or p in ("e:", "f:") or p == r"d:\nn-corpus" or p.startswith("d:\\nn-corpus\\"):
        return "refusing: --work must not be on E:, F: or under D:\\nn-corpus (read-only sources)"
    return None


def vtag(x):
    return str(x).replace(".", "p")


def even(x):
    return int(round(x / 2)) * 2


def route_size(src):
    """Stage 1 of the route: 2x the source, capped at 3840x2160 (aspect kept)."""
    s = min(2.0, CANVAS[0] / src[0], CANVAS[1] / src[1])
    return even(src[0] * s), even(src[1] * s)


# ------------------------------------------------------------------------------------ variants
def _V(vid, sweep, stages, base, kind="direct"):
    return dict(id=vid, sweep=sweep, kind=kind, stages=stages, base=base)   # stages: [(settings, shaders), ...]


def down_stage(w, faithful="ortho", adaptive="on", shaders=True):
    d, sh = split_shaders(S["down"])
    d.update(adaptive_downscale=adaptive, adaptive_w_base=w, adaptive_faithful=faithful)
    return d, (sh if shaders else [])


def up_stage(w, sr="on", light="linear", adaptive="on", upscaler=None, shaders=True):
    u, sh = split_shaders(S["up"])
    u.update(adaptive_upscale=adaptive, adaptive_upscale_w_base=w, adaptive_upscale_superres_scale=sr, upscale_light=light)
    if upscaler:
        u["upscaler"] = upscaler
    return u, (sh if shaders else [])


def up_control():
    return up_stage("1.0", adaptive="off", upscaler="ewa_lanczossharp", shaders=False)


def variants_down():
    v = [_V("ctrl_lanczos", 1, [down_stage("0.2", adaptive="off", shaders=False)], "ctrl_lanczos"),
         _V("ssim_only", 1, [down_stage("0.2", adaptive="off")], "ctrl_lanczos")]
    for faithful in ("auto", "ortho"):
        for w in W_BASES:
            v.append(_V(f"w{vtag(w)}_{faithful}", 1, [down_stage(w, faithful)], "ctrl_lanczos"))
    return v


def variants_up(sweep, down_w):
    """Direct 8b grid + the 2-stage route (stage 1 = the same 8b settings, stage 2 = hybrid downscale at down_w)."""
    ws = UP_W_BASES if sweep == 2 else AXIS_W_BASES
    lights = ("linear", "gamma") if sweep == 2 else ("linear",)
    v = [_V("ctrl_ewa", sweep, [up_control()], "ctrl_ewa")]
    if sweep == 2:
        v.append(_V("r_ctrl_ewa", sweep, [up_control(), down_stage(down_w)], "ctrl_ewa", "route"))
    for w in ws:
        for sr in ("on", "off"):
            for light in lights:
                n = f"w{vtag(w)}_sr{sr}_{light}"
                st = up_stage(w, sr, light)
                v.append(_V("d_" + n, sweep, [st], "ctrl_ewa"))
                if sweep == 2:
                    v.append(_V("r_" + n, sweep, [st, down_stage(down_w)], "ctrl_ewa", "route"))
    return v


def variants_motion(form, best_w):
    stage = (lambda **k: down_stage(best_w, **k)) if form == "down" else (lambda **k: up_stage(best_w, **k))
    base, sh = stage()
    v = [_V("opt", 4, [(dict(base, adaptive_motion="off"), sh)], "opt")]
    for lo in MOTION_LO:
        for hi in MOTION_HI:
            if float(lo) >= float(hi):
                continue
            for fl in MOTION_FLOOR:
                for sm in MOTION_SMOOTH:
                    s = dict(base, adaptive_motion="on", adaptive_motion_speed_lo=lo, adaptive_motion_speed_hi=hi,
                             adaptive_motion_floor=fl, adaptive_motion_smooth_ms=sm)
                    v.append(_V(f"am_lo{vtag(lo)}_hi{vtag(hi)}_fl{vtag(fl)}_sm{sm}", 4, [(s, sh)], "opt"))
    return v


# Reference scaling operating points retained for offline M2b/M3 sweeps after Blueprint 5 removed UI tiers.
LEGACY_SCALING_SWEEP_PRESETS = {
    "Classic": {"source_resolution": "native", "adaptive_downscale": "off"},
    "Low": {"source_resolution": "auto", "adaptive_downscale": "off"},
    "Mid": {"source_resolution": "auto", "adaptive_downscale": "on", "adaptive_w_base": "0.2"},
}


def load_tier_presets(path=TIERS_JSON):
    """{tier: {key: value}}: scaling sweep operating points (reads presets from path if present, else canonical set)."""
    with open(path, encoding="utf8") as f:
        data = json.load(f)
    unit = next(u for u in data["units"] if u.get("id") == "scaling")
    presets = unit.get("presets") or {}
    if presets:
        return {t: dict(p["set"]) for t, p in presets.items()}
    return {t: dict(vals) for t, vals in LEGACY_SCALING_SWEEP_PRESETS.items()}


def form_settings(form, tier_set, best_w):
    """-> (settings, shaders) of one scaling form under a tier preset, before any motion term.
    up = hybrid upscale; down = hybrid downscale; route = real VP route (upscale_route rebased_only: the re-based picture is
    upscaled before the output scaler; stage 1 settings = the 8b upscale, then the hybrid downscale when the tier has it on)."""
    if form == "up":
        s, sh = up_stage(best_w)
    elif form == "down":
        s, sh = down_stage(best_w)
    else:
        s, sh = up_stage(best_w)
        if tier_set.get("adaptive_downscale") == "on":
            d, dsh = down_stage(best_w)
            s.update(d)
            sh = sh + dsh
        s["upscale_route"] = "rebased_only"
    s.update(tier_set)
    return s, list(sh)


def m2b_applicable(form, tier_set):
    """(True, "") or (False, reason): a motion term that has no hybrid stage to adapt, or a route without a re-base, is not swept."""
    if form == "down" and tier_set.get("adaptive_downscale") != "on":
        return False, "tier has the hybrid downscale off: no motion term to adapt"
    if form == "route" and tier_set.get("source_resolution") != "auto":
        return False, "tier does not re-base (source_resolution native): upscale_route rebased_only has nothing to route"
    return True, ""


def m2b_points():
    """The M2b 3-point sets: one parameter varies over its set, the others at the middle. -> [dict(id, params, varied)], centre first."""
    mid = {k: v[len(v) // 2] for k, v in M2B_SETS.items()}
    pts = {}

    def add(params, varied):
        pid = "st{strength}_lo{speed_lo}_hi{speed_hi}_fl{floor}".format(**{k: vtag(v) for k, v in params.items()})
        pts.setdefault(pid, dict(id=pid, params=dict(params), varied=[]))["varied"].append(varied)
    add(mid, "centre")
    for k, vals in M2B_SETS.items():
        for v in vals:
            add(dict(mid, **{k: v}), k)
    return list(pts.values())


def motion_settings(base, params):
    s = dict(base)
    s.update({M2B_KEYS[k]: v for k, v in params.items()})
    s["adaptive_motion_smooth_ms"] = M2B_SMOOTH_MS
    return s


def variants_m2b(form, tiers, best_w, presets=None):
    """Per tier: `opt` (adaptive_motion off = the baseline), `aa` (the same settings again: the A/A spread) and one variant per
    M2b point. Variant ids are `<tier>__<point>`; each variant's baseline is `<tier>__opt`. Tiers where the form does not apply give none."""
    presets = presets or load_tier_presets()
    out = []
    for tier in tiers:
        tset = presets[tier]
        if not m2b_applicable(form, tset)[0]:
            continue
        base, sh = form_settings(form, tset, best_w)
        for vid, extra in [("opt", dict(adaptive_motion="off")), ("aa", dict(adaptive_motion="off"))] + \
                [(p["id"], motion_settings({}, p["params"])) for p in m2b_points()]:
            v = _V(f"{tier}__{vid}", 5, [(dict(base, **extra), sh)], f"{tier}__opt")
            v.update(tier=tier, point=vid)
            out.append(v)
    return out


def camera_expand(variants, key):
    out = []
    for v in variants:
        for state in ("off", "on"):
            c = dict(v, id=f"{v['id']}__cm_{state}", base=f"{v['base']}__cm_{state}",
                     stages=[(dict(s, **{key: state}), sh) for s, sh in v["stages"]])
            out.append(c)
    return out


# ------------------------------------------------------------------------------------ geometries
def make_pics(a, geom_id, masters, kind):
    pics, off = [], 0
    for mid in masters:
        frames = [(a.seq_start.get(mid, 24), SEQ_FRAMES)] if kind == "seq" else [(f, 1) for f in a.stills]
        for f, n in frames:
            pics.append(dict(tag=f"{mid}_f{f:03d}", master=mid, frame=f, n=n, offset=off))
            off += n
    return pics


def geometries(a):
    n_still = [m[0] for m in MASTERS[:a.n_masters]]
    n_seq = [m[0] for m in MASTERS[:a.n_seq_masters]]
    g = []

    def add(gid, sweep, form, kind, src, out, window=None, masters=None, **extra):
        g.append(dict(id=gid, sweep=sweep, form=form, kind=kind, src=src, out=out, window=window or out,
                      pics=make_pics(a, gid, masters or n_still, kind), **extra))
    for o in ((2560, 1440), (1920, 1080)):
        add(f"s1_down_{o[0]}x{o[1]}", 1, "down", "still", CANVAS, o)
    for s in ((1920, 1080), (2560, 1440), (1280, 720)):
        add(f"s2_up_{s[0]}x{s[1]}_2560x1440", 2, "up", "still", s, (2560, 1440))
    add("s2_up_1920x1080_win2560x1600", 2, "up", "still", (1920, 1080), (2560, 1440), (2560, 1600))
    for tag, s in (("v_only", (2560, 1080)), ("h_only", (1920, 1440)), ("anamorphic", (2048, 1080))):
        add(f"s3_{tag}_{s[0]}x{s[1]}_2560x1440", 3, "up", "still", s, (2560, 1440))
    for m in n_seq:
        add(f"s4_down_{m}", 4, "down", "seq", CANVAS, (2560, 1440), masters=[m])
        add(f"s4_up_{m}", 4, "up", "seq", (1920, 1080), (2560, 1440), masters=[m])
    for m in n_seq:   # M2b: pans on the master; route = a 1080p picture upscaled into a 2160 container (the re-base must fire)
        add(f"m2b_up_{m}", 5, "up", "seq", (1920, 1080), (2560, 1440), masters=[m])
        add(f"m2b_down_{m}", 5, "down", "seq", CANVAS, (2560, 1440), masters=[m])
        add(f"m2b_route_{m}", 5, "route", "seq", CANVAS, (2560, 1440), masters=[m], rebase_from=REBASE_FROM)
    for kind, src, extra in (("nat", (1920, 1080), {}), ("rb", CANVAS, dict(rebase_from=REBASE_FROM))):   # M3: one sequence per source kind
        add(f"m3_{kind}", 6, "route" if extra else "up", "seq", src, COST_OUTPUTS[0], masters=n_seq[:1], **extra)
    return [x for x in g if x["sweep"] in a.sweeps]


def geom_variants(a, g):
    if g["sweep"] == 1:
        v = variants_down()
    elif g["sweep"] in (2, 3):
        v = variants_up(g["sweep"], a.down_w_base)
    elif g["sweep"] == 5:
        return variants_m2b(g["form"], a.tiers, a.best_w_base, a.tier_presets)
    elif g["sweep"] == 6:
        return []   # M3 jobs are built by Plan.cost_plan, not scored
    else:
        v = variants_motion(g["form"], a.best_w_base)
    if a.camera_model_key and g["sweep"] in (1, 2, 4):
        v = camera_expand(v, a.camera_model_key)
    return v


# ------------------------------------------------------------------------------------ job / cfg text
def cfg_text(settings, viewport=None):
    kv = dict(S["common"])
    kv.update(settings)
    kv["source_resolution"] = settings.get("source_resolution", "native")   # M2b/M3 tiers set "auto" so the re-base can fire
    body = [f"{k}: {v}" for k, v in kv.items()]
    lines = ["[general]", "persist_profile_selection: false", "[vprenderer]"] + body + ["[vprenderer.Default]"] + body
    if viewport:   # the geometry's screen profile (the first named viewport profile is the default)
        lines += ["[vprenderer.viewport.sweep]", "label: sweep"] + [f"{k}: {v}" for k, v in viewport.items()]
        lines += ["[vprenderer.zoom.sweep]", "label: sweep", "automatic_crop: false"]
    return "\n".join(lines) + "\n" + S["shader_sections"] + "\n"


def src_raw(work, g, pic):
    return os.path.join(work, "src", g["id"], pic["tag"] + ".y16")


def stage1_raw(work, g, vid, pic):
    return os.path.join(work, "stage1", g["id"], vid, pic["tag"] + ".y16")


def job_text(a, j, g, work):
    d = j["dir"]
    seq = g["kind"] == "seq"
    rate = SEQ_RATE if seq else STILL_RATE
    L = [f"dll {a.renderer_dll}", f"config {os.path.join(d, 'render.cfg')}", f"shots {os.path.join(d, 'shots')}",
         f"result {os.path.join(d, 'result.txt')}", f"log {os.path.join(d, 'vp.log')}",
         f"source {j['source'][0]} {j['source'][1]} {rate[0]} {rate[1]}", f"window {j['window'][0]} {j['window'][1]}", f"hold {a.hold}"]
    if j["shaders"]:
        L.append("shaders " + " ".join(j["shaders"]))
    L.append(f"require_adapter {S['adapter']}")
    for h in j["hooks"]:
        L.append(f"require_hook {h}")
    if seq:
        L += ["motion vectors", "capture per_frame", f"settle {a.settle}", f"require_motion {a.require_motion}"]
    for i, pic in enumerate(g["pics"]):
        p = stage1_raw(work, g, j["variant"], pic) if j["feed"] == "stage1" else src_raw(work, g, pic)
        if seq:
            L.append(f"picture_seq {pic['tag']} {p} {pic['n']}")
        else:
            if i == 0:   # warm-up so VP's kernel identification and latch see evidence first
                L.append(f"picture warmup {p} 1")
            L.append(f"picture {pic['tag']} {p} 1")
    return "\n".join(L) + "\n"


def hooks_for(shaders):
    names = {"ssim_downscaler": "SSimDownscaler.glsl", "fsrcnnx": "FSRCNNX_x2_16-0-4-1.glsl", "ssim_superres": "SSimSuperRes.glsl"}
    return sorted({h for sh in shaders for k, h in names.items() if sh.endswith(k)})


class Plan:
    def __init__(self, a):
        self.a = a
        self.work = os.path.abspath(a.work)
        self.geoms = geometries(a)
        self.jobs, self.problems = [], []
        for g in self.geoms:
            for v in geom_variants(a, g):
                for si, (settings, shaders) in enumerate(v["stages"]):
                    last = si == len(v["stages"]) - 1
                    jid = f"{g['id']}__{v['id']}__s{si + 1}"
                    first_route = v["kind"] == "route" and si == 0
                    window = route_size(g["src"]) if first_route else g["window"]
                    self.jobs.append(dict(id=jid, dir=os.path.join(self.work, "vp", jid), geom=g["id"], variant=v["id"], stage=si + 1,
                                          final=last, base=v["base"], feed="stage1" if si == 1 else "delivered",
                                          source=list(route_size(g["src"]) if si == 1 else g["src"]), window=list(window),
                                          shaders=shaders, hooks=hooks_for(shaders), cfg=cfg_text(settings, g.get("viewport")),
                                          tier=v.get("tier"), point=v.get("point")))
        self.cost_jobs = self.cost_plan()
        self.check()

    def cost_plan(self):
        """M3: per tier x rate x output x pair, ABABAB + one extra A (the A/A run). pair `motion` = motion term off (A) / on at the candidate
        point (B), route off, 1080p source; pair `route` = upscale_route off (A) / rebased_only (B), motion at the candidate, re-based source."""
        a = self.a
        jobs = []
        if 6 not in a.sweeps:
            return jobs
        for tier in a.tiers:
            tset = a.tier_presets[tier]
            for rate in COST_RATES:
                for out in COST_OUTPUTS:
                    for pair in ("motion", "route"):
                        form = "up" if pair == "motion" else "route"
                        if not m2b_applicable(form, tset)[0]:
                            continue
                        g = self.geom("m3_nat" if pair == "motion" else "m3_rb")
                        base, sh = form_settings(form, tset, a.best_w_base)
                        on = motion_settings(base, a.candidate_point)
                        if pair == "motion":
                            states = {"A": dict(base, adaptive_motion="off"), "B": on}
                        else:
                            states = {"A": dict(on, upscale_route="off"), "B": on}
                        order = [("A", 1), ("B", 1), ("A", 2), ("B", 2), ("A", 3), ("B", 3), ("AA", 0)]
                        for state, rep in order:
                            label = state if state == "AA" else f"{state}{rep}"
                            jid = f"m3__{tier}__{rate}p__{out[0]}x{out[1]}__{pair}__{label}"
                            jobs.append(dict(id=jid, dir=os.path.join(self.work, "vp", jid), geom=g["id"], tier=tier, rate=rate, out=list(out),
                                             pair=pair, label=label, state=state, source=list(g["src"]), window=list(out), shaders=sh,
                                             hooks=hooks_for(sh), cfg=cfg_text(states["A" if state == "AA" else state])))
        return jobs

    def geom(self, gid):
        return next(g for g in self.geoms if g["id"] == gid)

    def check(self):
        a = self.a
        for t, p in (("ffmpeg", a.ffmpeg), ("VpScaleRender", a.render_tool), ("renderer DLL", a.renderer_dll), ("eval harness", os.path.join(a.harness, "eval_harness.py"))):
            if not (p and os.path.exists(p)):
                self.problems.append(f"{t} not found: {p}")
        for _, p in MASTERS[:max(a.n_masters, a.n_seq_masters)]:
            if not os.path.exists(p):
                self.problems.append(f"master missing: {p}")
        for gid in {j["geom"] for j in self.jobs}:
            ids = [j["id"] for j in self.jobs if j["geom"] == gid]
            if len(ids) != len(set(ids)):
                self.problems.append(f"duplicate job ids in {gid}")

    def estimate(self):
        a = self.a
        per = {}
        for sw in sorted({g["sweep"] for g in self.geoms}):
            gs = [g for g in self.geoms if g["sweep"] == sw]
            jobs = [j for j in self.jobs if self.geom(j["geom"])["sweep"] == sw]
            gpu = sum(15 + (3 + 0.6 * SEQ_FRAMES if self.geom(j["geom"])["kind"] == "seq" else (len(self.geom(j["geom"])["pics"]) + 1) * (a.hold + 0.3)) for j in jobs)
            runs = sum(1 for j in jobs if j["final"])
            frames = sum(sum(p["n"] for p in self.geom(j["geom"])["pics"]) for j in jobs if j["final"])
            per[sw] = dict(name=SWEEP_NAMES[sw], geometries=len(gs), variants=len({j["variant"] for j in jobs}), jobs=len(jobs),
                           scored_variant_geometries=runs, scored_frames=frames, gpu_h=round(gpu / 3600, 2),
                           score_cpu_h=round((runs * 8 + frames * 3) / 3600, 2))
            if sw == 6:   # M3: unscored timing runs; every run = start-up + hold + settle
                per[sw].update(jobs=len(self.cost_jobs), gpu_h=round(len(self.cost_jobs) * (15 + a.cost_hold + a.settle + 2) / 3600, 2))
        return per


# ------------------------------------------------------------------------------------ PNG / capture conversion
def _png_chunks(data):
    pos = 8
    while pos < len(data):
        n, typ = struct.unpack(">I4s", data[pos:pos + 8])
        yield typ, data[pos + 8:pos + 8 + n]
        pos += 12 + n


def write_png16(path, rgb):
    """Minimal 16-bit RGB PNG writer (filter 0); rgb is uint16 (h, w, 3)."""
    h, w, _ = rgb.shape
    raw = b"".join(b"\x00" + rgb[y].astype(">u2").tobytes() for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 16, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


def _read_png_py(path):
    """Fallback 16-bit RGB/RGBA PNG decoder (numpy; filters 3/4 are per-byte and slow: use cv2 for real captures). Returns the first channel (R) as uint16."""
    with open(path, "rb") as fh:
        data = fh.read()
    ihdr, idat = None, b""
    for typ, d in _png_chunks(data):
        if typ == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", d)
        elif typ == b"IDAT":
            idat += d
    w, h, depth, ctype = ihdr[:4]
    if depth != 16 or ctype not in (2, 6):
        raise ValueError("fallback PNG reader handles 16-bit RGB/RGBA only")
    bpp = 6 if ctype == 2 else 8
    raw = np.frombuffer(zlib.decompress(idat), np.uint8).reshape(h, 1 + w * bpp)
    prev = np.zeros(w * bpp, np.int32)
    img = np.zeros((h, w * bpp), np.uint8)
    for y in range(h):
        f, line = raw[y, 0], raw[y, 1:].astype(np.int32)
        if f == 0:
            cur = line
        elif f == 2:
            cur = (line + prev) & 255
        else:   # 1 sub, 3 average, 4 paeth: sequential in the previous bytes of the same row
            cur = np.zeros(w * bpp, np.int32)
            for i in range(w * bpp):
                a_ = cur[i - bpp] if i >= bpp else 0
                b_ = prev[i]
                c_ = prev[i - bpp] if i >= bpp else 0
                if f == 1:
                    p = a_
                elif f == 3:
                    p = (a_ + b_) >> 1
                else:
                    pa, pb, pc = abs(b_ - c_), abs(a_ - c_), abs(a_ + b_ - 2 * c_)
                    p = a_ if pa <= pb and pa <= pc else (b_ if pb <= pc else c_)
                cur[i] = (line[i] + p) & 255
        img[y] = cur
        prev = cur
    px = img.reshape(h, w, bpp // 2, 2)
    return (px[..., 0, 0].astype(np.uint16) << 8) | px[..., 0, 1]


def read_png_r(path):
    """The R channel of a 16-bit capture PNG as uint16 (cv2 when present, else the fallback decoder)."""
    try:
        import cv2
        img = cv2.imread(path, cv2.IMREAD_UNCHANGED)
        if img is not None and img.dtype == np.uint16:
            return img[..., 2]
    except ImportError:
        pass
    return _read_png_py(path)


def png_to_luma_codes(path):
    """VP's rendered-output capture (R10 code << 6 in 16 bits, grey picture) -> limited-range 10-bit luma codes
    (same mapping as tools/upscale_study export_stage1)."""
    r10 = (read_png_r(path) >> 6).astype(np.float64)
    return np.clip(np.round(r10 * 876.0 / 1023.0 + 64.0), 0, 1023).astype("<u2")


def yuv420p10_bytes(Y):
    h, w = Y.shape
    c = np.full(((h + 1) // 2, (w + 1) // 2), 512, "<u2")
    return Y.astype("<u2").tobytes() + c.tobytes() * 2


def pad_codes(Y, window):
    """Centre a picture on a window-sized canvas of limited black (code 64)."""
    h, w = Y.shape
    W, H = window
    if (w, h) == (W, H):
        return Y
    out = np.full((H, W), 64, "<u2")
    y0, x0 = (H - h) // 2, (W - w) // 2
    out[y0:y0 + h, x0:x0 + w] = Y
    return out


def result_rows(result_path):
    """-> [(tag, frame_index, png)] of ok captures (warm-up and unmatched captures dropped)."""
    rows = []
    if not os.path.exists(result_path):
        return rows
    for line in open(result_path, encoding="utf8", errors="replace"):
        f = line.split()
        if len(f) >= 7 and f[6] == "ok" and f[0] not in ("warmup", "-") and os.path.exists(f[2]):
            rows.append((f[0], int(f[1]), f[2]))
    return rows


def write_capture_dir(out_dir, g, rows, vp_commit="", config_hash=""):
    """rows from result_rows -> NNNNNN.yuv (Y from the capture, chroma 512) + capture.json (schema 1) keyed by the geometry's global frame index."""
    os.makedirs(out_dir, exist_ok=True)
    pics = {p["tag"]: p for p in g["pics"]}
    frames = []
    for tag, idx, png in sorted(rows, key=lambda r: (pics[r[0]]["offset"] + r[1]) if r[0] in pics else 1 << 30):
        if tag not in pics or idx >= pics[tag]["n"]:
            continue
        gi = pics[tag]["offset"] + idx
        name = f"{gi:06d}.yuv"
        with open(os.path.join(out_dir, name), "wb") as f:
            f.write(yuv420p10_bytes(png_to_luma_codes(png)))
        frames.append(dict(file=name, source_frame_index=gi))
    meta = dict(schema=1, producer="VpScaleRender", vp_commit=vp_commit, config_hash=config_hash, width=g["window"][0], height=g["window"][1],
                pix_fmt="yuv420p10le", bitdepth=10, range="limited", matrix="709", transfer="sdr", fps=24.0, frames=frames)
    with open(os.path.join(out_dir, "capture.json"), "w", newline="\n") as f:
        json.dump(meta, f, indent=1)
    return meta


def suite_json(g, work):
    """Harness suite for one geometry, protocol `same`; master = ideal-resampled reference, coded = plain Catmull-Rom (the 'input' of the *_vs_input gates)."""
    def src(kind):
        return dict(kind="raw", path=os.path.join(work, kind, g["id"] + ".yuv").replace("\\", "/"), width=g["window"][0], height=g["window"][1],
                    pix_fmt="yuv420p10le", fps=24.0)
    cases = []
    for p in g["pics"]:
        cases.append(dict(id=f"{g['id']}__{p['tag']}", content_type="film24", clip=p["master"], case=f"{g['id']}__{p['tag']}", protocol="same",
                          frames=p["n"], master=dict(src("ref"), start=p["offset"]), coded=dict(src("coded"), start=p["offset"])))
    return dict(name=g["id"], description=f"scaling sweep {SWEEP_NAMES[g['sweep']]}: {g['src']} -> {g['out']} in window {g['window']}", cases=cases)


# ------------------------------------------------------------------------------------ prepare
def run_or_print(a, cmd, out):
    if a.dry_run:
        print("   ", " ".join(f'"{c}"' if " " in c else c for c in cmd))
        return
    if os.path.exists(out) and os.path.getsize(out) > 0:
        return
    os.makedirs(os.path.dirname(out), exist_ok=True)
    subprocess.run(cmd, check=True)


def prepare_cmd(a, g, pic, master_path, outs):
    """One ffmpeg per picture: master -> fitted+padded 3840x2160 canvas -> (source raw, reference raw, coded raw), luma only."""
    sel = f"between(n\\,{pic['frame']}\\,{pic['frame'] + pic['n'] - 1})"
    sw, sh = g["src"]
    ow, oh = g["out"]
    rb = g.get("rebase_from")   # a re-based source: the master cut to rb (a 1080p picture), then upscaled like a player does (bicubic)
    to_src = (f"scale={rb[0]}:{rb[1]}:flags=lanczos,scale={sw}:{sh}:flags=bicubic" if rb else f"scale={sw}:{sh}:flags=lanczos")
    fit = (f"scale={CANVAS[0]}:{CANVAS[1]}:force_original_aspect_ratio=increase:flags=lanczos,crop={CANVAS[0]}:{CANVAS[1]}" if g.get("fill") else
           f"scale={CANVAS[0]}:{CANVAS[1]}:force_original_aspect_ratio=decrease:flags=lanczos,pad={CANVAS[0]}:{CANVAS[1]}:(ow-iw)/2:(oh-ih)/2")
    chain = (f"[0:v]select={sel},{fit},format=yuv420p10le,extractplanes=y,split=3[a][b][c];"
             f"[a]{to_src}[s];[b]scale={ow}:{oh}:flags=lanczos[r];[c]scale={ow}:{oh}:flags=bicubic:param0=0:param1=0.5[k]")
    # ffmpeg 9: -fps_mode is an output option (before each output); extractplanes needs a fixed input format.
    cmd = [a.ffmpeg, "-y", "-v", "error", "-threads", str(a.threads), "-i", master_path, "-filter_complex", chain]
    for label, path in zip("srk", outs):
        cmd += ["-map", f"[{label}]", "-fps_mode", "passthrough", "-frames:v", str(pic["n"]), "-f", "rawvideo", "-pix_fmt", "gray10le", path]
    return cmd


def encode_cmds(a, g, pic, raw):
    """Optional HEVC round trip of the (already ideally downscaled) source, GOP-bearing like a stream."""
    w, h = g["src"]
    mp4 = raw + ".mp4"
    enc = [a.ffmpeg, "-y", "-v", "error", "-f", "rawvideo", "-pix_fmt", "gray10le", "-s", f"{w}x{h}", "-r", "24", "-i", raw, "-c:v", "libx265",
           "-pix_fmt", "gray10", "-b:v", f"{a.encode_kbps}k", "-g", "48", "-bf", "3", "-x265-params", "pools=1:frame-threads=1", mp4]
    dec = [a.ffmpeg, "-y", "-v", "error", "-i", mp4, "-f", "rawvideo", "-pix_fmt", "gray10le", raw + ".dec"]
    return enc, dec


def assemble(work, g, kind):
    """Per-picture luma raws -> one planar yuv420p10le file per geometry (picture centred in the window, chroma 512)."""
    out = os.path.join(work, kind, g["id"] + ".yuv")
    if os.path.exists(out):
        return
    os.makedirs(os.path.dirname(out), exist_ok=True)
    ow, oh = g["out"]
    with open(out, "wb") as f:
        for p in g["pics"]:
            raw = np.fromfile(os.path.join(work, "pre", kind, g["id"], p["tag"] + ".y16"), "<u2").reshape(p["n"], oh, ow)
            for fr in raw:
                f.write(yuv420p10_bytes(pad_codes(fr, g["window"])))


def prepared(plan):
    """The geometries whose prepare output (suite + ref + coded) is missing."""
    return [g["id"] for g in plan.geoms if not all(os.path.exists(p) for p in (
        os.path.join(plan.work, "suites", g["id"] + ".json"), os.path.join(plan.work, "ref", g["id"] + ".yuv"),
        os.path.join(plan.work, "coded", g["id"] + ".yuv")))]


def prepare(a, plan):
    """Returns 0, or 1 after printing every failed picture (partial outputs removed; nothing assembled for it)."""
    masters = dict(MASTERS)
    failed = []
    for g in plan.geoms:
        ok = True
        for p in g["pics"]:
            outs = [src_raw(plan.work, g, p)] + [os.path.join(plan.work, "pre", k, g["id"], p["tag"] + ".y16") for k in ("ref", "coded")]
            try:
                if not a.dry_run:
                    for o in outs:   # every output's folder (ffmpeg opens all three)
                        os.makedirs(os.path.dirname(o), exist_ok=True)
                run_or_print(a, prepare_cmd(a, g, p, masters[p["master"]], outs), outs[0])
            except (subprocess.CalledProcessError, OSError) as e:
                print(f"PREPARE FAILED {g['id']} {p['tag']}: {e}", flush=True)
                for o in outs:
                    if os.path.exists(o):
                        os.remove(o)
                failed.append(f"{g['id']}/{p['tag']}")
                ok = False
                continue
            if a.encode_kbps and g["sweep"] in (2, 4, 5) and g["form"] == "up":
                enc, dec = encode_cmds(a, g, p, outs[0])
                if a.dry_run:
                    print("   ", " ".join(enc), "\n   ", " ".join(dec))
                elif not os.path.exists(outs[0] + ".dec"):
                    subprocess.run(enc, check=True)
                    subprocess.run(dec, check=True)
                    os.replace(outs[0] + ".dec", outs[0])
        if a.dry_run:
            print(f"    assemble {g['id']}: ref/ coded/ yuv + suites/{g['id']}.json")
            continue
        if not ok:
            continue
        for kind in ("ref", "coded"):
            assemble(plan.work, g, kind)
        os.makedirs(os.path.join(plan.work, "suites"), exist_ok=True)
        with open(os.path.join(plan.work, "suites", g["id"] + ".json"), "w", newline="\n") as f:
            json.dump(suite_json(g, plan.work), f, indent=1)
    if failed:
        print("PREPARE FAILED for", len(failed), "picture(s); render/score refuse until prepare succeeds:", *failed, sep="\n  ")
        return 1
    return 0


# ------------------------------------------------------------------------------------ render
def busy_processes():
    try:
        out = subprocess.run(["tasklist", "/FO", "CSV"], capture_output=True, text=True).stdout
    except OSError:
        return []
    names = re.findall(r'^"([^"]+)"', out, re.M)
    return sorted({n for n in names if n.lower().startswith(("vstest", "testhost", "videoprocessor.exe", "videoprocessor-test", "vpscalerender"))})


def wait_quiet(a):
    """Never kills anything: waits while another test / VP / render process holds the GPU."""
    while not a.dry_run:
        b = busy_processes()
        if not b:
            return
        print("waiting: busy:", ", ".join(b), flush=True)
        time.sleep(60)


def write_jobs(plan):
    for cj in plan.cost_jobs:
        os.makedirs(cj["dir"], exist_ok=True)
        with open(os.path.join(cj["dir"], "render.cfg"), "w", newline=chr(10)) as f:
            f.write(cj["cfg"])
        with open(os.path.join(cj["dir"], "job.txt"), "w", newline=chr(10)) as f:
            f.write(cost_job_text(plan.a, cj, plan.geom(cj["geom"]), plan.work))
    for j in plan.jobs:
        os.makedirs(j["dir"], exist_ok=True)
        with open(os.path.join(j["dir"], "render.cfg"), "w", newline="\n") as f:
            f.write(j["cfg"])
        with open(os.path.join(j["dir"], "job.txt"), "w", newline="\n") as f:
            f.write(job_text(plan.a, j, plan.geom(j["geom"]), plan.work))
    with open(os.path.join(plan.work, "plan.json"), "w", newline="\n") as f:
        json.dump(dict(geoms=plan.geoms, jobs=[{k: v for k, v in j.items() if k != "cfg"} for j in plan.jobs],
                       cost_jobs=[{k: v for k, v in j.items() if k != "cfg"} for j in plan.cost_jobs], estimate=plan.estimate()), f, indent=1)


def export_stage1(plan, j):
    """Stage-1 captures -> 10-bit luma raws (frames in order) that the route's stage-2 job reads."""
    g = plan.geom(j["geom"])
    by = {}
    for tag, idx, png in result_rows(os.path.join(j["dir"], "result.txt")):
        by.setdefault(tag, {})[idx] = png
    for p in g["pics"]:
        out = stage1_raw(plan.work, g, j["variant"], p)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, "wb") as f:
            for i in range(p["n"]):
                f.write(png_to_luma_codes(by[p["tag"]][i]).tobytes())


def render(a, plan):
    env = dict(os.environ, VP_TEST_SHADER_DIR=os.path.dirname(a.renderer_dll), VP_TEST_ADAPTER=S["adapter"])
    bad = []
    if not a.dry_run:
        write_jobs(plan)
    for stage in (1, 2):
        for j in [x for x in plan.jobs if x["stage"] == stage]:
            done = os.path.join(j["dir"], "done.txt")
            if a.dry_run:
                print(f"    {a.render_tool} {os.path.join(j['dir'], 'job.txt')}")
                continue
            if os.path.exists(done):
                continue
            wait_quiet(a)
            r = subprocess.run([a.render_tool, os.path.join(j["dir"], "job.txt")], env=env, capture_output=True, text=True, timeout=7200)
            print(f"{j['id']}: rc {r.returncode}", flush=True)
            if r.returncode == 0 and plan.geom(j["geom"])["form"] == "route":   # the route form must prove the route ran (VpScaleRender summary line)
                try:
                    why = route_expectation_error(parse_route(open(os.path.join(j["dir"], "vp.log"), encoding="utf8", errors="replace").read()), True)
                except OSError as e:
                    why = f"vp.log unreadable: {e!r}"
                if why:
                    print(f"  ROUTE CHECK FAILED {j['id']}: {why}", flush=True)
                    bad.append(j["id"])
                    continue
            if r.returncode != 0:
                bad.append(j["id"])
                continue
            if not j["final"]:
                try:
                    export_stage1(plan, j)
                except (KeyError, OSError) as e:
                    print(f"  stage-1 export failed: {e!r}")
                    bad.append(j["id"])
                    continue
            open(done, "w").write("ok\n")
    if bad:
        print("FAILED jobs:", *bad, sep="\n  ")
    return 1 if bad else 0


# ------------------------------------------------------------------------------------ score / report
def score(a, plan):
    bad = 0
    harness = os.path.join(a.harness, "eval_harness.py")
    for j in [x for x in plan.jobs if x["final"]]:
        g = plan.geom(j["geom"])
        cap = os.path.join(plan.work, "cap", g["id"], j["variant"])
        base = os.path.join(plan.work, "cap", g["id"], j["base"])
        out = os.path.join(plan.work, "score", g["id"], j["variant"])
        cmd = [a.score_python, "-I", harness, "run", "--suite", os.path.join(plan.work, "suites", g["id"] + ".json"), "--candidate", "capture:" + cap,
               "--baseline", "capture:" + base, "--out", out, "--no-cost"] + (["--lpips"] if a.lpips else [])
        if a.dry_run:
            print("   ", " ".join(f'"{c}"' if " " in c else c for c in cmd))
            continue
        if os.path.exists(os.path.join(out, "results.csv")):
            continue
        for jj in (j, next(x for x in plan.jobs if x["geom"] == g["id"] and x["variant"] == j["base"] and x["final"])):
            d = os.path.join(plan.work, "cap", g["id"], jj["variant"])
            if not os.path.exists(os.path.join(d, "capture.json")):
                write_capture_dir(d, g, result_rows(os.path.join(jj["dir"], "result.txt")))
        if subprocess.run(cmd).returncode != 0:
            bad += 1
    return 1 if bad else 0


def num(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def summarise(csv_path):
    """results.csv -> dict(metric -> mean candidate), fails (guard metrics with a FAIL flag), flags count."""
    vals, fails, flags = {}, set(), {}
    with open(csv_path, encoding="utf8", newline="") as f:
        for r in csv.DictReader(f):
            flags[r["flag"]] = flags.get(r["flag"], 0) + 1
            x = num(r["candidate"])
            if x is not None and x == x and abs(x) != float("inf"):
                vals.setdefault(r["metric"], []).append(x)
            if r["flag"] == "FAIL" and r["metric"] in GUARDS:
                fails.add(r["metric"])
    return {k: sum(v) / len(v) for k, v in vals.items()}, sorted(fails), flags


def best_variant(rows):
    """Highest mean ssim_Y among variants that break no hard guard (no FAIL flag on a GUARDS metric)."""
    ok = [r for r in rows if not r["fails"] and r["m"].get("ssim_Y") is not None]
    return max(ok, key=lambda r: (r["m"]["ssim_Y"], r["m"].get("psnr_Y", 0))) if ok else None


def report(a, plan):
    out_dir = os.path.join(plan.work, "report")
    for sw in sorted({g["sweep"] for g in plan.geoms} - {6}):
        lines = [f"# Sweep {sw}: {SWEEP_NAMES[sw]}", "",
                 "Mean over the geometry's pictures, candidate vs the sweep's control/baseline (harness protocol `same`, capture luma R10 -> limited codes).",
                 "BTB/WTW rows are not gated here: the R10 capture is full-range RGB, so beyond-limit codes cannot appear (see README).", ""]
        for g in [x for x in plan.geoms if x["sweep"] == sw]:
            rows = []
            for j in [x for x in plan.jobs if x["geom"] == g["id"] and x["final"]]:
                p = os.path.join(plan.work, "score", g["id"], j["variant"], "results.csv")
                if os.path.exists(p):
                    m, fails, flags = summarise(p)
                    rows.append(dict(v=j["variant"], base=j["base"], m=m, fails=fails, flags=flags))
            lines += [f"## {g['id']}", "", f"{g['src'][0]}x{g['src'][1]} -> {g['out'][0]}x{g['out'][1]}, window {g['window'][0]}x{g['window'][1]}, "
                      f"{len(g['pics'])} picture(s); {len(rows)} variants scored.", ""]
            if not rows:
                lines += ["No scored variants yet.", ""]
                continue
            lines += ["| variant | guard FAILs | " + " | ".join(GATING) + " |", "|---|---|" + "---|" * len(GATING)]
            for r in rows:
                lines.append(f"| {r['v']} | {', '.join(r['fails']) or '-'} | " + " | ".join("NA" if r["m"].get(k) is None else f"{r['m'][k]:.4g}" for k in GATING) + " |")
            b = best_variant(rows)
            lines += ["", f"Best variant that breaks no hard guard (max ssim_Y): **{b['v'] if b else 'none'}**", ""]
        os.makedirs(out_dir, exist_ok=True) if not a.dry_run else None
        path = os.path.join(out_dir, f"sweep{sw}_{SWEEP_NAMES[sw]}.md")
        if a.dry_run:
            print("   would write", path)
        else:
            with open(path, "w", encoding="utf8", newline="\n") as f:
                f.write("\n".join(lines) + "\n")
            print("wrote", path)
    return 0


# ------------------------------------------------------------------------------------ M3 cost (PassTimers live form)
CLOCK_FIELDS = "clocks.sm,clocks.max.sm,clocks.mem,pstate,temperature.gpu,power.draw,clocks_throttle_reasons.active"


def parse_clock_line(line):
    """One `nvidia-smi --query-gpu=CLOCK_FIELDS --format=csv,noheader,nounits` line -> dict (sm/mem MHz, pstate, temp C, power W, throttle)."""
    f = [x.strip() for x in line.split(",")]
    if len(f) < 7:
        return None
    return dict(sm_mhz=num(f[0]), sm_max_mhz=num(f[1]), mem_mhz=num(f[2]), pstate=f[3], temp_c=num(f[4]), power_w=num(f[5]), throttle=f[6])


def gpu_clocks():
    """A live clock sample, or None when nvidia-smi is missing (the cost row then says so; a run with no clocks is not trusted)."""
    try:
        out = subprocess.run(["nvidia-smi", f"--query-gpu={CLOCK_FIELDS}", "--format=csv,noheader,nounits"], capture_output=True,
                             text=True, timeout=20).stdout.strip().splitlines()
        return parse_clock_line(out[0]) if out else None
    except (OSError, subprocess.SubprocessError):
        return None


def parse_timers(text):
    """The LAST PassTimers readout (VP-V/core/PassTimers.h Accumulator::Readout) in a log -> dict(gpu_pass_ms, gpu_group_ms, cpu_work_ms,
    cpu_wait_ms, gpu_ms = pass + group, rows = [(avg_ms, name)]) or None when the log holds no readout."""
    lines = text.splitlines()
    begin = max((k for k, l in enumerate(lines) if "VpScaleRender: pass timers begin" in l), default=-1)
    if begin >= 0:   # VpScaleRender's bracketed readout: every row is prefixed "VpScaleRender: timers| " (CF-D C round 2)
        body_lines = []
        for l in lines[begin + 1:]:
            if "VpScaleRender: pass timers end" in l:
                break
            body_lines.append(l.split("timers| ", 1)[1] if "timers| " in l else l)
        text = chr(10).join(body_lines)
    i = text.rfind("Timers (GPU passes sampled")
    if i < 0:
        return None
    body = chr(10).join(text[i:].splitlines()[:400])
    tot = {}
    for label, key in (("GPU pass", "gpu_pass_ms"), ("GPU group", "gpu_group_ms"), ("CPU work", "cpu_work_ms"), ("CPU wait", "cpu_wait_ms")):
        m = re.search(label + r" total ([0-9.]+) ms avg per timed frame", body)
        tot[key] = float(m.group(1)) if m else 0.0
    rows = [(float(m.group(1)), m.group(2).strip()) for m in re.finditer(r"^\s+([0-9.]+) ms avg +[0-9.]+ max \(\d+\)\s+(.*?)\s+[0-9.]+ recent", body, re.M)]
    tot["gpu_ms"] = tot["gpu_pass_ms"] + tot["gpu_group_ms"]
    tot["rows"] = rows
    return tot


def parse_route(text):
    """VpScaleRender's final route proof line -> dict(lines, applied, last) or None. applied = the renderer's "4K route:" status lines whose
    mode is not off (the renderer logs the status when it changes): applied > 0 proves the route ran, applied == 0 proves it did not."""
    ms = list(re.finditer(r"VpScaleRender: route summary: lines=(\d+) applied=(\d+) last=(.*)", text))
    if not ms:
        return None
    m = ms[-1]
    return dict(lines=int(m.group(1)), applied=int(m.group(2)), last=m.group(3).strip())


def route_expectation_error(route, expected_on):
    """None when the route summary matches the job (expected_on = upscale_route is not off), else the reason."""
    if route is None:
        return "no route summary in vp.log (VpScaleRender predates the CF-D C readout)"
    if expected_on and route["applied"] == 0:
        return "upscale_route is on but the route never ran: " + route["last"]
    if not expected_on and route["applied"] > 0:
        return "upscale_route is off but a route status line shows it ran: " + route["last"]
    return None


def cost_job_text(a, cj, g, work):
    """job.txt of one cost run: the geometry's pan played for `--cost-hold` seconds at the cell's rate, nothing captured."""
    L = [f"dll {a.renderer_dll}", f"config {os.path.join(cj['dir'], 'render.cfg')}", f"shots {os.path.join(cj['dir'], 'shots')}",
         f"result {os.path.join(cj['dir'], 'result.txt')}", f"log {os.path.join(cj['dir'], 'vp.log')}",
         f"source {cj['source'][0]} {cj['source'][1]} {cj['rate']} 1", f"window {cj['window'][0]} {cj['window'][1]}", f"hold {a.cost_hold}"]
    if cj["shaders"]:
        L.append("shaders " + " ".join(cj["shaders"]))
    L.append(f"require_adapter {S['adapter']}")
    L += [f"require_hook {h}" for h in cj["hooks"]]
    L += ["nocapture", "motion vectors", f"settle {a.settle}"]
    L += [f"picture_seq {p['tag']} {src_raw(work, g, p)} {p['n']}" for p in g["pics"]]
    return "\n".join(L) + "\n"


def cost(a, plan):
    """Runs every cost job once (resumable: cost.json), one at a time, waiting on any other GPU process and never killing one. A
    clock sample is taken every 5 s once the run is warm and stored with the row (rule: report steady-clock costs)."""
    env = dict(os.environ, VP_TEST_SHADER_DIR=os.path.dirname(a.renderer_dll), VP_TEST_ADAPTER=S["adapter"])
    if not a.dry_run:
        write_jobs(plan)
    failed = []
    for cj in plan.cost_jobs:
        out = os.path.join(cj["dir"], "cost.json")
        job = os.path.join(cj["dir"], "job.txt")
        if a.dry_run:
            print(f"    {a.render_tool} {job}")
            continue
        if os.path.exists(out) and not json.load(open(out, encoding="utf8")).get("error"):
            continue
        wait_quiet(a)
        t0 = time.time()
        clocks = [dict(gpu_clocks() or {}, t=0.0, phase="before")]
        with open(os.path.join(cj["dir"], "run.txt"), "w") as log:
            proc = subprocess.Popen([a.render_tool, job], env=env, stdout=log, stderr=subprocess.STDOUT)
            while proc.poll() is None:
                time.sleep(5)
                if time.time() - t0 >= 0.5 * a.cost_hold:
                    clocks.append(dict(gpu_clocks() or {}, t=round(time.time() - t0, 1), phase="run"))
        try:
            text = open(os.path.join(cj["dir"], "vp.log"), encoding="utf8", errors="replace").read()
        except OSError:
            text = ""
        timers, route = parse_timers(text), parse_route(text)
        error = None
        if proc.returncode != 0:
            error = f"VpScaleRender rc {proc.returncode}"
        elif timers is None:
            error = "no PassTimers readout in vp.log (pass timers UNAVAILABLE or missing)"
        elif cj["pair"] == "route":   # the route pair's A has upscale_route off, B has rebased_only
            error = route_expectation_error(route, cj["state"] == "B")
        with open(out, "w", newline=chr(10)) as f:
            json.dump(dict(id=cj["id"], rc=proc.returncode, seconds=round(time.time() - t0, 1), clocks=clocks, timers=timers, route=route,
                           error=error), f, indent=1)
        print(f"{cj['id']}: rc {proc.returncode}" + (f" FAILED: {error}" if error else ""), flush=True)
        if error:
            failed.append(cj["id"])
    if failed:
        print("COST FAILED (the pair is not recorded as null; fix and re-run, failed runs are repeated):", *failed, sep=chr(10) + "  ")
    return 1 if failed else 0


def summarise_cost(runs):
    """runs = {"A": [ms, ...], "B": [ms, ...], "AA": ms}  (None = no PassTimers readout). ABAB x3 + A/A -> medians, delta (B - A), A/A spread =
    max(range of the A runs, |A/A run - median A|), and a verdict:
    measured | within_noise | failed (a run missing or without PassTimers/route proof: the pair is FAILED, never a null).
    A delta inside the spread is NOT a cost."""
    A, B, aa = runs.get("A") or [], runs.get("B") or [], runs.get("AA")
    if not A or not B or aa is None or any(x is None for x in A + B):
        return dict(a_ms=None, b_ms=None, delta_ms=None, aa_spread_ms=None, verdict="failed")
    am, bm = statistics.median(A), statistics.median(B)
    spread = max(max(A) - min(A), abs(aa - am))
    d = bm - am
    return dict(a_ms=am, b_ms=bm, delta_ms=d, aa_spread_ms=spread, verdict="measured" if abs(d) > spread else "within_noise")


def cost_rows(plan):
    """Reads cost.json of every cost job -> {(tier, rate, out, pair): summarise_cost(...) + runs + config hashes}."""
    cells = {}
    for cj in plan.cost_jobs:
        key = (cj["tier"], cj["rate"], tuple(cj["out"]), cj["pair"])
        c = cells.setdefault(key, dict(A=[], B=[], AA=None, runs=[], cfg={}))
        p = os.path.join(cj["dir"], "cost.json")
        r = json.load(open(p, encoding="utf8")) if os.path.exists(p) else None
        ms = r["timers"]["gpu_ms"] if r and r.get("rc") == 0 and r.get("timers") and not r.get("error") else None
        if cj["state"] == "AA":
            c["AA"] = ms
        else:
            c[cj["state"]].append(ms)
        c["cfg"][cj["state"]] = cj["cfg"]
        c["runs"].append(dict(label=cj["label"], ms=ms, rc=r.get("rc") if r else None, clocks=r.get("clocks") if r else None,
                             error=(r.get("error") if r else "not run")))
    out = {}
    for k, c in cells.items():
        row = summarise_cost(c)
        row.update(runs=c["runs"], config_hash=cfg_hash([c["cfg"].get("A", ""), c["cfg"].get("B", "")]))
        out[k] = row
    return out


# ------------------------------------------------------------------------------------ M2b decision + record
def cfg_hash(texts):
    h = hashlib.sha256()
    for t in texts:
        h.update(t.encode("utf8"))
        h.update(b"\0")
    return h.hexdigest()[:16]


def vp_commit_of(path):
    try:
        r = subprocess.run(["git", "-C", os.path.dirname(os.path.abspath(path)), "rev-parse", "HEAD"], capture_output=True, text=True, timeout=20)
        return r.stdout.strip() if r.returncode == 0 and r.stdout.strip() else "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def summarise_pair(csv_path):
    """results.csv -> (candidate means, baseline means, guard fails): the harness already writes both columns (eval_report COLUMNS)."""
    cand, base, fails = {}, {}, set()
    with open(csv_path, encoding="utf8", newline="") as f:
        for r in csv.DictReader(f):
            for store, col in ((cand, "candidate"), (base, "default")):
                x = num(r.get(col))
                if x is not None and x == x and abs(x) != float("inf"):
                    store.setdefault(r["metric"], []).append(x)
            if r["flag"] == "FAIL" and r["metric"] in GUARDS:
                fails.add(r["metric"])
    mean = (lambda d: {k: sum(v) / len(v) for k, v in d.items()})
    return mean(cand), mean(base), sorted(fails)


def grain_in_band(metrics):
    """N7 item 7 (flat tiles): grain_keep_vs_input_Y inside the two-sided band; None when the metric is NA."""
    k = metrics.get("grain_keep_vs_input_Y")
    return None if k is None else GRAIN_KEEP_FLAT[0] <= k <= GRAIN_KEEP_FLAT[1]


def decide_point(base, aa_delta, points):
    """The M2b rule (refs/123 N6: the motion term is on where it gives less shimmer WITHOUT edge loss).
    base = metrics of `opt`; aa_delta = |A/A candidate - baseline| per metric (the noise floor); points = [dict(id, params, metrics, fails,
    complete)]. Gain = drop of flicker_excess_Y vs opt; edge loss = drop of smear_Y vs opt. A point is eligible when it is complete, breaks no
    guard, keeps grain in the N7 band and loses no more edge than max(A/A spread, SMEAR_TOL). The best eligible point is declared only when its gain
    exceeds the A/A spread of flicker_excess_Y; otherwise NO winner is declared (and the reason says so)."""
    sf, ss = aa_delta.get("flicker_excess_Y"), aa_delta.get("smear_Y")
    if sf is None or ss is None or base.get("flicker_excess_Y") is None or base.get("smear_Y") is None:
        return dict(declared=False, chosen=None, reason="no A/A spread or no baseline flicker/smear: cannot judge an effect", effect=None, aa_spread=sf)
    best = None
    for p in points:
        m = p["metrics"]
        if not p.get("complete") or p["fails"] or m.get("flicker_excess_Y") is None or m.get("smear_Y") is None or grain_in_band(m) is False:
            continue
        gain = base["flicker_excess_Y"] - m["flicker_excess_Y"]
        loss = base["smear_Y"] - m["smear_Y"]
        if loss > max(ss, SMEAR_TOL):
            continue
        if best is None or gain > best[0]:
            best = (gain, p)
    if best is None:
        return dict(declared=False, chosen=None, reason="no eligible point (guard FAIL, grain outside the N7 band, edge loss beyond A/A, or incomplete)",
                    effect=None, aa_spread=sf)
    gain, p = best
    if gain <= 0:
        return dict(declared=False, chosen=None, reason="no point reduces shimmer: motion term off + status (N6)", effect=gain, aa_spread=sf)
    if gain <= sf:
        return dict(declared=False, chosen=None, effect=gain, aa_spread=sf,
                    reason=f"A/A spread {sf:.4g} is not below the best effect {gain:.4g}: NO WINNER DECLARED")
    return dict(declared=True, chosen=p["id"], params=p["params"], effect=gain, aa_spread=sf, reason="gain above the A/A spread, no edge loss beyond A/A")


def m2b_results(plan, tier, form):
    """Mean over the form's masters of every variant's scored metrics -> (baseline metrics, aa delta, [point dicts], complete flag)."""
    gs = [g for g in plan.geoms if g["sweep"] == 5 and g["form"] == form]
    pts = {p["id"]: p for p in m2b_points()}
    acc = {}
    for g in gs:
        for j in [x for x in plan.jobs if x["geom"] == g["id"] and x["final"] and x["variant"].startswith(tier + "__")]:
            csv_path = os.path.join(plan.work, "score", g["id"], j["variant"], "results.csv")
            if os.path.exists(csv_path):
                acc.setdefault(j["variant"].split("__", 1)[1], []).append(summarise_pair(csv_path))
    nm = len(gs)

    def avg(rows, i):
        keys = {k for r in rows for k in r[i]}
        return {k: sum(r[i][k] for r in rows if k in r[i]) / sum(1 for r in rows if k in r[i]) for k in keys}
    base = avg(acc["opt"], 1) if acc.get("opt") else {}
    aa = {}
    if acc.get("aa"):
        ca, ba = avg(acc["aa"], 0), avg(acc["aa"], 1)
        aa = {k: abs(ca[k] - ba[k]) for k in ca if k in ba}
    points = []
    for pid, rows in acc.items():
        if pid in ("opt", "aa"):
            continue
        m = avg(rows, 0)
        points.append(dict(id=pid, params=pts[pid]["params"], varied=pts[pid]["varied"], metrics={k: m.get(k) for k in M2B_METRICS},
                           delta_vs_opt={k: (m[k] - base[k]) if k in m and k in base else None for k in M2B_METRICS},
                           fails=sorted(set(f for r in rows for f in r[2])), grain_keep_in_band=grain_in_band(m),
                           complete=len(rows) == nm and bool(acc.get("opt")) and len(acc["opt"]) == nm))
    return base, aa, sorted(points, key=lambda p: p["id"]), bool(acc.get("opt")) and bool(acc.get("aa")) and nm > 0


def build_record(a, plan):
    presets = a.tier_presets
    rec = dict(schema=RECORD_SCHEMA, generated=time.strftime("%Y-%m-%d %H:%M:%S"), vp_commit=a.vp_commit or vp_commit_of(a.render_tool),
               work=plan.work, tiers_source=TIERS_JSON, best_w_base=a.best_w_base,
               candidate_point=a.candidate_point, tiers={})
    cells = cost_rows(plan) if plan.cost_jobs else {}
    for tier in a.tiers:
        forms = {}
        for form in M2B_FORMS:
            ok, why = m2b_applicable(form, presets[tier])
            if not ok:
                forms[form] = dict(applicable=False, skipped_reason=why)
                continue
            base, aa, points, have = m2b_results(plan, tier, form)
            cfgs = sorted({(j["variant"], j["cfg"]) for j in plan.jobs if plan.geom(j["geom"])["form"] == form and j.get("tier") == tier
                           and plan.geom(j["geom"])["sweep"] == 5})
            forms[form] = dict(applicable=True, config_hash=cfg_hash([f"{v}\n{c}" for v, c in cfgs]), baseline=dict(id=f"{tier}__opt", metrics=base),
                               aa=dict(id=f"{tier}__aa", spread=aa), points=points,
                               decision=decide_point(base, aa, points) if have else
                               dict(declared=False, chosen=None, reason="no scored results (run render and score first)", effect=None, aa_spread=None))
        rec["tiers"][tier] = dict(preset=presets[tier], forms=forms,
                                  cost=[dict(rate=k[1], output=list(k[2]), pair=k[3], **{x: v for x, v in row.items()})
                                        for k, row in sorted(cells.items()) if k[0] == tier],
                                  chosen={f: forms[f]["decision"]["chosen"] for f in forms if forms[f].get("applicable")
                                          and forms[f]["decision"]["declared"]})
    return rec


def record_report(rec):
    L = [f"# CF-D C record ({rec['schema']})", "", f"VP commit {rec['vp_commit']}; generated {rec['generated']}; work {rec['work']}", ""]
    for tier, t in rec["tiers"].items():
        L += [f"## Tier {tier}", ""]
        for form, f in t["forms"].items():
            if not f["applicable"]:
                L.append(f"- {form}: not swept ({f['skipped_reason']})")
                continue
            d = f["decision"]
            L.append(f"- {form}: " + (f"CHOSEN {d['chosen']} (gain {d['effect']:.4g} > A/A {d['aa_spread']:.4g})" if d["declared"]
                                      else f"NO WINNER: {d['reason']}"))
        for c in t["cost"]:
            L.append(f"- cost {c['pair']} {c['rate']}p -> {c['output'][0]}x{c['output'][1]}: {c['verdict']}"
                     + ("" if c["delta_ms"] is None else f" delta {c['delta_ms']:.3f} ms (A/A spread {c['aa_spread_ms']:.3f} ms)"))
        L.append("")
    return "\n".join(L) + "\n"


def record(a, plan):
    rec = build_record(a, plan)
    if a.dry_run:
        print("   would write", a.record_path, "and", os.path.splitext(a.record_path)[0] + ".md")
        return 0
    os.makedirs(os.path.dirname(os.path.abspath(a.record_path)), exist_ok=True)
    with open(a.record_path, "w", newline="\n") as f:
        json.dump(rec, f, indent=1)
    with open(os.path.splitext(a.record_path)[0] + ".md", "w", encoding="utf8", newline="\n") as f:
        f.write(record_report(rec))
    print("wrote", a.record_path)
    bad = [(t, c["pair"], c["rate"], c["output"]) for t, tr in rec["tiers"].items() for c in tr["cost"] if c["verdict"] == "failed"]
    if bad:
        print("RECORD HAS FAILED COST PAIRS (missing PassTimers readout or route proof):", *bad, sep=chr(10) + "  ")
    return 1 if bad else 0


# ------------------------------------------------------------------------------------ main
def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("stage", choices=["plan", "prepare", "render", "score", "report", "cost", "record"])
    ap.add_argument("--work", default=DEFAULT_WORK)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--sweeps", default="1,2,3,4", help="comma list of sweeps: 1-4, m2b (motion arm, 3-point sets), m3 (cost; stage `cost`)")
    ap.add_argument("--tiers", default=",".join(DEFAULT_TIERS), help="Config tiers (scaling presets of docs/design/vpv-tiers.json) for m2b / m3")
    ap.add_argument("--candidate-point", default="", help="m3 motion point, e.g. strength=0.5,speed_lo=0.1,speed_hi=0.6,floor=0.5 (default: m2b centre)")
    ap.add_argument("--cost-hold", type=float, default=35.0, help="m3: seconds each cost run plays (PassTimers reads out every 30 s)")
    ap.add_argument("--record-path", default=DEFAULT_RECORD, help="stage `record`: the JSON record (a .md report is written beside it)")
    ap.add_argument("--vp-commit", default="", help="record: VP commit of the build under test (default: git HEAD of the render tool's tree)")
    ap.add_argument("--camera-model-key", default="", help="renderer cfg key; doubles sweeps 1, 2, 4 with KEY: on / off")
    ap.add_argument("--n-masters", type=int, default=3, help="stills: the first N masters")
    ap.add_argument("--n-seq-masters", type=int, default=3, help="sequences (sweep 4): the first N masters")
    ap.add_argument("--stills", default="12,35", help="master frame numbers used as stills")
    ap.add_argument("--seq-start", default="", help="sweep 4 start frames, e.g. boat=60,chimera=24 (default 24; choose pans)")
    ap.add_argument("--down-w-base", default="0.2", help="route stage 2 (hybrid downscale) adaptive_w_base")
    ap.add_argument("--best-w-base", default="0.2", help="sweep 4 optimal baseline w_base (down and up form)")
    ap.add_argument("--hold", type=float, default=1.0)
    ap.add_argument("--settle", type=float, default=3.0)
    ap.add_argument("--require-motion", type=float, default=0.5)
    ap.add_argument("--encode-kbps", type=int, default=0, help="HEVC round trip of the upscale sources (0 = ideal downscale only)")
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--lpips", action="store_true")
    ap.add_argument("--ffmpeg", default=r"D:\nn-corpus\VP-NN-TrainKit-r2\ffmpeg\ffmpeg.exe")
    ap.add_argument("--render-tool", default=VP_ROOT + r"\x64\Release\VpScaleRender\VpScaleRender.exe")
    ap.add_argument("--renderer-dll", default=VP_ROOT + r"\x64\Release\vprenderer\VideoProcessorVPRenderer.dll")
    ap.add_argument("--harness", default=DEFAULT_HARNESS)
    ap.add_argument("--score-python", default=sys.executable, help="python for the harness (LPIPS needs the torch venv, e.g. D:\\hfr\\venv\\Scripts\\python.exe)")
    a = ap.parse_args(argv)
    a.sweeps = [SWEEP_TOKENS[x] if x in SWEEP_TOKENS else int(x) for x in a.sweeps.split(",") if x]
    a.tier_presets = load_tier_presets()
    a.tiers = [t for t in a.tiers.split(",") if t]
    unknown = [t for t in a.tiers if t not in a.tier_presets]
    if unknown:
        ap.error(f"unknown tier(s) {unknown}; the tier table has {sorted(a.tier_presets)}")
    mid = {k: v[len(v) // 2] for k, v in M2B_SETS.items()}
    a.candidate_point = dict(mid, **dict(kv.split("=") for kv in a.candidate_point.split(",") if kv))
    a.stills = [int(x) for x in a.stills.split(",") if x]
    a.seq_start = {k: int(v) for k, v in (kv.split("=") for kv in a.seq_start.split(",") if kv)}
    return a


def main(argv=None):
    a = parse_args(argv)
    msg = refuse_work(a.work)
    if msg:
        print(msg)
        return 2
    plan = Plan(a)
    if a.stage == "plan":
        est = plan.estimate()
        print(f"work {plan.work}; camera-model key: {a.camera_model_key or '(none)'}; {len(plan.geoms)} geometries, {len(plan.jobs)} VpScaleRender jobs")
        for sw, e in est.items():
            print(f"  sweep {sw} {e['name']:<10} geometries {e['geometries']:>2}  variants/geom {e['variants']:>3}  jobs {e['jobs']:>4}  "
                  f"scored (variant x geom) {e['scored_variant_geometries']:>4}  frames {e['scored_frames']:>5}  GPU ~{e['gpu_h']} h  score CPU ~{e['score_cpu_h']} h")
        print(f"  total GPU ~{round(sum(e['gpu_h'] for e in est.values()), 2)} h (laptop RTX 3050 Ti estimate), score CPU ~{round(sum(e['score_cpu_h'] for e in est.values()), 2)} h")
        for p in plan.problems:
            print("PROBLEM:", p)
        if a.dry_run and plan.jobs:
            print("dry run: nothing written; first job:\n" + job_text(a, plan.jobs[0], plan.geom(plan.jobs[0]["geom"]), plan.work))
        elif a.dry_run:
            cj = plan.cost_jobs[0]
            print("dry run: nothing written; first cost job:" + chr(10) + cost_job_text(a, cj, plan.geom(cj["geom"]), plan.work))
        else:
            os.makedirs(plan.work, exist_ok=True)
            write_jobs(plan)
            print("wrote", os.path.join(plan.work, "plan.json"), "and", len(plan.jobs), "job files")
        return 1 if plan.problems and not a.dry_run else 0
    if plan.problems and not a.dry_run and a.stage not in ("report", "record"):
        print(*["PROBLEM: " + p for p in plan.problems], sep="\n")
        return 1
    if a.stage == "prepare":
        return prepare(a, plan)
    if a.stage in ("render", "score", "cost") and not a.dry_run:
        missing = prepared(plan)
        if missing:
            print("PROBLEM: prepare output missing for", ", ".join(missing), "- run prepare first (it must exit 0)")
            return 1
    return {"render": render, "score": score, "report": report, "cost": cost, "record": record}[a.stage](a, plan)


if __name__ == "__main__":
    sys.exit(main())
