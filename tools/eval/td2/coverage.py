# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""S-0 truth coverage table (markdown) from <study>/data/data.json, vector dirs and (optional) kit result JSONs.

  python -I tools/eval/td2/coverage.py [--study D:/codex/td2-study] [--out D:/codex/td2-study/res/truth_coverage.md]
"""
import argparse
import glob
import json
import os

import numpy as np


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--study", default=r"D:\codex\td2-study")
    ap.add_argument("--out", default=None)
    a = ap.parse_args(argv)
    cases = json.load(open(os.path.join(a.study, "data", "data.json")))["cases"]
    lines = ["| case | raster | fps | frames | I/P/B (ref-B) | ffprobe=csv types | QP I/P/B | kbps (actual) | keyint | master | vectors (pairs) | class area % (static_smooth / static-dark / sky / texture / camera) |",
             "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for c in cases:
        ty = c["types"]
        rb = c.get("ref_types", "")
        agree = sum(1 for x, y in zip(c["ffprobe_types"], ty) if x == y)
        qp = c.get("qp") or []
        q = {}
        for t_, p_ in zip(ty, qp):
            if p_ is not None:
                q.setdefault(t_, []).append(p_)
        qs = "/".join("%.1f" % np.mean(q[k]) if k in q else "-" for k in "IPB")
        bits = c.get("bits") or []
        act = (sum(b for b in bits if b) / 8.0 * 8.0 / (c["frames"] / c["fps"]) / 1000.0) if bits else float("nan")
        nb = sum(1 for x in rb if x == "b")
        vd = os.path.join(a.study, "vec", c["id"], "disref")
        nv = len(glob.glob(os.path.join(vd, "flow_*.npy"))) // 2 if os.path.isdir(vd) else 0
        area = "-"
        kr = os.path.join(a.study, "res", "kit_%s_classes.json" % c["id"])
        if not os.path.isfile(kr):
            kr = os.path.join(a.study, "res", "kit_%s.json" % c["id"])
        if os.path.isfile(kr):
            ca = json.load(open(kr))["class_area"]
            area = " / ".join("%.1f" % (100 * ca[k]) for k in ("static_smooth", "static&dark<50nit", "sky", "texture", "camera"))
        lines.append("| %s | %dx%d | %.3f | %d | %d/%d/%d (%d) | %d/%d | %s | %.0f (%.0f) | %d | %s | %d | %s |" % (
            c["id"], c["w"], c["h"], c["fps"], c["frames"], ty.count("I"), ty.count("P"), ty.count("B"), nb, agree, c["frames"],
            qs, c["kbps"], act, c["keyint"], c["master_kind"], nv, area))
    txt = "\n".join(lines) + "\n"
    if a.out:
        open(a.out, "w", encoding="utf8").write(txt)
    print(txt)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
