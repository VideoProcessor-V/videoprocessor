# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Score the kit's anchor detector (decoded frames only) against the encoder truth for every corpus case.

  python -I tools/eval/td2/score_anchors.py [--study D:/codex/td2-study] [--out res/anchor_detector.md] [--only a,b]
"""
import argparse
import json
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors as an  # noqa: E402
import kitlib as kl  # noqa: E402


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--study", default=kl.STUDY)
    ap.add_argument("--out", default=None)
    ap.add_argument("--only", default="")
    a = ap.parse_args(argv)
    cases = json.load(open(os.path.join(a.study, "data", "data.json")))["cases"]
    only = [s for s in a.only.split(",") if s]
    lines = ["| case | lead | anchors truth/pred | anchor recall | anchor precision | I recall | I precision | false-anchor share |",
             "|---|---|---|---|---|---|---|---|"]
    tot = {0: [0, 0, 0], 2: [0, 0, 0]}
    for c in cases:
        if only and c["id"] not in only:
            continue
        C = kl.read_luma(c["coded"], c["w"], c["h"], 0, c["frames"])
        f = an.frame_features(C)
        for lead in (2, 0):
            s = an.score(c["types"], an.detect(f, lead), an.truth_anchor_flags(c["types"], c.get("qp")))
            lines.append("| %s | %s | %d/%d | %.2f | %.2f | %.2f | %.2f | %.2f |" % (
                c["id"], "L2" if lead else "causal", s["truth_anchors"], s["pred_anchors"], s["anchor_recall"],
                s["anchor_precision"], s["I_recall"], s["I_precision"], s["false_anchor_share"]))
            tp = s["anchor_recall"] * s["truth_anchors"]
            tot[lead][0] += tp; tot[lead][1] += s["truth_anchors"]; tot[lead][2] += s["pred_anchors"]
        print(lines[-2], flush=True)
    for lead in (2, 0):
        tp, nt, npred = tot[lead]
        lines.append("| **ALL** | %s | %d/%d | %.3f | %.3f | | | |" % ("L2" if lead else "causal", nt, npred, tp / max(nt, 1), tp / max(npred, 1)))
    txt = "\n".join(lines) + "\n"
    if a.out:
        open(a.out, "w", encoding="utf8").write(txt)
    print(txt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
