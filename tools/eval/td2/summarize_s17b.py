# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""S-17b summary: reads <study>/res/s17b_*.json (run_kit output) and <study>/res/s17b_h1.json (h1_offstate), writes
SUMMARY-s17b.md. Gates are the FIXED A.5 / S-17 gates; every verdict prints absolute values and n.

  S-17 go: banding <= 0.70 x off on still DARK and SKY. Primary measure = contour excess (contours per 1000 px of the output
           minus the master own count = the grain floor), secondary = grain-free band index vs the clean truth (synthetic)
           and G4-G12 band index vs the master. A class is gated only when the off state has measurable banding.
  flicker  0.5-4 Hz energy <= +0.5 dB vs off          I-step  p95 <= 1 with n >= 3 events
  grain    RMS +-2 % and lag-1 +-0.02 vs off          ghost   wrong share on modified px <= off
  retention slope >= -0.5 % per frame (static&dark and texture classes where present)
"""
import argparse
import glob
import json
import math
import os

OFF_CONTOUR_MIN = 1.0       # per 1000 px: below this the off state has no contour banding to repair
GRAIN_N_MIN = 0.05          # codes: below this the received tiles have no temporal grain to preserve
OFF_BAND_MIN = 0.10         # codes (grain-free band vs clean): below this no banding either


def fin(x):
    return isinstance(x, (int, float)) and math.isfinite(x)


def ok(b):
    return "PASS" if b else "FAIL"


def gate_rows(d, r, off):
    """returns (cells dict, gate-pass dict) for one mode."""
    cells, g = {}, {}
    parts, verdicts = [], []
    for k in ("sky", "static&dark<50nit"):
        co, c0 = r["contours"].get(k), off["contours"].get(k)
        if not co or not c0 or d["class_area"][k] <= 0.005:
            continue
        ex_o, ex_0 = co["out"] - co["master"], c0["out"] - c0["master"]
        bt = (r.get("band_true") or {}).get(k)
        bt0 = (off.get("band_true") or {}).get(k)
        tag = "sky" if k == "sky" else "dark"
        if ex_0 >= OFF_CONTOUR_MIN or (bt0 and bt0["net"] >= OFF_BAND_MIN):
            if ex_0 >= OFF_CONTOUR_MIN:
                rat = ex_o / ex_0
                parts.append("%s cnt %.2f (%.2f/%.2f, n=%d)" % (tag, rat, ex_o, ex_0, co["n"]))
                verdicts.append(rat <= 0.70)
            if bt0 and bt0["net"] >= OFF_BAND_MIN:
                rb = bt["net"] / bt0["net"]
                parts.append("%s true %.2f (%.3f/%.3f)" % (tag, rb, bt["net"], bt0["net"]))
                verdicts.append(rb <= 0.70)
        else:
            parts.append("%s NO-BAND-OFF (cnt %.2f, true %.3f)" % (tag, ex_0, bt0["net"] if bt0 else float("nan")))
    gf = []
    for k in ("sky", "static&dark<50nit"):
        a, b = (r.get("band_gf") or {}).get(k), (off.get("band_gf") or {}).get(k)
        if a and b and b["out"] > 0:
            gf.append("%.2f" % (a["out"] / b["out"]))
    cells["band"] = "; ".join(parts) + ((" | gf " + "/".join(gf)) if gf else "")
    if not verdicts:
        cells["s17"] = "untestable (no off banding)"
        g["s17"] = None
    else:
        g["s17"] = all(verdicts)
        cells["s17"] = ok(g["s17"])
    fl, worst = [], None
    for k in ("static_smooth", "sky", "static&dark<50nit"):
        a_, b_ = r["flicker"].get(k), r["flicker_off"].get(k)
        if fin(a_) and fin(b_) and a_ > 0 and d["class_area"][k] > 0.005:
            v = 10 * math.log10(a_ / b_) if b_ > 0 else 99.0
            fl.append("%s %+.2f" % ({"static_smooth": "ss", "sky": "sky", "static&dark<50nit": "dk"}[k], v))
            worst = v if worst is None else max(worst, v)
    cells["flicker"] = (", ".join(fl) + (" SHORT" if r.get("short_window") else "")) if fl else "-"
    g["flicker"] = None if worst is None else worst <= 0.5
    if g["flicker"] is not None:
        cells["flicker"] += " " + ok(g["flicker"])
    ist = r["istep"]["all"]
    if ist["n"] >= 3 and fin(ist["p95"]):
        g["istep"] = ist["p95"] <= 1.0
        cells["istep"] = "%.2f (n=%d) %s" % (ist["p95"], ist["n"], ok(g["istep"]))
    else:
        g["istep"] = None
        cells["istep"] = "n=%d <3 untestable" % ist["n"]
    gr, g0 = r["grain"], off["grain"]
    eight = d["case"].startswith(("tosdark", "cosdark"))
    if eight or gr.get("untestable") or not fin(gr["rms"]) or not fin(g0["rms"]):
        g["grain"] = None
        cells["grain"] = "untestable"
    else:
        dr, dl = 100 * (gr["rms"] / g0["rms"] - 1), gr["lag1"] - g0["lag1"]
        if fin(g0.get("rms_n")) and g0["rms_n"] < GRAIN_N_MIN and fin(gr.get("rms_n")):
            # the received tiles carry no temporal noise (rms_n ~ 0): the static-inclusive RMS is the staircase's own high-pass
            # leakage, not grain. Not scored; printed. (A real-grain tile, rms_n >= GRAIN_N_MIN, is scored on the noise measure.)
            g["grain"] = None
            cells["grain"] = "NOT-GRAIN: no temporal noise in off tiles (rms_n %.3f); static-incl. %+.1f%% %+.3f" % (g0["rms_n"], dr, dl)
        else:
            if fin(g0.get("rms_n")) and fin(gr.get("rms_n")):
                dr, dl = 100 * (gr["rms_n"] / g0["rms_n"] - 1), gr["lag1_n"] - g0["lag1_n"]
            g["grain"] = abs(dr) <= 2 and abs(dl) <= 0.02
            cells["grain"] = "%+.1f%% %+.3f (rms %.3f, %d tiles) %s" % (dr, dl, gr["rms"], gr["tiles"], ok(g["grain"]))
    gh = r["ghost"]
    so = sum(v["wrong_out"] for v in gh.values()); sf = sum(v["wrong_off"] for v in gh.values()); nv = sum(v["valid"] for v in gh.values())
    sb = sum(v["sign_bad"] for v in gh.values()); sn = sum(v["sign_n"] for v in gh.values())
    if nv:
        g["ghost"] = so <= sf
        cells["ghost"] = "%.4f/%.4f (n=%d) %s, sign-bad %.2f" % (so / nv, sf / nv, nv, ok(g["ghost"]), sb / max(sn, 1))
    else:
        g["ghost"] = None
        cells["ghost"] = "no modified px"
    rs = r.get("retention_slope_pct_per_frame") or {}
    vals = [(k, v) for k, v in rs.items() if fin(v)]
    if vals:
        g["ret"] = all(v >= -0.5 for _, v in vals)
        cells["ret"] = ", ".join("%s %+.2f" % ("dk" if k.startswith("static") else "tex", v) for k, v in vals) + " " + ok(g["ret"])
    else:
        g["ret"] = None
        cells["ret"] = "-"
    allv = [v for k_, v in g.items() if v is not None]
    g["ntested"] = len(allv)
    g["all"] = False if (allv and not all(allv)) else (True if (g["s17"] is True and len(allv) >= 3) else None)
    return cells, g


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--study", default=r"D:\codex\td2-study")
    ap.add_argument("--final", action="store_true", help="append the end marker")
    a = ap.parse_args(argv)
    L = ["# TD2 S-17b summary (method study: why the banding gate fails, and alternatives)", "",
         "Gates are FIXED (S-17 -30 % on still dark/sky; A.5: grain +-2 %/lag-1 +-0.02, flicker <= +0.5 dB, I-step p95 <= 1 with n >= 3,",
         "ghosting <= off, retention slope >= -0.5 %/frame). Contour excess = contours per 1000 px of the output minus the master own count.",
         "NO-BAND-OFF = the received frames have no measurable banding in that class (contour excess < %.1f per 1000 px and grain-free" % OFF_CONTOUR_MIN,
         "band vs clean truth < %.2f codes): that variant cannot test the gate. band_true net removes the master grain floor in quadrature (coding smooths grain, so net can clamp to 0)." % OFF_BAND_MIN, "H1 table uses fixed row regions (sky y<0.5H, dark y>0.6H); mode tables use master-derived block classes.", ""]
    h1 = os.path.join(a.study, "res", "s17b_h1.json")
    if os.path.isfile(h1):
        L += ["## H1: off-state banding per fixture variant (received vs master vs clean truth; n = sampled frames)", "",
              "| case | region | contour/1000px received | master (grain floor) | excess | band_true net codes | band G4-G12 vs master | n | verdict |",
              "|---|---|---|---|---|---|---|---|---|"]
        for cid, rr in json.load(open(h1)).items():
            for k, m in rr.items():
                band = m["contour_excess"] >= OFF_CONTOUR_MIN or m["band_true_net"] >= OFF_BAND_MIN
                L.append("| %s | %s | %.2f | %.2f | %+.2f | %.3f | %.3f | %d | %s |" % (
                    cid, k, m["cc_c"], m["cc_m"], m["contour_excess"], m["band_true_net"], m["gf"], m["n"],
                    "banded" if band else "NO-BAND-OFF"))
        L.append("")
    files = [f for f in sorted(glob.glob(os.path.join(a.study, "res", "s17b_*_*.json"))) if not f.endswith("_h1.json")]
    best = []
    for f in files:
        d = json.load(open(f))
        name = os.path.basename(f)[5:-5]
        off = d["modes"].get("off")
        if off is None:
            continue
        L += ["## %s (anchors=%s, frames %d-%d, anchor recall %.2f precision %.2f)" % (
            name, d["anchors"], d["f0"], d["f1"], d["anchor_score"]["anchor_recall"], d["anchor_score"]["anchor_precision"]),
            "class area %%: " + ", ".join("%s %.1f" % (k, 100 * v) for k, v in d["class_area"].items()), "",
            "| mode | S-17 | banding ratio vs off (abs out/off, n) | flicker dB vs off | I-step p95 | grain | ghost out/off | retention %/frame | PSNR all | VALID B | gate shares B | ALL |",
            "|---|---|---|---|---|---|---|---|---|---|---|---|"]
        for mname, r in d["modes"].items():
            c, g = gate_rows(d, r, off)
            gs = r.get("gate_shares_B") or {}
            gss = ", ".join("%s %.2f" % (k.replace("_share", ""), v) for k, v in gs.items() if k in ("fb_share", "still_share"))
            L.append("| %s | %s | %s | %s | %s | %s | %s | %s | %.2f | %s | %s | %s |" % (
                mname, c["s17"], c["band"], c["flicker"], c["istep"], c["grain"], c["ghost"], c["ret"], r["psnr_all"],
                "%.2f" % r["valid_block_share_B"] if r.get("valid_block_share_B") is not None else "-", gss or "-",
                ("-" if g["all"] is None else ok(g["all"])) + " (%d gates)" % g["ntested"]))
            if g["all"] is True:
                best.append((name, mname))
        L.append("")
    L += ["## Modes passing S-17 and every other measurable A.5 gate", ""]
    L += ["- %s : %s" % (n, m) for n, m in best] or ["- none"]
    L += [""]
    if a.final:
        L += ["<!-- END s17b -->", ""]
    open(os.path.join(a.study, "SUMMARY-s17b.md"), "w", encoding="utf8").write("\n".join(L))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
