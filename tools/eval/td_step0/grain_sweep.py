# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Grain preservation per arm for the band / grain sweep (owner 2026-11-28), with the eval harness's own grain measures.

Run: python -I grain_sweep.py <run> <stream_id>
Reads the harness's +gt dumps (<run>\\<stream>\\grain\\{master,recv,<arm>}.f32: per window frame, the grain regions of
grain_tiles.json row-major float32) and computes, on the flat master tiles (tools/eval/eval_metrics.py, reused as is:
grain_residual = plane - gaussian(plane, 2 px) on each region, then the inner tile; _high_band_share; _lag1):
  rms_vs_master  = rms(out residual) / rms(master residual)   (> 1: grain or noise ADDED beyond the master)
  rms_vs_recv    = rms(out residual) / rms(received residual) (< 1: grain AVERAGED AWAY; eval gate |r - 1| <= 0.05)
  hb_vs_recv     = high temporal band share of the residual, out / received (< 1: temporal averaging)
  lag1_vs_recv   = lag-1 temporal correlation of the residual, out - received (eval gate: rise <= 0.05)
Every frame of the window is used (peaks pass through unchanged in every arm)."""
import json
import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import eval_metrics as em  # noqa: E402

RUNS = r"D:\testclips\td-step0\runs"


def blocks(path, regs):
    a = np.fromfile(path, np.float32).astype(np.float64)
    per = sum(r["h"] * r["w"] for r in regs)
    nf = a.size // per
    a = a[: nf * per].reshape(nf, per)
    out, off = [], 0
    for r in regs:
        n = r["h"] * r["w"]
        seq = a[:, off: off + n].reshape(nf, r["h"], r["w"])
        off += n
        res = np.stack([em.grain_residual(f) for f in seq])
        out.append(res[:, r["ty"]: r["ty"] + r["t"], r["tx"]: r["tx"] + r["t"]])
    return out, nf


def main():
    run, sid = sys.argv[1], sys.argv[2]
    rd = os.path.join(RUNS, run, sid)
    gt = json.load(open(os.path.join(rd, "grain_tiles.json")))
    regs = gt["regions"]
    gd = os.path.join(rd, "grain")
    M, nfm = blocks(os.path.join(gd, "master.f32"), regs)
    R, nfr = blocks(os.path.join(gd, "recv.f32"), regs)
    ss = lambda bl: sum(float(np.sum(b * b)) for b in bl)
    sM, sR = ss(M), ss(R)
    hM, hR = em._high_band_share(M), em._high_band_share(R)
    lM, lR = em._lag1(M), em._lag1(R)
    print("## grain preservation: %s / %s, %d tiles of %d px (eval_metrics flat-tile rule%s), %d frames" % (
        run, sid, len(regs), regs[0]["t"] if regs else 0, ", DARK variant" if gt.get("dark") else "", min(nfm, nfr)))
    print("received vs master: rms %.3f, high temporal band %.3f, lag-1 %+.3f" % (math.sqrt(sR / sM), hR / hM if hM else float("nan"), lR - lM))
    print("| arm | rms vs master | rms vs received | high temporal band vs received | lag-1 vs received | verdict |")
    print("|---|---|---|---|---|---|")
    for fn in sorted(os.listdir(gd)):
        if not fn.endswith(".f32") or fn in ("master.f32", "recv.f32"):
            continue
        O, nfo = blocks(os.path.join(gd, fn), regs)
        n = min(nfo, nfm, nfr)
        if n < 8:
            continue
        sO = ss([b[:n] for b in O])
        sRn, sMn = ss([b[:n] for b in R]), ss([b[:n] for b in M])
        hO, hRn = em._high_band_share([b[:n] for b in O]), em._high_band_share([b[:n] for b in R])
        lO, lRn = em._lag1([b[:n] for b in O]), em._lag1([b[:n] for b in R])
        rr = math.sqrt(sO / sRn)
        lag = lO - lRn
        ok = (rr >= 1.0 - em.GRAIN_TOL) and (lag <= em.GRAIN_LAG1_TOL) and (math.sqrt(sO / sMn) <= max(1.0, math.sqrt(sRn / sMn)) * (1.0 + em.GRAIN_TOL))
        print("| %s | %.3f | %.3f | %.3f | %+.4f | %s |" % (fn[:-4], math.sqrt(sO / sMn), rr, hO / hRn if hRn else float("nan"), lag,
                                                             "kept" if ok else "CHANGED"))


if __name__ == "__main__":
    main()
