# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""H1 check: off-state banding of fixture variants (is there anything for the gate to repair?).
Per case: contour density (per 1000 px) of the RECEIVED frames vs the MASTER (excess = banding), band_gf of received vs
master and (synthetic) net band_true vs the clean float truth, on the sky and static-dark-ramp regions of the fixture.
  python -I tools/eval/td2/h1_offstate.py --cases sg00_r25,sg03_r25 [--frames 0:60] [--out file.json]
"""
import argparse
import json
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kitlib as kl
import metrics as mt
import synth_fixture as sf


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", required=True)
    ap.add_argument("--frames", default="0:24")
    ap.add_argument("--stride", type=int, default=4)
    ap.add_argument("--out", default=None)
    a = ap.parse_args(argv)
    f0, f1 = [int(x) for x in a.frames.split(":")]
    bf = sf.base_field()
    H, W = sf.H, sf.W
    yy = np.arange(H)[:, None] * np.ones((1, W))
    regions = {"sky": yy < H * 0.5, "dark": yy > H * 0.6}
    res = {}
    for cid in a.cases.split(","):
        c = kl.load_case(cid)
        M = kl.read_luma(c["master"], W, H, f0, f1)
        C = kl.read_luma(c["coded"], W, H, f0, f1)
        r = {}
        for k, mk in regions.items():
            acc = dict(cc_c=[], cc_m=[], gf=[], bt=[], bt_m=[])
            for t in range(0, f1 - f0, a.stride):
                cl = sf.clean_frame(f0 + t, bf).astype(np.float32)
                acc["cc_c"].append(mt.contour_density(C[t], mk)[0]); acc["cc_m"].append(mt.contour_density(M[t], mk)[0])
                acc["gf"].append(mt.band_gf(M[t], C[t], mk))
                acc["bt"].append(mt.band_gf(cl, C[t], mk)); acc["bt_m"].append(mt.band_gf(cl, M[t], mk))
            m = {q: float(np.mean(v)) for q, v in acc.items()}
            m["contour_excess"] = m["cc_c"] - m["cc_m"]
            m["band_true_net"] = float(np.sqrt(max(m["bt"] ** 2 - m["bt_m"] ** 2, 0.0)))
            m["n"] = len(acc["gf"])
            r[k] = m
        res[cid] = r
        print(cid, json.dumps({k: {q: round(v, 3) for q, v in m.items()} for k, m in r.items()}), flush=True)
    if a.out:
        json.dump(res, open(a.out, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
