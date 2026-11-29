# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""A5 (W6 fix round): the debander's before/after record on real footage (repair HIGH-1, OD 11-15 11:11) and the
evaluation of the provisional tier-Low deband_vp=auto default (OD 11-29 (2)).

  prep     decode one clip window into the bench's inputs (clean, probe A / B on the written frames, preroll luma) + job.txt
  metrics  per-arm picture metrics from the bench's outputs (VpDebanderHookTests A5DebandEvalBench) -> metrics.tsv / .md
  report   all clips' metrics -> one summary table (owner report input)

The bench (A5DebandBench.h) runs the real W6 debander. This tool only prepares material and scores it, reusing the
harness metrics: eval_metrics.probe_grain / grain_probe (two-seed probe: keep = rms(outA - outB) / rms(inA - inB),
"grain never averaged away"), eval_metrics.btb_wtw (BTB/WTW kept vs input), nr_metrics.banding (no-reference staircase
banding; outputs are rounded to the 10-bit signal first so a sub-code smooth ramp counts as smooth and a remaining
8-bit-size step still counts). NEW here only: the region classes of a real frame (flat / gradient / dark-flat /
texture / edges per 16-px block), because no existing tool classifies real frames into the repair-grain classes
(checked: eval_metrics, link_noise.class_masks, td_regional). Gates: >= 0.95 flat / gradient / dark-flat, >= 0.90
texture (principles/repair-grain.md 1; GrainSplitV3Tests); edges reported (owner decision D4 open).
Pixels stay in the scratch folder; only text results are kept with the reports. Python 3 + numpy + scipy, CPU.
"""
import argparse
import csv
import json
import math
import os
import subprocess
import sys

import numpy as np
from scipy import ndimage

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import eval_metrics as em  # noqa: E402
import nr_metrics as nr  # noqa: E402
import eval_io as eio  # noqa: E402

FFMPEG = os.environ.get("VP_EVAL_FFMPEG") or eio.DEFAULT_FFMPEG   # the harness default (eval_io)
BD = 10
PROBE_RMS = 2.0          # probe grain, 10-bit codes RMS: film-like (0.7 px), the 1-3 code range of real grain
PROBE_SEEDS = (101, 202)  # the seeds the harness tools use (cr_grainsafe_eval, adaptive_mosquito)
B = 16                    # region block
ARMS = ["W1low", "L0low", "L1low", "L2low", "W1mid", "L0mid", "L1mid", "L2mid", "LP", "LPL2low"]
GATES = {"flat": 0.95, "gradient": 0.95, "darkflat": 0.95, "texture": 0.90}
CLASSES = ["flat", "gradient", "darkflat", "texture", "edges"]


# ------------------------------------------------------------------------------------------------ prep
def decode(src, ss, frames, w, h, fps_filter=None):
    """yuv422p10le frames scaled to width w and padded to w x h (black bars), as the harness's LoadClipV210
    (RendererCaptureHarnessTests.cpp:5911: scale=W:-2, pad, format)."""
    vf = "scale=%d:-2,pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black,format=yuv422p10le" % (w, w, h)
    if fps_filter:
        vf = fps_filter + "," + vf
    cmd = [FFMPEG, "-hide_banner", "-loglevel", "error", "-ss", "%.6f" % max(ss, 0.0), "-i", src, "-frames:v", str(frames),
           "-vf", vf, "-an", "-sn", "-f", "rawvideo", "-pix_fmt", "yuv422p10le", "-"]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise RuntimeError("ffmpeg failed: " + r.stderr.decode("utf8", "replace")[-400:])
    fb = w * h * 2 * 2
    n = len(r.stdout) // fb
    if n < frames:
        raise RuntimeError("decoded %d of %d frames from %s" % (n, frames, src))
    return r.stdout[:n * fb], n


def split_frame(buf, w, h):
    a = np.frombuffer(buf, dtype="<u2")
    y = a[:w * h].reshape(h, w)
    cb = a[w * h:w * h + (w // 2) * h].reshape(h, w // 2)
    cr = a[w * h + (w // 2) * h:].reshape(h, w // 2)
    return y, cb, cr


def probe(shape, seed, t):
    """eval_metrics.probe_grain (film-like 0.7 px), rescaled to PROBE_RMS codes."""
    g = em.probe_grain(shape, seed, t, BD)
    return g * (PROBE_RMS / max(float(np.sqrt(np.mean(g * g))), 1e-12))


def quant(x):
    # 10-bit v210 legal range 4..1019 (0-3 and 1020-1023 are reserved on the link)
    return np.clip(np.rint(x), 4, 1019).astype("<u2")


def cmd_prep(a):
    w, h = map(int, a.raster.lower().split("x"))
    os.makedirs(a.out, exist_ok=True)
    fb = w * h * 4
    clean, n = decode(a.src, a.ss, a.frames, w, h)
    clean = np.clip(np.frombuffer(clean, "<u2"), 4, 1019).astype("<u2").tobytes()   # v210 carries 4..1019 only
    open(os.path.join(a.out, "clean.yuv"), "wb").write(clean)
    written = sorted(int(v) for v in a.written.split(","))
    with open(os.path.join(a.out, "probeA.yuv"), "wb") as fa, open(os.path.join(a.out, "probeB.yuv"), "wb") as fbb:
        for k, i in enumerate(written):
            y, cb, cr = split_frame(clean[i * fb:(i + 1) * fb], w, h)
            for f, seed in ((fa, PROBE_SEEDS[0]), (fbb, PROBE_SEEDS[1])):
                yy = quant(y + probe(y.shape, seed, k))
                cbb = quant(cb + probe(cb.shape, seed + 7, k))
                crr = quant(cr + probe(cr.shape, seed + 13, k))
                f.write(yy.tobytes() + cbb.tobytes() + crr.tobytes())
    pre_n = int(a.preroll)
    step = 0.5
    pss = a.ss - pre_n * step
    if pre_n > 0 and pss >= 0:
        pre, pn = decode(a.src, pss, pre_n, w, h, fps_filter="fps=%g" % (1.0 / step))
        with open(os.path.join(a.out, "preroll.y"), "wb") as f:
            for i in range(pn):
                f.write(np.clip(np.frombuffer(pre[i * fb:i * fb + w * h * 2], "<u2"), 4, 1019).astype("<u2").tobytes())
    else:
        pn = 0
        open(os.path.join(a.out, "preroll.y"), "wb").close()
    with open(os.path.join(a.out, "job.txt"), "w", encoding="ascii", newline="\n") as f:
        f.write("clip %s\ndir %s\nwidth %d\nheight %d\nframes %d\ntimed_from %d\nwritten %s\npreroll_frames %d\npreroll_step %g\nfps %g\ntransfer %s\n"
                % (a.clip, os.path.abspath(a.out), w, h, n, a.timed_from, " ".join(map(str, written)), pn, step, a.fps, a.transfer))
    meta = dict(clip=a.clip, src=a.src, ss=a.ss, raster=a.raster, frames=n, written=written, preroll=pn, fps=a.fps,
                probe_rms_codes=PROBE_RMS, probe_seeds=PROBE_SEEDS, why=a.why)
    json.dump(meta, open(os.path.join(a.out, "prep.json"), "w"), indent=1)
    print("prep ok", a.clip, n, "frames", os.path.join(a.out, "job.txt"))


# ------------------------------------------------------------------------------------------------ metrics
def region_classes(y):
    """Per 16-px block of the CLEAN input luma (codes): one of CLASSES or 'bars' (excluded), as a per-pixel label map.
    lp = G(sigma 2) (eval_metrics.GRAIN_SIGMA); mean / peak, mean |grad lp| / peak per px, structure-tensor coherence of lp.
      bars      block std < 0.5 code and mean < 70 (letterbox / pillarbox black)
      edges     > 25 % of the block in eval_metrics.near_edge_zone or its edge core (Sobel/8 > 6 % of peak per px)
      darkflat  grad <= 0.4 % peak/px (GRAIN_MAX_GRADIENT) and mean < 20 % (GRAIN_MID low)
      flat      grad <= 0.4 % peak/px, mean >= 20 %
      gradient  0.4 % < grad <= 3 % peak/px and coherence >= 0.5 (GrainPreserve::kSplitCoherenceLo)
      texture   any other picture block (incoherent or steeper structure)"""
    pk = em.peak(BD)
    yf = y.astype(np.float64)
    lp = ndimage.gaussian_filter(yf, em.GRAIN_SIGMA, mode="nearest")
    gy, gx = np.gradient(lp)
    zone, _ = em.near_edge_zone(yf, BD)
    g8 = np.hypot(ndimage.sobel(lp, 0, mode="nearest"), ndimage.sobel(lp, 1, mode="nearest")) / 8.0
    core = g8 > em.EDGE_GRAD * pk
    edgey = zone | core
    h, w = y.shape
    gh, gw = -(-h // B), -(-w // B)
    lab = np.empty((gh, gw), dtype=object)
    for by in range(gh):
        for bx in range(gw):
            s = (slice(by * B, min(h, by * B + B)), slice(bx * B, min(w, bx * B + B)))
            blk = yf[s]
            if blk.std() < 0.5 and blk.mean() < 70:
                lab[by, bx] = "bars"
                continue
            if edgey[s].mean() > 0.25:
                lab[by, bx] = "edges"
                continue
            mean = lp[s].mean() / pk
            gxx, gyy = gx[s], gy[s]
            grad = np.hypot(gxx, gyy).mean() / pk
            jxx, jyy, jxy = (gxx * gxx).mean(), (gyy * gyy).mean(), (gxx * gyy).mean()
            coh = math.sqrt((jxx - jyy) ** 2 + 4 * jxy * jxy) / (jxx + jyy + 1e-12)
            if grad <= em.GRAIN_MAX_GRADIENT:
                lab[by, bx] = "darkflat" if mean < em.GRAIN_MID[0] else "flat"
            elif grad <= 0.03 and coh >= 0.5:
                lab[by, bx] = "gradient"
            else:
                lab[by, bx] = "texture"
    full = np.repeat(np.repeat(lab, B, 0), B, 1)[:h, :w]
    return {c: (full == c) for c in CLASSES + ["bars"]}


def read_out(path, w, h, yfmt, uvfmt):
    raw = open(path, "rb").read()
    def plane(off, n, fmt):
        if fmt == "u16":
            return np.frombuffer(raw, "<u2", n, off).astype(np.float64) / 64.0, off + 2 * n
        return np.frombuffer(raw, "<f4", n, off).astype(np.float64), off + 4 * n
    y, off = plane(0, w * h, yfmt)
    y = y.reshape(h, w)
    if uvfmt == "none":
        return y, None, None
    uv, _ = plane(off, (w // 2) * h * 2, uvfmt)
    uv = uv.reshape(h, w // 2, 2)
    return y, uv[..., 0], uv[..., 1]


def banding10(y):
    """nr_metrics.banding on the output rounded to the 10-bit signal."""
    q = np.clip(np.rint(y), 0, 1023)
    return nr.banding(nr.to_u8(q, BD), BD)[0]


def cmd_metrics(a):
    d = a.dir
    job = dict(l.split(None, 1) for l in open(os.path.join(d, "job.txt")) if l.strip())
    w, h = int(job["width"]), int(job["height"])
    written = [int(v) for v in job["written"].split()]
    fb = w * h * 4
    clean = open(os.path.join(d, "clean.yuv"), "rb").read()
    pa = open(os.path.join(d, "probeA.yuv"), "rb").read()
    pb = open(os.path.join(d, "probeB.yuv"), "rb").read()
    outs = {}
    for r in csv.DictReader(open(os.path.join(d, "outputs.tsv")), delimiter="\t"):
        outs[(r["arm"], r["input"], int(r["frame"]))] = r
    runs = list(csv.DictReader(open(os.path.join(d, "runs.tsv")), delimiter="\t"))
    rows = []

    def get(arm, inp, i, k):
        r = outs.get((arm, inp, i))
        if r is None:   # idle arm = the input itself
            src = {"clean": clean, "A": pa, "B": pb}[inp]
            off = (i if inp == "clean" else k) * fb
            y, cb, cr = split_frame(src[off:off + fb], w, h)
            return y.astype(np.float64), cb.astype(np.float64), cr.astype(np.float64), True
        y, cb, cr = read_out(os.path.join(d, "out", r["file"]), w, h, r["y_format"], r["uv_format"])
        return y, cb, cr, False

    # classes per written frame (clean input), chroma masks = luma masks at even columns (4:2:2)
    cls = {}
    ins = {}
    for k, i in enumerate(written):
        y, cb, cr = split_frame(clean[i * fb:(i + 1) * fb], w, h)
        cls[i] = region_classes(y)
        A = [p.astype(np.float64) for p in split_frame(pa[k * fb:(k + 1) * fb], w, h)]
        Bq = [p.astype(np.float64) for p in split_frame(pb[k * fb:(k + 1) * fb], w, h)]
        ins[i] = (A, Bq)
    for arm in ARMS:
        per = {}
        for plane_i, pname in enumerate(("Y", "Cb", "Cr")):
            din, dout, masks = [], [], {c: [] for c in CLASSES}
            frame_keep = {c: [] for c in CLASSES}
            for k, i in enumerate(written):
                oa = get(arm, "A", i, k)
                ob = get(arm, "B", i, k)
                A, Bq = ins[i]
                di = A[plane_i] - Bq[plane_i]
                do = oa[plane_i] - ob[plane_i]
                din.append(di)
                dout.append(do)
                for c in CLASSES:
                    m = cls[i][c] if plane_i == 0 else cls[i][c][:, ::2]
                    masks[c].append(m)
                    g = em.grain_probe(di[None], do[None], [m])
                    if g is not None:
                        frame_keep[c].append(g["keep"])
            for c in CLASSES:
                if not any(m.any() for m in masks[c]):
                    per[(pname, c)] = (None, None, None, 0)
                    continue
                g = em.grain_probe(np.stack(din), np.stack(dout), masks[c])
                share = float(np.mean([m.mean() for m in masks[c]]))
                per[(pname, c)] = (g["keep"], min(frame_keep[c]) if frame_keep[c] else None, g["lag1"], share)
        # BTB / WTW kept vs input (probe A: the probe pushes dark pixels below black)
        btb = []
        for k, i in enumerate(written):
            oa = get(arm, "A", i, k)
            A, _ = ins[i]
            r = em.btb_wtw(A[0], oa[0], BD, "luma")
            btb.append(r)
        def kept(key):
            v = [r[key] for r in btb if r and r[key] is not None]
            return min(v) if v else None
        # banding: clean written frames + the banding stream (timed frames)
        band = []
        for i in written:
            band.append(banding10(get(arm, "clean", i, 0)[0]))
        for (arm2, inp, i), r in outs.items():
            if arm2 == arm and inp == "clean" and r["uv_format"] == "none":
                band.append(banding10(read_out(os.path.join(d, "out", r["file"]), w, h, r["y_format"], "none")[0]))
        ms1 = [float(r["ms_first"]) for r in runs if r["arm"] == arm and r["input"] == "clean" and float(r["ms_first"]) >= 0]
        ms2 = [float(r["ms_second"]) for r in runs if r["arm"] == arm and r["input"] == "clean" and float(r["ms_second"]) >= 0]
        idle = [int(r["idle"]) for r in runs if r["arm"] == arm and r["input"] == "clean"]
        for (pname, c), (keep, worst, lag, share) in sorted(per.items()):
            gate = GATES.get(c)
            flag = "NA" if keep is None else ("INFO" if gate is None else ("PASS" if keep >= gate else "FAIL"))
            rows.append(dict(clip=job["clip"].strip(), arm=arm, plane=pname, cls=c, share=share, keep=keep, worst=worst, lag1=lag,
                             gate=gate, flag=flag))
        rows.append(dict(clip=job["clip"].strip(), arm=arm, plane="Y", cls="_summary", share=None,
                         keep=None, worst=None, lag1=None, gate=None,
                         flag="band_mean=%s band_worst=%s btb_kept=%s wtw_kept=%s idle=%d/%d ms_median=%s ms_second_median=%s" % (
                             fmt(np.mean(band) if band else None), fmt(max(band) if band else None), fmt(kept("btb_kept")), fmt(kept("wtw_kept")),
                             sum(idle), len(idle), fmt(np.median(ms1) if ms1 else None), fmt(np.median(ms2) if ms2 else None))))
    # Run C2 (owner 11-29): on the frames where VP's auto debander is idle, LP-only banding vs Low=auto (= the input)
    idle_frames = sorted({int(r["frame"]) for r in runs if r["arm"] == "L2low" and r["input"] == "clean" and r["idle"] == "1"})
    c2_lp, c2_auto = [], []
    for i in idle_frames:
        r = outs.get(("LP", "clean", i))
        if r is None:
            continue
        c2_lp.append(banding10(read_out(os.path.join(d, "out", r["file"]), w, h, r["y_format"], "none" if r["uv_format"] == "none" else r["uv_format"])[0]))
        y, _, _ = split_frame(clean[i * fb:(i + 1) * fb], w, h)
        c2_auto.append(banding10(y.astype(np.float64)))
    rows.append(dict(clip=job["clip"].strip(), arm="C2", plane="Y", cls="_idle", share=None, keep=None, worst=None, lag1=None, gate=None,
                     flag="idle_frames=%d of %d timed; band LP-only mean=%s worst=%s; band Low=auto(idle: no deband) mean=%s worst=%s" % (
                         len(idle_frames), len({int(r['frame']) for r in runs if r['arm'] == 'L2low' and r['input'] == 'clean'}),
                         fmt(np.mean(c2_lp) if c2_lp else None), fmt(max(c2_lp) if c2_lp else None),
                         fmt(np.mean(c2_auto) if c2_auto else None), fmt(max(c2_auto) if c2_auto else None))))
    # L0 vs W1 (lead condition (1)): output differences on the written clean frames, interior vs edge band
    for lvl in ("low", "mid"):
        mx_in = mx_e = 0.0
        s_in = s_e = 0.0
        n_in = n_e = 0
        for i in written:
            a0 = get("L0" + lvl, "clean", i, 0)
            a1 = get("W1" + lvl, "clean", i, 0)
            for p in range(3):
                dd = np.abs(a0[p] - a1[p])
                band = 48 if p == 0 else 24
                e = np.zeros(dd.shape, bool)
                e[:48, :] = e[-48:, :] = True
                e[:, :band] = e[:, -band:] = True
                mx_in = max(mx_in, float(dd[~e].max())); s_in += float(dd[~e].sum()); n_in += int((~e).sum())
                mx_e = max(mx_e, float(dd[e].max())); s_e += float(dd[e].sum()); n_e += int(e.sum())
        rows.append(dict(clip=job["clip"].strip(), arm="L0vsW1" + lvl, plane="YCbCr", cls="_diff", share=None, keep=None, worst=None, lag1=None,
                         gate=None, flag="interior max %.5f mean %.7f codes; edge band max %.5f mean %.7f codes" % (
                             mx_in, s_in / max(n_in, 1), mx_e, s_e / max(n_e, 1))))
    cols = ["clip", "arm", "plane", "cls", "share", "keep", "worst", "lag1", "gate", "flag"]
    with open(os.path.join(d, "metrics.tsv"), "w", newline="", encoding="utf8") as f:
        wr = csv.DictWriter(f, cols, delimiter="\t")
        wr.writeheader()
        for r in rows:
            wr.writerow({k: fmt(v) if isinstance(v, float) else v for k, v in r.items()})
    print("metrics ok", os.path.join(d, "metrics.tsv"), len(rows), "rows")


def fmt(v):
    if v is None:
        return "NA"
    if isinstance(v, (float, np.floating)):
        return "%.4f" % float(v)
    return str(v)


def cmd_report(a):
    rows = []
    for d in a.dirs:
        p = os.path.join(d, "metrics.tsv")
        if os.path.exists(p):
            rows += list(csv.DictReader(open(p, encoding="utf8"), delimiter="\t"))
    with open(a.out, "w", encoding="utf8", newline="\n") as f:
        f.write("| clip | arm | plane | class | share | keep | worst frame | lag1 | gate | flag |\n|---|---|---|---|---|---|---|---|---|---|\n")
        for r in rows:
            f.write("| %s |\n" % " | ".join(r[k] for k in ["clip", "arm", "plane", "cls", "share", "keep", "worst", "lag1", "gate", "flag"]))
    print("report ok", a.out, len(rows))


def main(argv=None):
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("prep")
    p.add_argument("--clip", required=True)
    p.add_argument("--src", required=True)
    p.add_argument("--ss", type=float, required=True)
    p.add_argument("--raster", default="1920x1080")
    p.add_argument("--frames", type=int, default=48)
    p.add_argument("--timed-from", type=int, default=16)
    p.add_argument("--written", default="44,45,46")
    p.add_argument("--preroll", type=int, default=20)
    p.add_argument("--fps", type=float, default=24.0)
    p.add_argument("--why", default="")
    p.add_argument("--transfer", default="sdr", choices=["sdr", "pq"])
    p.add_argument("--out", required=True)
    m = sub.add_parser("metrics")
    m.add_argument("--dir", required=True)
    r = sub.add_parser("report")
    r.add_argument("--out", required=True)
    r.add_argument("dirs", nargs="+")
    a = ap.parse_args(argv)
    {"prep": cmd_prep, "metrics": cmd_metrics, "report": cmd_report}[a.cmd](a)


if __name__ == "__main__":
    main()
