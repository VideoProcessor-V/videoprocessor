# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""S-17c summary: TWO gates per case (coordinator rule), written to SUMMARY-s17c.md from <study>/res/s17c_*.json.

  LAW gate    banding of the mode vs off, band_true (grain-free band index vs the clean truth, master grain floor removed in
              quadrature) as the PRIMARY measure on synthetic cases; ratio <= 0.70 on still DARK and still SKY (panels of the
              ramp fixture; the kit's block classes are shown for reference only: its 'dark' class includes the sky).
              Real clips have no ground truth: the LAW gate is NOT scored there (label NO-GT) and only ghost and flicker gate.
  CARRY gate  a carry mode against the per-frame run of the SAME law: (a) band_true ratio within +-0.05 of the per-frame ratio
              (dark and sky), (b) cost: wall seconds per frame below the per-frame law's (the law runs at anchors only),
              (c) flicker / ghost / I-step / grain no worse than per-frame (tolerances below) and (d) inside the A.5 gates:
              grain +-2 % and lag-1 +-0.02, 0.5-4 Hz <= +0.5 dB, I-step p95 <= 1 with n >= 3, ghost <= off, retention slope
              >= -0.5 %/frame.
  GRAIN (S-17d): where the received tiles carry temporal noise (rms_n >= 0.05 codes) grain RMS/lag-1 are scored on the temporal
  noise measure (per-pixel temporal mean removed); on tiles without it the static-inclusive RMS is only the staircase's own
  high-pass leakage: the law gate prints NOT-GRAIN (unscored), the carry gate stays relative to the per-frame run.
  no-worse tolerances vs per-frame: flicker +0.10 dB, ghost +5 % relative (and +2e-4 absolute), I-step p95 +0.05, grain +-0.5 %
  and lag-1 +-0.005 of the per-frame deviation.
"""
import argparse
import glob
import json
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import summarize_s17b as s17b  # noqa: E402

LAW_MAX = 0.70
CARRY_BAND_TOL = 0.05
LAW_FLAGS = ("rangefit",)


def fin(x):
    return isinstance(x, (int, float)) and math.isfinite(x)


def ok(b):
    return "PASS" if b else ("FAIL" if b is False else "-")


def panel_net(r, kind):
    """aggregate net band_true over the 3 panels of `kind` (sky/dark): sqrt(mean(raw^2) - mean(floor^2))."""
    p = r.get("band_true_panels") or {}
    ks = [k for k in p if k.startswith(kind)]
    if not ks:
        return None
    raw = sum(p[k]["raw"] ** 2 for k in ks) / len(ks)
    fl = sum(p[k]["floor"] ** 2 for k in ks) / len(ks)
    return math.sqrt(max(raw - fl, 0.0))


def worst_panel(r, off, kind):
    p, p0 = r.get("band_true_panels") or {}, off.get("band_true_panels") or {}
    v = [p[k]["net"] / p0[k]["net"] for k in p if k.startswith(kind) and p0[k]["net"] >= s17b.OFF_BAND_MIN]
    return max(v) if v else None


def ratios(r, off):
    """(dark, sky, detail) band_true ratio vs off from the panels; None when the case has no ground truth / no off banding."""
    out = {}
    for kind in ("dark", "sky"):
        a, b = panel_net(r, kind), panel_net(off, kind)
        out[kind] = None if (a is None or b is None or b < s17b.OFF_BAND_MIN) else a / b
        wp = worst_panel(r, off, kind)
        out[kind + "_worst"] = wp
    return out


def law_key(spec):
    flags = spec.split("+")[1:]
    return tuple(sorted(f for f in flags if f in LAW_FLAGS or f[:3] in ("rfk", "rfq", "rfi", "rfc") or f[:3] in ("rad", "thr") or f[:2] == "it"))


def perframe_of(d, spec):
    want = law_key(spec)
    for m in d["modes"]:
        if m.split("+")[0] == "perframe" and law_key(m) == want:
            return m
    return None


def worse(v, ref, tol_abs, tol_rel=0.0):
    return v > ref + max(tol_abs, tol_rel * abs(ref))


def cells_for(d, spec, off):
    r = d["modes"][spec]
    c, g = s17b.gate_rows(d, r, off)
    syn = bool(r.get("band_true_panels"))
    rt = ratios(r, off) if syn else {}
    law = None
    if syn:
        if rt.get("dark") is not None and rt.get("sky") is not None:
            law = max(rt["dark"], rt.get("dark_worst") or 0) <= LAW_MAX and max(rt["sky"], rt.get("sky_worst") or 0) <= LAW_MAX
            lc = "worst-panel d %.2f s %.2f; dark %.2f (%.3f/%.3f), sky %.2f (%.3f/%.3f) %s" % (
                rt.get("dark_worst") or 0, rt.get("sky_worst") or 0, rt["dark"], panel_net(r, "dark"), panel_net(off, "dark"), rt["sky"], panel_net(r, "sky"), panel_net(off, "sky"), ok(law))
        else:
            lc = "NO-BAND-OFF (dark %.3f sky %.3f net codes)" % (panel_net(off, "dark") or 0, panel_net(off, "sky") or 0)
    else:
        lc = "NO-GT (real clip: not scored)"
    return r, c, g, rt, law, lc


def a5_ok(g):
    """every measurable A.5 gate except banding (flicker, I-step, grain, ghost, retention)."""
    v = [g[k] for k in ("flicker", "istep", "grain", "ghost", "ret") if g.get(k) is not None]
    return (all(v) if v else None), len(v)


def d_syn(r):
    return bool(r.get("band_true_panels"))


def carry_gate(d, spec, off, rpf, rt_pf, spf_name):
    """returns (cell text, verdict) for a carry mode against its per-frame twin."""
    r, c, g, rt, law, lc = cells_for(d, spec, off)
    parts, verd = [], []
    if rt and rt_pf and all(rt.get(k) is not None and rt_pf.get(k) is not None for k in ("dark", "sky")):
        dd, ds = rt["dark"] - rt_pf["dark"], rt["sky"] - rt_pf["sky"]
        b = abs(dd) <= CARRY_BAND_TOL and abs(ds) <= CARRY_BAND_TOL
        parts.append("band d%+.2f s%+.2f vs per-frame %s" % (dd, ds, ok(b))); verd.append(b)
    else:
        parts.append("band n/a")
        if d_syn(r):
            verd.append(False)
    nf = max(d["f1"] - d["f0"], 1)
    tp = rpf["seconds"] / nf
    tc = r["seconds"] / nf
    cost = tc < tp
    parts.append("cost %.2f vs %.2f s/frame (applied %.2f) %s" % (tc, tp, r.get("applied_mean") or 0.0, ok(cost))); verd.append(cost)
    _, gp = s17b.gate_rows(d, rpf, off)
    # no worse than per-frame
    def val_fl(rr):
        w = None
        for k in ("static_smooth", "sky", "static&dark<50nit"):
            a_, b_ = rr["flicker"].get(k), rr["flicker_off"].get(k)
            if fin(a_) and fin(b_) and a_ > 0 and b_ > 0 and d["class_area"][k] > 0.005:
                v = 10 * math.log10(a_ / b_)
                w = v if w is None else max(w, v)
        return w
    fa, fb = val_fl(r), val_fl(rpf)
    if fa is not None and fb is not None:
        b = not worse(fa, fb, 0.10); parts.append("flicker %+.2f vs %+.2f %s" % (fa, fb, ok(b))); verd.append(b)
    def gh(rr):
        v = sum(x["valid"] for x in rr["ghost"].values())
        return (sum(x["wrong_out"] for x in rr["ghost"].values()) / v) if v else None
    ga, gb = gh(r), gh(rpf)
    if ga is not None and gb is not None:
        b = not worse(ga, gb, 2e-4, 0.05); parts.append("ghost %.4f vs %.4f %s" % (ga, gb, ok(b))); verd.append(b)
    ia, ib = r["istep"]["all"], rpf["istep"]["all"]
    if fin(ia.get("p95")) and fin(ib.get("p95")) and ia["n"] >= 3:
        b = not worse(ia["p95"], ib["p95"], 0.05); parts.append("I-step %.2f vs %.2f %s" % (ia["p95"], ib["p95"], ok(b))); verd.append(b)
    ra, rb = r["grain"], rpf["grain"]
    off_gr = off["grain"]
    if not (ra.get("untestable") or rb.get("untestable")) and fin(ra.get("rms")) and fin(rb.get("rms")) and fin(off_gr.get("rms")):
        k_, l_ = ("rms_n", "lag1_n") if fin(off_gr.get("rms_n")) and off_gr["rms_n"] >= s17b.GRAIN_N_MIN and fin(ra.get("rms_n")) and fin(rb.get("rms_n")) else ("rms", "lag1")
        da, db = 100 * (ra[k_] / off_gr[k_] - 1), 100 * (rb[k_] / off_gr[k_] - 1)
        la, lb = ra[l_] - off_gr[l_], rb[l_] - off_gr[l_]
        b = abs(da) <= abs(db) + 0.5 and abs(la) <= abs(lb) + 0.005
        parts.append("grain %+.1f%%/%+.3f vs %+.1f%%/%+.3f %s" % (da, la, db, lb, ok(b))); verd.append(b)
    a5, n5 = a5_ok(g)
    parts.append("A.5 inside: %s (%d gates)" % (ok(a5), n5))
    if a5 is not None:
        verd.append(a5)
    return "; ".join(parts), (all(verd) if verd else None)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--study", default=r"D:\codex\td2-study")
    ap.add_argument("--final", action="store_true")
    ap.add_argument("--tag", default="s17c", help="result file prefix / summary name (s17d = fit-carry study)")
    a = ap.parse_args(argv)
    L = ["# TD2 %s summary: law 'rangefit' (range-constrained reconstruction), TWO gates per case" % a.tag, "",
         "LAW gate = banding vs off, band_true primary, ratio <= %.2f on still dark AND still sky (ramp-fixture panels; ground truth)." % LAW_MAX,
         "CARRY gate = carry vs the per-frame run of the same law: band_true ratio within +-%.2f, lower cost per frame, flicker/ghost/I-step/grain no worse, A.5 gates." % CARRY_BAND_TOL,
         "Real clips (no band_true ground truth) are labelled NO-GT: the LAW gate is not scored there; only ghost and flicker gate.",
         "Tolerances and exact definitions: tools/eval/td2/summarize_s17c.py docstring. Every verdict prints absolute values.", ""]
    files = sorted(glob.glob(os.path.join(a.study, "res", a.tag + "_*.json")))
    law_tab, carry_tab = [], []
    for f in files:
        d = json.load(open(f))
        name = os.path.basename(f)[len(a.tag) + 1:-5]
        off = d["modes"].get("off")
        if off is None:
            continue
        syn = any((r.get("band_true_panels") for r in d["modes"].values()))
        L += ["## %s (%s, anchors=%s, frames %d-%d)" % (name, "SYNTHETIC ground truth" if syn else "REAL clip NO-GT", d["anchors"], d["f0"], d["f1"]), "",
              "| mode | LAW gate (banding vs off, band_true) | CARRY gate (vs per-frame, same law) | ghost out/off | flicker | I-step | grain | retention | PSNR | s/frame |",
              "|---|---|---|---|---|---|---|---|---|---|"]
        nf = max(d["f1"] - d["f0"], 1)
        for spec, r in d["modes"].items():
            _, c, g, rt, law, lc = cells_for(d, spec, off)
            head = spec.split("+")[0]
            cg = "-"
            if head.startswith("carry"):
                pf = perframe_of(d, spec)
                if pf is None:
                    cg = "no per-frame twin in this run"
                else:
                    rpf = d["modes"][pf]
                    cg, cv = carry_gate(d, spec, off, rpf, ratios(rpf, off) if syn else {}, pf)
                    cg += " => " + ok(cv)
                    if "rangefit" in spec:
                        carry_tab.append((name, spec, cv))
            if head == "perframe" and "rangefit" in spec:
                law_tab.append((name, spec, law if syn else None))
            L.append("| %s | %s | %s | %s | %s | %s | %s | %s | %.2f | %.2f |" % (
                spec, lc, cg, c["ghost"], c["flicker"], c["istep"], c["grain"], c["ret"], r["psnr_all"], r["seconds"] / nf))
        L += ["", "law cost per mode: fit s/call x calls (anchors; every frame in per-frame) | carried re-evaluation s/call x calls:", ""]
        for spec, r in d["modes"].items():
            if r.get("n_fit") or r.get("n_eval"):
                L.append("- %s: fit %.2f s x %d%s" % (spec, (r.get("t_fit") or 0) / max(r.get("n_fit") or 1, 1), r.get("n_fit") or 0,
                         ("; re-eval %.2f s x %d" % (r["t_eval"] / max(r["n_eval"], 1), r["n_eval"])) if r.get("n_eval") else ""))
        if syn:
            L += ["", "per-panel band_true net (codes; ratio vs off) per mode:", "", "| mode | " + " | ".join(sorted(off["band_true_panels"])) + " |",
                  "|---|" + "---|" * len(off["band_true_panels"])]
            for spec, r in d["modes"].items():
                row = []
                for k in sorted(off["band_true_panels"]):
                    n0, n1 = off["band_true_panels"][k]["net"], r["band_true_panels"][k]["net"]
                    row.append("%.3f (%s)" % (n1, "%.2f" % (n1 / n0) if n0 >= s17b.OFF_BAND_MIN else "no-band"))
                L.append("| %s | %s |" % (spec, " | ".join(row)))
        L.append("")
    L += ["## Verdict matrix (rangefit modes only)", "", "LAW gate per case, per-frame rangefit:", ""]
    L += ["- %s %s: %s" % (n, m, "PASS" if v else ("FAIL" if v is False else "not scored (no ground truth / no off banding)")) for n, m, v in law_tab] or ["- none"]
    L += ["", "CARRY gate per case:", ""]
    L += ["- %s %s: %s" % (n, m, ok(v)) for n, m, v in carry_tab] or ["- none"]
    L += [""]
    if a.final:
        L += ["<!-- END %s -->" % a.tag, ""]
    open(os.path.join(a.study, "SUMMARY-%s.md" % a.tag), "w", encoding="utf8").write("\n".join(L))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
