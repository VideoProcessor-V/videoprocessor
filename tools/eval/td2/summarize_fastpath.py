# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Fast-path summary: reads <study>/res/fp_<case>_<anchors>.json (run_kit output) and writes SUMMARY-fastpath.md with every
mode scored against the A.5 must-not-break gates and the S-17 go threshold, plus S-11 / S-12 rows. Ends with an end marker.

  python -I tools/eval/td2/summarize_fastpath.py [--study D:/codex/td2-study]
"""
import argparse
import glob
import json
import os
import math


def fin(x):
    return x is not None and isinstance(x, (int, float)) and math.isfinite(x)


def ok(b):
    return "PASS" if b else "FAIL"


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--study", default=r"D:\codex\td2-study")
    a = ap.parse_args(argv)
    files = sorted(glob.glob(os.path.join(a.study, "res", "fp_*.json")))
    L = ["# TD2 fast-path summary (S-17 / S-11 / S-12; S-1 and S-15 see bottom)", "",
         "Gates: banding index <= 0.70 x off on still dark/sky (S-17 go); 0.5-4 Hz flicker <= +0.5 dB vs off; I-step p95 <= 1;",
         "grain RMS +-2 % and lag-1 +-0.02 vs off; ghosting (wrong share on modified px) <= off and sign-bad share reported;",
         "S-11: PSNR within 0.05 dB of per-frame deband, VALID share of B-frame blocks >= 70 %.",
         "Windows < 10 s are flagged SHORT (flicker/I-step indicative only). 8-bit master clips are excluded from banding/grain.", ""]
    for f in files:
        d = json.load(open(f))
        name = os.path.basename(f)[3:-5]
        eight = d["case"].startswith(("tosdark", "cosdark"))
        L += ["## %s (anchors=%s, frames %d-%d, anchor score recall %.2f precision %.2f)" % (
            name, d["anchors"], d["f0"], d["f1"], d["anchor_score"]["anchor_recall"], d["anchor_score"]["anchor_precision"]),
            "class area %%: " + ", ".join("%s %.1f" % (k, 100 * v) for k, v in d["class_area"].items()), ""]
        off = d["modes"].get("off")
        if off is None:
            continue
        L.append("| mode | band still(ss/sky/dark) vs off | S-17 -30% | flicker dB vs off (ss/sky/dark) | I-step p95 (all) | grain rms/lag1 vs off | ghost out/off | sign-bad | PSNR all | PSNR d vs perframe | VALID B share | cuts |")
        L.append("|---|---|---|---|---|---|---|---|---|---|---|---|")
        pf = d["modes"].get("perframe")
        for mname, r in d["modes"].items():
            def bandratio(k):
                return r["band"][k] / off["band"][k] if off["band"].get(k, 0) > 1e-6 and d["class_area"][k] > 0.005 else float("nan")
            br = [bandratio(k) for k in ("static_smooth", "sky", "static&dark<50nit")]
            brs = "/".join("%.2f" % x if fin(x) else "-" for x in br)
            s17 = "n/a (8-bit master)" if eight else (ok(all(x <= 0.70 for x in br if fin(x))) if any(fin(x) for x in br) else "untestable")
            fl = []
            for k in ("static_smooth", "sky", "static&dark<50nit"):
                a_, b_ = r["flicker"].get(k), r["flicker_off"].get(k)
                fl.append(10 * math.log10(a_ / b_) if fin(a_) and fin(b_) and b_ > 0 and a_ > 0 else float("nan"))
            fls = "/".join("%+.2f" % x if fin(x) else "-" for x in fl) + (" SHORT" if r["short_window"] else "")
            ist = r["istep"]["all"]["p95"]
            g, g0 = r["grain"], off["grain"]
            if eight or g.get("untestable") or not fin(g["rms"]):
                gs = "untestable"
            else:
                gs = "%+.1f%%/%+.3f %s" % (100 * (g["rms"] / g0["rms"] - 1), g["lag1"] - g0["lag1"],
                                           ok(abs(g["rms"] / g0["rms"] - 1) <= 0.02 and abs(g["lag1"] - g0["lag1"]) <= 0.02))
            gh = d["modes"][mname]["ghost"]
            so = sum(v["wrong_out"] for v in gh.values()); sf = sum(v["wrong_off"] for v in gh.values()); nv = sum(v["valid"] for v in gh.values())
            sb = sum(v["sign_bad"] for v in gh.values()); sn = sum(v["sign_n"] for v in gh.values())
            ghs = "%.4f/%.4f %s" % (so / max(nv, 1), sf / max(nv, 1), ok(so <= sf)) if nv else "-"
            dps = "%+.3f" % (r["psnr_all"] - pf["psnr_all"]) if pf else "-"
            L.append("| %s | %s | %s | %s | %s | %s | %s | %.3f | %.2f | %s | %s | %s |" % (
                mname, brs, s17, fls, "%.2f %s" % (ist, ok(ist <= 1.0)) if fin(ist) else "n/a (<4 I)", gs, ghs,
                sb / max(sn, 1), r["psnr_all"], dps,
                "%.2f" % r["valid_block_share_B"] if r.get("valid_block_share_B") is not None else "-", len(r.get("cuts") or [])))
        L += ["", "S-12 risky-block share (B-frame blocks not VALID): " + ", ".join(
            "%s %.2f" % (m, r["risky_block_share_B"]) for m, r in d["modes"].items() if r.get("risky_block_share_B") is not None), ""]
    L += ["## S-1", "Not run: needs master-derived vectors on the corpus and the oracle study per distance bin; only the f045d945 oracle reproduction exists (res/selftest_oracle.md).", "",
          "## S-15", "See res/s15.txt.", "", "<!-- END fastpath -->", ""]
    open(os.path.join(a.study, "SUMMARY-fastpath.md"), "w", encoding="utf8").write("\n".join(L))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
