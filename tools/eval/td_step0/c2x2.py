# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Chroma 2x2 report (owner 2026-11-28): TD chroma recovery x the slot-95 chroma upscale, additive or synergistic?

Run: python -I c2x2.py <run> <stream_id> [--names off=Off,td=P0_prod+chroma+ctr+c2x2,orc=OR_true_ungated+c2x2,
                                              offbox=Off+box444+ctr+c2x2,tdbox=P0_prod+box444+ctr+c2x2]
Reads chroma2x2.exe's per-cell statistics (<run>\\<stream>\\c2x2\\*.c2x2.f32; layout in chroma2x2.cpp) and the stream's
region classes (classes.u8, defocus.u8). Error power = mean squared chroma error (Cb and Cr, 10-bit codes) against the
genuine 4:4:4 truth at full luma resolution. Four cells per 2x2: neither / TD only / upscaler only / both.
Interaction (owner's form, in error power): I = (E_both - E_neither) - [(E_td - E_neither) + (E_up - E_neither)]
  = E_both - E_td - E_up + E_neither.  I < 0: synergistic (both together remove more error than the two alone);
  I > 0: sub-additive; |I| below 10 % of the two single reductions: additive.
Classes: the Step-0 region classes plus fine_colour = cells whose truth chroma the coded 4:2:0 grid cannot carry: the
perfect-grid base path (master 4:2:0 + Catmull-Rom) leaves >= 1 code RMS of chroma error there.
Flicker: 0.5-4 Hz energy of the per-cell mean chroma error over the window frames, as a ratio to 'neither' (P5 form).
Faithfulness: worsened cells (cell error > 1.1 x 'neither' where 'neither' >= 1 code^2 per sample), HF energy of the output
vs the truth's (no colour detail beyond the truth), samples outside the 10-bit video range vs the truth (BTB / WTW kept)."""
import json
import math
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from report import RUNS, STREAMS  # noqa: E402

CLASSES = ["all", "dark", "flat", "texture", "edge", "chroma_edge", "moving", "fine_colour", "defocus"]
DEFAULT_NAMES = dict(off="Off+c2x2", td="P0_prod+chroma+ctr+c2x2", orc="OR_true_ungated+c2x2",
                     offbox="Off+box444+ctr+c2x2", tdbox="P0_prod+box444+ctr+c2x2")


def load(path, ncells, k):
    a = np.fromfile(path, np.float32)
    nf = a.size // (ncells * k)
    return a[: nf * ncells * k].reshape(nf, ncells, k).astype(np.float64)


def main():
    run, sid = sys.argv[1], sys.argv[2]
    names = dict(DEFAULT_NAMES)
    if "--names" in sys.argv:
        for kv in sys.argv[sys.argv.index("--names") + 1].split(","):
            k, v = kv.split("=", 1)
            names[k] = v
    rd = os.path.join(RUNS, run, sid)
    cd = os.path.join(rd, "c2x2")
    lab = json.load(open(os.path.join(STREAMS, sid, "labels.json")))
    cfg = dict(l.strip().split("=", 1) for l in open(os.path.join(rd, "harness.cfg")) if "=" in l)
    W, H = int(cfg["width"]), int(cfg["height"])
    start, wl, fps = int(cfg["window_start"]), int(cfg["window_len"]), float(cfg["fps"])
    cw, ch = (W + 15) // 16, (H + 15) // 16
    nc = cw * ch
    npx = np.full((ch, cw), 256.0)
    if H % 16:
        npx[-1, :] = 16.0 * (H % 16)
    if W % 16:
        npx[:, -1] = 16.0 * (W % 16) * (npx[:, -1] / 256.0)
    npx = npx.reshape(-1)
    truth = load(os.path.join(cd, "truth.c2x2.f32"), nc, 4)
    nf = truth.shape[0]
    S = {}
    for f in os.listdir(cd):
        if f.endswith(".c2x2.f32") and f != "truth.c2x2.f32":
            S[f[: -len(".c2x2.f32")]] = load(os.path.join(cd, f), nc, 8)[:nf]
    nf = min([nf] + [v.shape[0] for v in S.values()])
    truth = truth[:nf]
    S = {k: v[:nf] for k, v in S.items()}
    # classes
    bits = lab["class_bits"]
    cls = np.fromfile(os.path.join(STREAMS, sid, "classes.u8"), np.uint8)
    cls = cls[: (cls.size // nc) * nc].reshape(-1, nc)[:nf]
    masks = {"all": np.ones((nf, nc), bool)}
    for c in ("dark", "flat", "texture", "edge", "chroma_edge", "moving"):
        masks[c] = (cls & bits[c]) > 0
    dpath = os.path.join(STREAMS, sid, "defocus.u8")
    if os.path.exists(dpath):
        d = np.fromfile(dpath, np.uint8)
        masks["defocus"] = d[: (d.size // nc) * nc].reshape(-1, nc)[:nf] > 0
    if "M.plain" in S:
        rms = np.sqrt((S["M.plain"][..., 0] + S["M.plain"][..., 1]) / (2.0 * npx[None, :]))
        masks["fine_colour"] = rms >= 1.0
    frames = lab["frames"]
    valley = np.array([not frames[start + i]["true_peak"] for i in range(nf)], bool)
    # steady state only (owner 11-28): skip the first --warmup window frames (default 8). The harness already decodes from
    # decode_from (role detector history) and runs the engine from engine_from; the window opens on a closed-GOP IDR whose
    # first frames are near-copies of it, so references are re-established there.
    warm = int(sys.argv[sys.argv.index("--warmup") + 1]) if "--warmup" in sys.argv else 8
    steady = np.arange(nf) >= warm
    # references per scored frame, by the harness's reference rules (prev peak within 8 back, next within 6 ahead, no cut)
    roles = {}
    rp = os.path.join(rd, "blind_roles.csv")
    if os.path.exists(rp):
        for i, line in enumerate(open(rp)):
            c = line.strip().split(",")
            if i and len(c) >= 2:
                roles[int(c[0])] = int(c[1])
    cuts = set()
    cp = os.path.join(rd, "cuts.csv")
    if os.path.exists(cp):
        for i, line in enumerate(open(cp)):
            c = line.strip().split(",")
            if i and len(c) >= 2 and c[1].strip() not in ("0", ""):
                cuts.add(int(c[0]))
    def refcount(t, pk):
        if pk(t):
            return -1                                   # a peak itself: not a TD target
        a = b = 0
        for j in range(t - 1, t - 9, -1):
            if j + 1 in cuts:
                break
            if pk(j):
                a = 1
                break
        for j in range(t + 1, t + 7):
            if j in cuts:
                break
            if pk(j):
                b = 1
                break
        return a + b
    blind_pk = lambda t: roles.get(t, 0) == 1
    true_pk = lambda t: 0 <= t < len(frames) and bool(frames[t]["true_peak"])
    kinfo = []
    for name, pk in (("TD at P0 (detector Peak roles)", blind_pk), ("TD oracle (true peaks)", true_pk)):
        ks = [refcount(start + i, pk) for i in range(nf) if steady[i]]
        tgt = [k for k in ks if k >= 0]
        kinfo.append("%s: %d target frames, K > 0 on %d (two-sided %d, one-sided %d), K = 0 on %d; %d peak frames passed through" % (
            name, len(tgt), sum(1 for k in tgt if k > 0), sum(1 for k in tgt if k == 2), sum(1 for k in tgt if k == 1),
            sum(1 for k in tgt if k == 0), sum(1 for k in ks if k < 0)))
    valley = valley & steady

    def E(key, m, sel):
        a = S[key][sel]
        mm = m[sel]
        n = (npx[None, :] * 2.0 * mm).sum()
        return float(((a[..., 0] + a[..., 1]) * mm).sum() / max(n, 1.0))

    def psnr(e):
        return 10.0 * math.log10(1023.0 ** 2 / max(e, 1e-12))

    def flicker(key, ref, sel):
        def band(a):
            x = a[sel][..., 2:4]                      # per-cell mean error Cb, Cr over frames
            x = x - x.mean(axis=0, keepdims=True)
            T = x.shape[0]
            F = np.fft.rfft(x, axis=0)
            f = np.arange(F.shape[0]) * fps / T
            b = (f >= 0.5) & (f <= 4.0)
            return float((np.abs(F[b]) ** 2).sum() / (T * T))
        r = band(S[ref])
        return band(S[key]) / r if r > 0 else float("nan")

    def worsened(key, ref, m, sel):
        a, r = S[key][sel], S[ref][sel]
        ea, er = (a[..., 0] + a[..., 1]) / (2 * npx), (r[..., 0] + r[..., 1]) / (2 * npx)
        ok = m[sel] & (er >= 1.0)
        return float(((ea > 1.1 * er) & ok).sum() / max(ok.sum(), 1))

    def hf(key, m, sel):
        return float((S[key][sel][..., 4] * m[sel]).sum() / max((truth[sel][..., 0] * m[sel]).sum(), 1e-12))

    out = []
    out.append("## Chroma 2x2: %s / %s, window %d-%d (%d frames, %d true valleys); error power vs the genuine 4:4:4 truth" % (
        run, sid, start, start + nf - 1, nf, int(valley.sum())))
    out.append("class shares: " + ", ".join("%s %.0f%%" % (c, 100.0 * masks[c].mean()) for c in CLASSES if c in masks))
    out.append("steady state: the first %d window frames (%d-%d) are excluded as warm-up; scored %d frames, %d of them true valleys" % (
        warm, start, start + warm - 1, int(steady.sum()), int(valley.sum())))
    out.extend("references on the scored frames - " + k for k in kinfo)
    grids = []
    o, t, q = names["off"], names["td"], names["orc"]
    if all(k in S for k in (o + ".plain", o + ".cfl", t + ".plain", t + ".cfl")):
        grids.append(("direct 4:2:0, TD at the shipping point (P0)", o + ".plain", t + ".plain", o + ".cfl", t + ".cfl"))
    if all(k in S for k in (o + ".plain", o + ".cfl", q + ".plain", q + ".cfl")):
        grids.append(("direct 4:2:0, TD chroma ORACLE (perfect c), CfL guided by the oracle luma", o + ".plain", q + ".plain", o + ".cfl", q + ".cfl"))
        if q + ".cflr" in S:
            grids.append(("direct 4:2:0, TD chroma ORACLE, CfL guided by the RECEIVED luma", o + ".plain", q + ".plain", o + ".cfl", q + ".cflr"))
    if all(k in S for k in (o + ".plain", o + ".cfl", "M.plain", "M.cfl")):
        grids.append(("direct 4:2:0, perfect coded grid (the master's own 4:2:0 = TD's ceiling at the grid)", o + ".plain", "M.plain", o + ".cfl", "M.cfl"))
    ob, tb = names["offbox"], names["tdbox"]
    if all(k in S for k in (ob + ".deliv", tb + ".deliv", ob + ".cfl", tb + ".cfl")):
        grids.append(("set-top-box 4:4:4 delivery, P0 (neither = as delivered; upscaler = 2x2 re-base + CfL)", ob + ".deliv", tb + ".deliv", ob + ".cfl", tb + ".cfl"))
    if all(k in S for k in (ob + ".plain", tb + ".plain", ob + ".cfl", tb + ".cfl")):
        grids.append(("set-top-box 4:4:4 delivery, P0, after the re-base (neither = re-base + Catmull-Rom)", ob + ".plain", tb + ".plain", ob + ".cfl", tb + ".cfl"))
    for sel_name, sel in (("steady-state true valleys", valley), ("all steady-state frames", steady)):
        for title, kN, kT, kU, kB in grids:
            out.append("\n### %s - %s" % (title, sel_name))
            out.append("| class | PSNR neither | TD only | upscaler only | both | dE TD | dE upscaler | dE both | interaction I (% of dE TD + dE up) | verdict |")
            out.append("|---|---|---|---|---|---|---|---|---|---|")
            for c in CLASSES:
                if c not in masks or not masks[c][sel].any():
                    continue
                m = masks[c]
                eN, eT, eU, eB = E(kN, m, sel), E(kT, m, sel), E(kU, m, sel), E(kB, m, sel)
                dT, dU, dB = eN - eT, eN - eU, eN - eB
                inter = eB - eT - eU + eN
                base = abs(dT) + abs(dU)
                rel = 100.0 * inter / base if base > 0 else float("nan")
                verdict = "additive" if base > 0 and abs(inter) < 0.10 * base else ("synergistic" if inter < 0 else "sub-additive")
                out.append("| %s | %.2f | %.2f | %.2f | %.2f | %+.1f%% | %+.1f%% | %+.1f%% | %+.4f (%+.0f%%) | %s |" % (
                    c, psnr(eN), psnr(eT), psnr(eU), psnr(eB), 100 * dT / eN, 100 * dU / eN, 100 * dB / eN, inter, rel, verdict))
            out.append("faithfulness (all classes): flicker vs neither: TD %.3f, upscaler %.3f, both %.3f; worsened cells: TD %.1f%%, upscaler %.1f%%, both %.1f%%;"
                       " HF out / truth: neither %.3f, TD %.3f, upscaler %.3f, both %.3f (fine colour: %s)" % (
                           flicker(kT, kN, sel), flicker(kU, kN, sel), flicker(kB, kN, sel),
                           100 * worsened(kT, kN, masks["all"], sel), 100 * worsened(kU, kN, masks["all"], sel), 100 * worsened(kB, kN, masks["all"], sel),
                           hf(kN, masks["all"], sel), hf(kT, masks["all"], sel), hf(kU, masks["all"], sel), hf(kB, masks["all"], sel),
                           ", ".join("%s %.3f" % (k, hf(x, masks["fine_colour"], sel)) for k, x in (("neither", kN), ("both", kB))) if "fine_colour" in masks else "-"))
            oorT = float(truth[sel][..., 1].sum())
            out.append("video-range check (samples outside [64, 960], Cb + Cr): truth %.0f; neither %.0f, TD %.0f, upscaler %.0f, both %.0f" % (
                oorT, S[kN][sel][..., 6].sum(), S[kT][sel][..., 6].sum(), S[kU][sel][..., 6].sum(), S[kB][sel][..., 6].sum()))
    print("\n".join(out))


if __name__ == "__main__":
    main()
