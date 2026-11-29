# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Band / grain sweep report (owner 2026-11-28): per arm and region class, the ceiling share kept and the HF balance.

Run: python -I sweep_report.py <run> <stream_id> [--base ORP_none+gt]
Uses report.py's loader and gain law (valley frames, region-masked dB) on the harness cells. Per arm and class:
  dB          valley dB vs received
  share       dB / dB of the base arm (the full ceiling: L+M+H at the U2 crossovers)
  HF/recv     Laplacian energy of the output / the received picture's (< 1: fine detail or noise removed)
  HF/master   Laplacian energy of the output / the master's (> 1: energy beyond the master)
  flicker     0.5-4 Hz energy ratio of the cell-mean error vs received, over the cells in that class for >= half the window
Classes: dark, flat, texture, edge, moving, chroma_edge, defocus (when labelled); face is not labelled (no detector yet)."""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import report as R  # noqa: E402

CLS = ["all", "dark", "flat", "texture", "edge", "moving", "chroma_edge", "defocus"]


def main():
    run, sid = sys.argv[1], sys.argv[2]
    base = sys.argv[sys.argv.index("--base") + 1] if "--base" in sys.argv else "ORP_none+gt"
    S = R.load_stream(run, sid)
    rec, masks, nf = S["rec"], S["masks"], S["nf"]
    valley = [i for i in range(nf) if not S["tp"][i]]
    v = np.array(valley, int)
    cls = [c for c in CLS if masks[c].any()]
    res = {}
    for arm, a in S["arms"].items():
        row = {}
        for c in cls:
            g, _ = R.masked_gain(rec[..., 0], a[..., 0], masks[c], valley)
            m = masks[c][v]
            hf_r = float(a[v][..., 3][m].sum() / max(rec[v][..., 3][m].sum(), 1e-12)) if m.any() else float("nan")
            hf_m = float(a[v][..., 3][m].sum() / max(rec[v][..., 4][m].sum(), 1e-12)) if m.any() else float("nan")
            stat = masks[c].mean(axis=0) >= 0.5
            fl = R.flicker_ratio(rec[..., 1][:, stat], a[..., 1][:, stat], S["fps"]) if stat.any() else float("nan")
            row[c] = (g, hf_r, hf_m, fl)
        res[arm] = row
    b = res.get(base)
    print("## band / grain sweep: %s / %s (window %d frames, %d valleys); share = dB / %s" % (run, sid, nf, len(valley), base))
    for c in cls:
        print("\n### class %s (%.0f %% of cells)" % (c, 100.0 * masks[c].mean()))
        print("| arm | dB | share of ceiling | HF / recv | HF / master | flicker |")
        print("|---|---|---|---|---|---|")
        for arm in sorted(res):
            g, hr, hm, fl = res[arm][c]
            sh = (g / b[c][0]) if b and abs(b[c][0]) > 1e-6 else float("nan")
            print("| %s | %+.3f | %s | %.3f | %.3f | %.3f |" % (arm, g, ("%.0f%%" % (100 * sh)) if sh == sh else "-", hr, hm, fl))


if __name__ == "__main__":
    main()
