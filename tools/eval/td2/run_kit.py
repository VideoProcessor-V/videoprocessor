# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Driver: run stage-0 kit modes on a corpus case and report the A.3 metrics per region class (SMOKE use in phase 1;
the S-11/S-12/S-17 study runs come after the independent audit).

  python -I tools/eval/td2/run_kit.py --case bos_r25 [--f0 0 --f1 120] [--anchors truth|detect2|detect0]
      [--modes off,perframe,carry:b0,carry:b01,carry:full,carry_param] [--vec DIR] --out D:/codex/td2-study/res/kit_bos_r25.json
Vectors default to <study>/vec/<case>/disref (computed from the RECEIVED frames: engine vectors, past-only use).
"""
import argparse
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors as an  # noqa: E402
import carry  # noqa: E402
import kitlib as kl  # noqa: E402
import metrics as mt  # noqa: E402
from kitlib import G, bmean, hb, px_mask  # noqa: E402

CLASSES = ["all", "static_smooth", "static&dark<50nit", "sky", "texture", "camera"]
DBINS = [("1-3", 1, 3), ("4-16", 4, 16), ("17+", 17, 10 ** 6)]


def class_masks(M, flows, f0, f1, nsamp=6):
    """class masks (blocks). F10: static = master temporal difference < 2.5 codes in EVERY sampled frame pair (stride 2,
    not a 6-frame mean); texture/smooth/dark from the time-mean master; camera/motion from coded flow samples."""
    T = f1 - f0
    m = np.mean(M[::max(1, T // 8)], axis=0).astype(np.float32)
    idx = np.linspace(1, T - 1, nsamp).astype(int)
    mot = np.mean([kl.block_motion(flows.pair(i, i - 1)) for i in idx], axis=0)
    td = None
    for i in range(1, T):
        d = kl.bmean(np.abs(G(M[i], 2.0) - G(M[i - 1], 2.0)))
        td = d if td is None else np.maximum(td, d)
    cl = kl.classes(m, mot, tdiff=td)
    return {k: cl[k] for k in CLASSES}, mot


def dist_from_anchor(types):
    d, last = [], 0
    for t, ty in enumerate(types):
        if ty in "IP":
            last = t
        d.append(t - last)
    return d


def evaluate(M, C, O, types, fps, cls, tiles, I_idx, f0, dist, M_bm=None, C_bm=None):
    T, H, W = M.shape
    pm = {k: px_mask(v, H, W) for k, v in cls.items()}
    nb = {k: float(pm[k].sum()) for k in cls}
    res = dict(band={}, contours={}, flicker={}, flicker_off={}, flicker_master={}, istep={}, ghost={}, retention={},
               window_s=T / fps, short_window=bool(T / fps < 10.0))
    sse = {k: 0.0 for k in cls}
    bm_series = np.stack([bmean(O[t]) for t in range(T)])
    ghost = {d[0]: dict(valid=0, wrong_off=0, wrong_out=0, sign_bad=0, sign_n=0) for d in DBINS}
    ret, retc, cc = {}, {}, {k: 0.0 for k in ("static_smooth", "sky", "static&dark<50nit")}
    cc_m = dict(cc)
    for t in range(T):
        d = G(O[t] - M[t], 2.0)
        d = d - G(d, 10.0)
        for k in cls:
            sse[k] += float((d * d * pm[k]).sum())
        if t % 4 == 0:
            for k in cc:
                cc[k] += mt.contour_count(O[t], pm[k]); cc_m[k] += mt.contour_count(M[t], pm[k])
        mod = np.abs(O[t] - C[t]) > 0.5
        for name, lo, hi in DBINS:
            if lo <= dist[t] <= hi and dist[t] > 0:
                g = mt.ghost_report(M[t], O[t], C[t], mod)
                for k_ in ghost[name]:
                    ghost[name][k_] += g[k_]
        if dist[t] > 0 and t % 2 == 0:
            for k in ("static&dark<50nit", "texture"):
                msk = pm[k] > 0
                if msk.any():
                    ret.setdefault(k, {}).setdefault(dist[t], []).append(mt.retention(M[t], O[t], msk))
                    retc.setdefault(k, {}).setdefault(dist[t], []).append(mt.retention_corr(M[t], O[t], msk))
    nT = len(range(0, T, 4))
    for k in cls:
        res["band"][k] = float(np.sqrt(sse[k] / max(T * nb[k], 1.0)))
        sl = (slice(None), slice(0, cls[k].shape[0]), slice(0, cls[k].shape[1]))
        res["flicker"][k] = mt.flicker_energy(None, fps, cls[k], block_means=bm_series[sl])
        res["flicker_off"][k] = mt.flicker_energy(None, fps, cls[k], block_means=C_bm[sl])
        res["flicker_master"][k] = mt.flicker_energy(None, fps, cls[k], block_means=M_bm[sl])
        res["istep"][k] = mt.istep_ratio(C, O, I_idx, cls[k])
    res["contours"] = {k: dict(out=cc[k] / nT, master=cc_m[k] / nT) for k in cc}
    res["istep_bands"] = mt.istep_bands(C, O, I_idx, cls["all"]) if len(I_idx) else {}
    res["ghost"] = {d: dict(g, share_out=g["wrong_out"] / max(g["valid"], 1), share_off=g["wrong_off"] / max(g["valid"], 1),
                            sign_bad_share=g["sign_bad"] / max(g["sign_n"], 1)) for d, g in ghost.items()}
    res["retention_slope_pct_per_frame"] = {k: mt.detail_slope({p: float(np.nanmean(v)) for p, v in pos.items()})
                                           for k, pos in ret.items()}
    res["retention_corr_slope_pct_per_frame"] = {k: mt.detail_slope({p: float(np.nanmean(v)) for p, v in pos.items()})
                                                for k, pos in retc.items()}
    res["grain"] = mt.grain_stats(O, tiles)
    res["psnr_by_type"] = mt.psnr_by_type(M, O, types)
    res["psnr_all"] = float(kl.psnr(sum(float(((M[t] - O[t]) ** 2).sum()) for t in range(T)), M.size))
    return res


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--case", required=True)
    ap.add_argument("--data", default=None)
    ap.add_argument("--f0", type=int, default=0)
    ap.add_argument("--f1", type=int, default=0)
    ap.add_argument("--anchors", default="truth")
    ap.add_argument("--modes", default="off,perframe,carry:b0,carry:b01,carry:full,carry_param")
    ap.add_argument("--vec", default=None)
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    case = kl.load_case(a.case, a.data)
    W, H, fps = case["w"], case["h"], case["fps"]
    f1 = a.f1 or case["frames"]
    f0 = a.f0
    M = kl.read_luma(case["master"], W, H, f0, f1)
    C = kl.read_luma(case["coded"], W, H, f0, f1)
    T = f1 - f0
    truth = case["types"][f0:f1]
    qp = (case.get("qp") or [None] * case["frames"])[f0:f1]
    vec = a.vec or os.path.join(kl.STUDY, "vec", a.case, "disref")
    fl = kl.FlowSet(vec, H, W, off=f0)
    # the window must start on an I (closed GOP) so index t of the arrays equals frame f0 + t
    if a.anchors == "truth":
        atype = truth
    else:
        lead = int(a.anchors[-1])
        feats = an.frame_features(C)
        atype = an.detect(feats, lead)
    sc = an.score(truth, atype, an.truth_anchor_flags(truth, qp))
    cls, mot = class_masks(M, fl, f0, f1)
    tiles = mt.flat_tiles(M)
    I_idx = [t for t, ty in enumerate(truth) if ty == "I" and t > 0]
    dist = dist_from_anchor(atype)
    out = dict(case=a.case, f0=f0, f1=f1, anchors=a.anchors, anchor_score=sc,
               class_area={k: float(v.mean()) for k, v in cls.items()}, modes={})
    M_bm = np.stack([kl.bmean(f) for f in M]); C_bm = np.stack([kl.bmean(f) for f in C])
    base = None
    for spec in a.modes.split(","):
        mode, _, band = spec.partition(":")
        t0 = time.time()
        O, tel = carry.run_stage0(C, fl, atype, fps, qp, mode=mode, band=band or "b01")
        r = evaluate(M, C, O, truth, fps, cls, tiles, I_idx, f0, dist, M_bm, C_bm)
        r["seconds"] = time.time() - t0
        r["transitions"] = tel.get("transitions", {})
        r["cuts"] = tel.get("cuts")
        nonanc = [f for f in tel.get("frames", []) if f["type"] == "B" and "states" in f]
        r["valid_block_share_B"] = float(np.mean([f["states"][carry.VALID] / max(sum(f["states"]), 1) for f in nonanc])) if nonanc else None
        r["risky_block_share_B"] = (1.0 - r["valid_block_share_B"]) if nonanc else None   # S-12 proxy: B-frame blocks not VALID
        r["applied_mean"] = float(np.mean([f["applied"] for f in tel["frames"]])) if tel.get("frames") else None
        out["modes"][spec] = r
        print("%s %s %.0fs  band(static_smooth)=%.3f band(all)=%.3f" % (a.case, spec, r["seconds"], r["band"]["static_smooth"], r["band"]["all"]), flush=True)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    json.dump(out, open(a.out, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
