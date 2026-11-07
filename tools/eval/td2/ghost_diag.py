# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Ghost diagnosis (S-17c): WHERE do the newly-wrong pixels of a stage-0 mode sit?

ghost metric (metrics.ghost_report): over MODIFIED pixels (|O - C| > 0.5), wrong = |G2(.) - G2(master)| > 12 codes; ghost 'out' is
counted on the output, 'off' on the received frame. out > off means the repair pushed pixels over the 12-code line. A pixel is
NEWLY wrong when the received frame was within the line and the output is not. For those pixels this script reports:
  edge share      fraction on master edges (|grad G2(M)| > 4 codes/px, dilated 5 px) vs the area share of that class
  moving share    fraction in blocks with coded-flow motion >= 0.5 px/frame vs area share
  pre-error       median |G2(C) - G2(M)| of the received frame there (close to 12 = threshold effect, not a ghost)
  delta           median |O - C| there, and the share whose delta sign disagrees with sign(M - C)
  python -I tools/eval/td2/ghost_diag.py --case bos_r25 --f0 0 --f1 60 --modes perframe,carry:b01 --out FILE.json
"""
import argparse
import json
import os
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import carry  # noqa: E402
import kitlib as kl  # noqa: E402
import run_kit as rk  # noqa: E402
from kitlib import G, px_mask  # noqa: E402


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--case", required=True)
    ap.add_argument("--data", default=None)
    ap.add_argument("--f0", type=int, default=0)
    ap.add_argument("--f1", type=int, default=60)
    ap.add_argument("--modes", default="perframe,carry:b01")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    case = kl.load_case(a.case, a.data)
    W, H, fps = case["w"], case["h"], case["fps"]
    M = kl.read_luma(case["master"], W, H, a.f0, a.f1)
    C = kl.read_luma(case["coded"], W, H, a.f0, a.f1)
    types = case["types"][a.f0:a.f1]
    qp = (case.get("qp") or [None] * case["frames"])[a.f0:a.f1]
    fl = kl.FlowSet(os.path.join(kl.STUDY, "vec", a.case, "disref"), H, W, off=a.f0)
    dist = rk.dist_from_anchor(types)
    res = {}
    for spec in a.modes.split(","):
        head, *flags = spec.split("+")
        mode, _, band = head.partition(":")
        O, _ = carry.run_stage0(C, fl, types, fps, qp, mode=mode, band=band or "b01", cfg=carry.cfg_from_spec(flags), telemetry=False)
        acc = dict(mod=0, valid_wrong_out=0, wrong_off=0, new=0, new_edge=0, new_mov=0, area_edge=0, area_mov=0, area_mod=0,
                   pre=[], dl=[], sign_bad=0, resolved=0, frames=0)
        for t in range(a.f1 - a.f0):
            if dist[t] == 0 or t % 2:
                continue
            m, c, o = M[t], C[t], O[t]
            mod = np.abs(o - c) > 0.5
            g2m, g2c, g2o = G(m, 2.0), G(c, 2.0), G(o, 2.0)
            wrong_o, wrong_c = np.abs(g2o - g2m) > 12.0, np.abs(g2c - g2m) > 12.0
            new = mod & wrong_o & ~wrong_c
            gx = cv2.Sobel(g2m, cv2.CV_32F, 1, 0, ksize=3) / 8.0
            gy = cv2.Sobel(g2m, cv2.CV_32F, 0, 1, ksize=3) / 8.0
            edge = cv2.dilate((np.sqrt(gx * gx + gy * gy) > 4.0).astype(np.uint8), np.ones((11, 11), np.uint8)) > 0
            mot = px_mask(kl.block_motion(fl.pair(t, t - 1)) >= 0.5, H, W) > 0.5 if t > 0 else np.zeros((H, W), bool)
            acc["frames"] += 1
            acc["mod"] += int(mod.sum()); acc["valid_wrong_out"] += int((mod & wrong_o).sum()); acc["wrong_off"] += int((mod & wrong_c).sum())
            acc["resolved"] += int((mod & wrong_c & ~wrong_o).sum())
            acc["new"] += int(new.sum()); acc["new_edge"] += int((new & edge).sum()); acc["new_mov"] += int((new & mot).sum())
            acc["area_edge"] += int((mod & edge).sum()); acc["area_mov"] += int((mod & mot).sum())
            if new.any():
                acc["pre"].append(np.abs(g2c - g2m)[new]); acc["dl"].append(np.abs(o - c)[new])
                acc["sign_bad"] += int((new & (np.sign(o - c) != np.sign(g2m - g2c))).sum())
        pre = np.concatenate(acc["pre"]) if acc["pre"] else np.zeros(1)
        dl = np.concatenate(acc["dl"]) if acc["dl"] else np.zeros(1)
        n = max(acc["new"], 1)
        r = dict(frames=acc["frames"], modified_px=acc["mod"], wrong_off=acc["wrong_off"], wrong_out=acc["valid_wrong_out"],
                 resolved=acc["resolved"], newly_wrong=acc["new"],
                 new_on_edges=acc["new_edge"] / n, edge_area_share=acc["area_edge"] / max(acc["mod"], 1),
                 new_in_moving=acc["new_mov"] / n, moving_area_share=acc["area_mov"] / max(acc["mod"], 1),
                 pre_error_median=float(np.median(pre)), pre_error_p90=float(np.percentile(pre, 90)),
                 delta_median=float(np.median(dl)), delta_p90=float(np.percentile(dl, 90)), sign_bad_share=acc["sign_bad"] / n)
        res[spec] = r
        print(a.case, spec, json.dumps({k: (round(v, 4) if isinstance(v, float) else v) for k, v in r.items()}), flush=True)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    json.dump(res, open(a.out, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
