# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""f045d945 oracle study (4k_tables.md sections 2-4) re-implemented on the kit helpers, for the kit self-test.

Same method as the f045d945 region4k.py (luma, B-frame targets, per-16 px block best single reference and strength
chosen WITH the master = upper bounds; chain A = I-frame chain from composed master vectors, fwd-bwd + residual validity;
chain B = anchor gain/offset maps; P-nearest; sigma-4 base swap with the band error), but the class masks, block
sums, band error and flow composition come from kitlib / metrics so a kit change that breaks the oracle is caught.

  python -I tools/eval/td2/oracle.py --case bos_st_2160p --data D:/codex/td2-study/data/data_selftest.json \
      --vec D:/codex/td2-study/vec/bos_st_master/disref --out D:/codex/td2-study/res/oracle_bos_st.json
"""
import argparse
import json
import os
import sys
import time

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import kitlib as kl  # noqa: E402
from kitlib import BLK, G, hb, bsum, bilinear, warp  # noqa: E402
import metrics as mt  # noqa: E402


def red_blocks(e, ds, mask=None):
    if mask is not None:
        e = e * mask
    E = bsum(e * e)
    best = np.zeros_like(E)
    for d in ds:
        if mask is not None:
            d = d * mask
        ed, dd = bsum(e * d), bsum(d * d)
        a = np.clip(ed / np.maximum(dd, 1e-9), 0, 1)
        best = np.maximum(best, 2 * a * ed - a * a * dd)
    return best, E


def dbgain(E, red):
    return 10 * np.log10(max(E, 1e-9) / max(E - red, 1e-9))


def fit_maps(R, Cp, Vok):
    a, b = G(R, 2.0), G(Cp, 2.0)
    w = Vok.astype(np.float32)
    k = (48, 48)
    sw = cv2.boxFilter(w, -1, k)
    sa = cv2.boxFilter(w * a, -1, k); sb = cv2.boxFilter(w * b, -1, k)
    saa = cv2.boxFilter(w * a * a, -1, k); sab = cv2.boxFilter(w * a * b, -1, k)
    ma, mb = sa / np.maximum(sw, 1e-3), sb / np.maximum(sw, 1e-3)
    var = saa / np.maximum(sw, 1e-3) - ma * ma
    cov = sab / np.maximum(sw, 1e-3) - ma * mb
    g = np.where(var > 25.0, cov / np.maximum(var, 1e-3), 1.0)
    g = np.clip(g, 0.8, 1.25)
    o = mb - g * ma
    g = np.where(sw < 100, 1.0, g)
    o = np.where(sw < 100, 0.0, o)
    return G(g.astype(np.float32), 8.0), G(o.astype(np.float32), 8.0)


def fb_valid(F, Gf, thr=1.0):
    back = bilinear(Gf, F)
    return np.sqrt(((F + back) ** 2).sum(-1)) < thr


DB = {"1-3": (1, 3), "4-16": (4, 16), "17-47": (17, 47)}


def dbin(t):
    return next(k for k, (a, b) in DB.items() if a <= t <= b)


def study(case, vec_dir, M, C, log=print):
    W, H, types = case["w"], case["h"], case["types"]
    N = len(M)
    fl = kl.FlowSet(vec_dir, H, W)
    pair = fl.pair

    def compose(t, ref):
        step = -1 if ref < t else 1
        Fr = pair(t, t + step); cur = t + step
        while cur != ref:
            Fr = Fr + bilinear(pair(cur, cur + step), Fr); cur += step
        return Fr

    acc, valid_acc, swap_rows, band_rows = {}, {}, [], []

    def add(key, red, E, nb):
        a = acc.setdefault(key, [0.0, 0.0, 0])
        a[0] += red; a[1] += E; a[2] += nb

    anchors = [t for t in range(N) if types[t] in "IP"]
    segments = list(zip(anchors[:-1], anchors[1:])) + [(anchors[-1], None)]
    anchor_maps = {0: dict(g=np.ones((H, W), np.float32), o=np.zeros((H, W), np.float32), V=np.ones((H, W), bool))}
    Fi_at = {0: np.zeros((H, W, 2), np.float32)}
    Gi_at = {0: np.zeros((H, W, 2), np.float32)}
    I0 = C[0]
    T0 = time.time()
    for (a, b) in segments:
        end = b if b is not None else N - 1
        Fchain, Gchain = {}, {}
        Fcur, Gcur = Fi_at[a], Gi_at[a]
        for t in range(a + 1, end + 1):
            pb, pf = pair(t, t - 1), pair(t - 1, t)
            Fnew = pb + bilinear(Fcur, pb)
            Gnew = Gcur + bilinear(pf, Gcur)
            Fchain[t], Gchain[t] = Fnew, Gnew
            Fcur, Gcur = Fnew, Gnew
        if b is not None:
            Fi_at[b], Gi_at[b] = Fchain[b], Gchain[b]
            R = warp(I0, Fchain[b])
            Cp = C[b]
            fbv = fb_valid(Fchain[b], Gchain[b])
            d0 = G(Cp, 2.0) - G(R, 2.0)
            sig = 1.4826 * np.median(np.abs(d0[::4, ::4] - np.median(d0[::4, ::4])))
            tn = max(4.0, 3 * sig)
            ok0 = fbv & (np.abs(d0) < max(40.0, 6 * sig))
            g, o = fit_maps(R, Cp, ok0)
            d1 = G(Cp, 2.0) - G(g * R + o, 2.0)
            anchor_maps[b] = dict(g=g, o=o, V=fbv & (np.abs(d1) < tn), tn=tn)
            del R
        for t in range(a + 1, end + 1):
            if types[t] != "B":
                continue
            dbk = dbin(t)
            m, c = M[t], C[t]
            hm, hc = hb(m), hb(c)
            lm, lc = m - hm, c - hc
            e_hb, e_lo = hm - hc, lm - lc
            cl_, _ = kl.classes(m, kl.block_motion(pair(t, t - 1)))
            cl = dict(cl_)
            F = Fchain[t]
            R = warp(I0, F)
            hr = hb(R); lr = R - hr
            fbv = fb_valid(F, Gchain[t])
            Cb, Rb = G(c, 2.0), G(R, 2.0)
            VA = fbv & (np.abs(Cb - Rb) < 12.0)
            Va = anchor_maps[a]; Vn = anchor_maps.get(b)
            if a == 0:
                ga, oa, Vpa = Va["g"], Va["o"], Va["V"]
            else:
                Fta = pair(t, t - 1); cur = t - 1
                while cur != a:
                    Fta = Fta + bilinear(pair(cur, cur - 1), Fta); cur -= 1
                ga = bilinear(np.stack([Va["g"], Va["o"]], -1), Fta); oa = ga[..., 1]; ga = ga[..., 0]
                Vpa = bilinear(Va["V"].astype(np.float32), Fta) > 0.99
            if Vn is not None:
                Ftb = pair(t, t + 1); cur = t + 1
                while cur != b:
                    Ftb = Ftb + bilinear(pair(cur, cur + 1), Ftb); cur += 1
                gn = bilinear(np.stack([Vn["g"], Vn["o"]], -1), Ftb)
                Vpn = bilinear(Vn["V"].astype(np.float32), Ftb) > 0.99
                w = (t - a) / float(b - a)
                gB = (1 - w) * ga + w * gn[..., 0]; oB = (1 - w) * oa + w * gn[..., 1]
                VB = Vpa & Vpn
            else:
                gB, oB, VB = ga, oa, Vpa
            VBn = VB.copy()
            VB = VB & fbv
            Rc = gB * R + oB
            hrc = hb(Rc); lrc = Rc - hrc
            VB = VB & (np.abs(Cb - G(Rc, 2.0)) < 12.0)
            pcands_hb, pcands_lo = [], []
            for ref in (a, b):
                if ref is None or ref == 0:
                    continue
                rp = warp(C[ref], compose(t, ref))
                hp = hb(rp)
                pcands_hb.append(hp - hc); pcands_lo.append((rp - hp) - lc)
            sets = {
                "I_raw": (None, [hr - hc], [lr - lc]),
                "I_chainA_valid": (VA.astype(np.float32), [hr - hc], [lr - lc]),
                "I_chainB_valid": (VB.astype(np.float32), [hrc - hc], [lrc - lc]),
                "I_chainB_noveto": (VBn.astype(np.float32), [hrc - hc], [lrc - lc]),
                "P_nearest": (None, pcands_hb, pcands_lo),
            }
            for var, (mk, dh, dl) in sets.items():
                if not dh:
                    continue
                for band, e, ds in (("hb", e_hb, dh), ("base", e_lo, dl)):
                    red, E = red_blocks(e, ds, mk)
                    for cn, cm in cl.items():
                        add((var, band, cn, dbk), float(red[cm].sum()), float(E[cm].sum()), int(cm.sum()))
                if mk is not None:
                    vb = bsum(mk)
                    for cn, cm in cl.items():
                        x = valid_acc.setdefault((var, cn, dbk), [0.0, 0.0])
                        x[0] += float(vb[cm].sum()); x[1] += float(cm.sum()) * BLK * BLK
            bb = bsum((G(c, 2.0) - G(c, 10.0)) ** 2) / (BLK * BLK)
            cl["detected_band"] = cl["static"] & (cl["smooth"] | cl["dark<5nit"] | cl["dark5-50nit"]) & (bb > 0.25)
            for scn in ("static_smooth", "static&dark<50nit", "detected_band"):
                ss = cl[scn]
                if ss.any():
                    pm = kl.px_mask(ss, H, W)
                    pmv = pm * VA
                    sw = c - G(c, 4.0) + G(R, 4.0)
                    swv = np.where(pmv > 0, sw, c)
                    n = max(pmv.sum(), 1)
                    swap_rows.append(dict(cls=scn, t=t, dbin=dbk, band_before=mt.band_err(m, c, pmv),
                                          band_after=mt.band_err(m, swv, pmv),
                                          mse_before=float(((m - c) ** 2 * pmv).sum() / n),
                                          mse_after=float(((m - swv) ** 2 * pmv).sum() / n),
                                          n=float(pmv.sum()), frac_valid=float(pmv.sum() / max(pm.sum(), 1))))
            log("t=%d done %.0fs" % (t, time.time() - T0))
        for t in list(Fchain):
            if t != b:
                del Fchain[t]
        Gchain.clear()
    for t in range(1, N):
        m, c = M[t], C[t]
        cl_, _ = kl.classes(m, kl.block_motion(pair(t, t - 1)))
        ss = cl_["static_smooth"]
        if ss.any():
            pm = kl.px_mask(ss, H, W)
            band_rows.append(dict(t=t, type=types[t], band=mt.band_err(m, c, pm),
                                  psnr=float(kl.psnr(float((((m - c) ** 2) * pm).sum()), pm.sum())), area=float(ss.mean())))
    return dict(acc={"|".join(k): v for k, v in acc.items()}, valid={"|".join(k): v for k, v in valid_acc.items()},
                swap_rows=swap_rows, band_rows=band_rows)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--case", required=True)
    ap.add_argument("--data", required=True)
    ap.add_argument("--vec", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--frames", type=int, default=0)
    a = ap.parse_args(argv)
    case = kl.load_case(a.case, a.data)
    n = a.frames or case["frames"]
    M = kl.read_luma(case["master"], case["w"], case["h"], 0, n)
    C = kl.read_luma(case["coded"], case["w"], case["h"], 0, n)
    res = study(case, a.vec, M, C, log=lambda s: print(s, flush=True))
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    json.dump(res, open(a.out, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
