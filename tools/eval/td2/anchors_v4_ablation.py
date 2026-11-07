# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Ablation on the cached v3 features (feat3), v3 QP-based truth, lead 2, leave-one-content-out, thr 0.6.
  python -I tools/eval/td2/anchors_v4_ablation.py [--out D:/codex/td2-study/anchors/v4/ablation.md]"""
import argparse
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import score_anchors_v3 as s3  # noqa: E402
import anchors_v4 as a4  # noqa: E402

native = s3.native


def loco(D, mk, mix, lead=2):
    """mix(d) -> bool: row d is a training row. Native rows are evaluated. returns id -> (roles, pa)."""
    out = {}
    groups = sorted(set(d["group"] for d in D if native(d)))
    for g in groups:
        tr = [d for d in D if mix(d) and d["group"] != g]
        it = [(d["F"], d["truth"], d["types"], np.ones(d["n"], bool)) for d in tr]
        det = mk(lead).fit(it, [d["group"] for d in tr])
        for d in D:
            if native(d) and d["group"] == g:
                r, pa, _ = det.predict(d["F"])
                out[d["id"]] = (r, pa)
    return out


def rows(D, res, label, sel):
    L = []
    for fam in ("x265", "x264", "av1"):
        a = s3.Acc()
        for d in D:
            if native(d) and d["codec"] == fam and d["id"] in res and sel(d):
                a.add(d, *res[d["id"]])
        v = a.v

        def r(x, y):
            return x / max(y, 1)
        L.append("| %s | %s | %.3f | %.3f | %.1f%% | %.1f%% |" % (label, fam, r(v["tpa"], v["ta"]), r(v["tpa"], v["pa"]),
                                                            100 * r(v["wrong"], v["nconf"]), 100 * r(v["abst"] + v["halt"], v["n"])))
    return L


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(s3.ADIR, "v4", "ablation.md"))
    a = ap.parse_args()
    D = s3.load_all()
    old = lambda d: not d["id"].startswith("bos4k_")   # v2 setup: no bos4k x264/av1 rows (x265 4K bos_r8k4 was in)
    nat = lambda d: native(d)
    scl = lambda d: native(d) or d["family"] == "scaled"
    L = ["# anchors v4 - ablation (cached feat3, v3 QP truth, lead 2, thr 0.60, LOCO; evaluated on the native non-4K rows)", "",
         "| row | codec | anchor recall | anchor precision | confident-wrong | abstain |", "|---|---|---|---|---|---|"]
    spec = [
        ("a   v2 feats + v2 peak stage-2, mix without 4K (v2 setup)", dict(feats="v2", s2="peak"), old),
        ("a1  v2 feats + v2 peak stage-2, mix incl. native 4K", dict(feats="v2", s2="peak"), nat),
        ("a2  v2 feats, stage 1 only", dict(feats="v2", s2="none"), nat),
        ("b0  + flow/skip feats, stage 1 only", dict(feats="v3", s2="none"), nat),
        ("b1  + flow/skip feats + v2 peak stage-2", dict(feats="v3", s2="peak"), nat),
        ("c   + lock stage-2 (= v3)", dict(feats="v3", s2="lock"), nat),
        ("d1  v3 (c), mix incl. scaled rows", dict(feats="v3", s2="lock"), scl),
        ("d2  v2 feats + peak, mix incl. scaled rows", dict(feats="v2", s2="peak"), scl),
        ("d3  v3 (c), mix without 4K rows", dict(feats="v3", s2="lock"), old),
    ]
    for label, kw, mix in spec:
        t = time.time()
        res = loco(D, lambda lead, kw=kw: a4.Det4(lead, **kw), mix)
        L += rows(D, res, label, old)
        print(label, "%.0fs" % (time.time() - t), flush=True)
        print("\n".join(L[-3:]), flush=True)
    open(a.out, "w", encoding="utf8").write("\n".join(L) + "\n")


if __name__ == "__main__":
    main()
