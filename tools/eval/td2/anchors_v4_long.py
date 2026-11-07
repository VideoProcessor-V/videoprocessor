# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Long-clip rows for the anchor study (v4). Streaming-like encodes (keyint 2 s, closed GOP, bframes 4, b-pyramid) of >= 60 s
segments of the D:\\testclips sources with x265, x264 and SVT-AV1; structural truth (I / P / R=ref-B / b) from the encoder; features
extracted through an ffmpeg DECODE PIPE (no decoded frames on disk). Only the mp4s (and the small feature / truth files) are kept.
  python -I tools/eval/td2/anchors_v4_long.py encode  [--dur 60] [--only id,id] [--tag long]
  python -I tools/eval/td2/anchors_v4_long.py extract [--workers 4] [--only ...] [--tag long]
Cases (id: source, window, geometry):
  tos24      : tos_24p_3min.mp4        1920x800   24 fps      x265 x264 av1   + scaled (x265 -> 3840x1600 Lanczos+unsharp)
  cosmos24   : cosmos_23976p_3min.mp4  1920x800   23.976 fps  x265 x264 av1
  mer30      : meridian_2997p_3min.mp4 1920x800   29.97 fps   x265 x264 av1   + scaled (x264 -> 3840x1600)
  mer60      : meridian_5994p_3min.mp4 1920x800   59.94 fps   x265 x264 av1
  mer4k      : meridian UHD source     3840x2160  29.97 fps (every 2nd frame of the 59.94p) x265 only
"""
import argparse
import json
import multiprocessing as mp
import os
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402
import anchors_v3 as a3  # noqa: E402
import anchors_v4_truth as tr  # noqa: E402

FFMPEG = tr.FFMPEG
STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")
ADIR = os.path.join(STUDY, "anchors", "v4")
LSUB = os.environ.get("TD2_LONG_SUB", "long")      # pilot runs use another sub-folder
TC = r"D:\testclips"
SRC = {
    "tos24": (TC + r"\variants\tos_24p_3min.mp4", 30.0, 24.0, 1920, 800, "tos", None),
    "cosmos24": (TC + r"\variants\cosmos_23976p_3min.mp4", 30.0, 24000 / 1001.0, 1920, 800, "cosmos", None),
    "mer30": (TC + r"\variants\meridian_2997p_3min.mp4", 30.0, 30000 / 1001.0, 1920, 800, "meridian", None),
    "mer60": (TC + r"\variants\meridian_5994p_3min.mp4", 30.0, 60000 / 1001.0, 1920, 800, "meridian", None),
    "mer4k": (TC + r"\meridian_src\Meridian_UHD4k5994_HDR_P3PQ.mp4", 100.0, 30000 / 1001.0, 3840, 2160, "meridian", "fps=30000/1001"),
}
KBPS = {(1920, 800): 3500, (3840, 2160): 12000}
CODECS = {"tos24": ("x265", "x264", "av1"), "cosmos24": ("x265", "x264", "av1"), "mer30": ("x265", "x264", "av1"),
          "mer60": ("x265", "x264", "av1"), "mer4k": ("x265",)}
SCALED = [("tos24", "x265"), ("mer30", "x264")]       # Apple-TV-like: decoded 800p encode -> 3840x1600


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)


def specs(dur):
    out = []
    for name, (path, start, fps, w, h, content, vf) in SRC.items():
        for codec in CODECS[name]:
            out.append(dict(id="%s_%s" % (name, codec), clip=name, codec=codec, family="native", group=content, content=content,
                            src=path, start=start, dur=dur, fps=fps, w=w, h=h, vf=vf, kbps=KBPS[(w, h)],
                            keyint=int(round(2 * fps)), preset="fast" if h >= 2160 else "medium"))
    for name, codec in SCALED:
        b = [s for s in out if s["id"] == "%s_%s" % (name, codec)][0]
        d = dict(b)
        d.update(id=b["id"] + "_up4k", family="scaled", src_case=b["id"], w=3840, h=1600)
        out.append(d)
    return out


def encode(s, force=False):
    d = os.path.join(ADIR, LSUB)
    os.makedirs(d, exist_ok=True)
    mp4 = os.path.join(d, s["id"] + ".mp4")
    tj = os.path.join(d, s["id"] + ".truth.json")
    if os.path.isfile(tj) and not force:
        return json.load(open(tj))
    n_expect = int(round(s["dur"] * s["fps"]))
    vf = [x for x in (s["vf"],) if x]
    base = [FFMPEG, "-hide_banner", "-y", "-ss", "%.3f" % s["start"], "-i", s["src"], "-t", "%.3f" % s["dur"]]
    if vf:
        base += ["-vf", ",".join(vf)]
    base += ["-frames:v", str(n_expect), "-fps_mode", "passthrough", "-pix_fmt", "yuv420p10le"]
    kb, g = s["kbps"], s["keyint"]
    if s["codec"] == "x265":
        csvp = s["id"] + ".csv"
        xp = ("keyint=%d:min-keyint=%d:open-gop=0:bframes=4:b-adapt=2:b-pyramid=1:aq-mode=2:bitrate=%d:vbv-maxrate=%d:"
              "vbv-bufsize=%d:csv=%s:csv-log-level=2:log-level=error" % (g, g, kb, int(kb * 1.5), kb * 2, csvp))
        r = run(base + ["-c:v", "libx265", "-preset", s["preset"], "-x265-params", xp, "-an", s["id"] + ".mp4"], cwd=d)
        cls, qp = tr.x265_struct(os.path.join(d, csvp))
    elif s["codec"] == "x264":
        r = run(base + ["-loglevel", "debug", "-c:v", "libx264", "-preset", "medium", "-b:v", "%dk" % kb, "-maxrate", "%dk" % int(kb * 1.5),
                        "-bufsize", "%dk" % (kb * 2), "-g", str(g), "-keyint_min", str(g),
                        "-x264-params", "bframes=4:b-adapt=2:b-pyramid=normal:open-gop=0", "-an", mp4])
        cls, qp = tr.x264_struct(r.stderr)
    else:
        r = run(base + ["-c:v", "libsvtav1", "-b:v", "%dk" % kb, "-g", str(g), "-svtav1-params", "lp=4", "-an", mp4])
        cls, qp = tr.av1_struct(mp4)
    if not os.path.isfile(mp4) or os.path.getsize(mp4) < 1000:
        raise RuntimeError("encode failed %s: %s" % (s["id"], r.stderr[-600:]))
    nd = nframes_decoded(mp4)
    if len(cls) != nd or "?" in cls:
        raise RuntimeError("truth/decode mismatch %s: %d classes (%d unknown) vs %d frames" % (s["id"], len(cls), cls.count("?"), nd))
    c = dict(s)
    c.update(frames=min(len(cls), nd), n_decoded=nd, cls=cls[:nd], qp=qp[:nd], kbps_actual=round(os.path.getsize(mp4) * 8 / 1000 / s["dur"]),
             mp4=mp4.replace("\\", "/"), cls_counts={k: cls.count(k) for k in "IPRb?"})
    json.dump(c, open(tj, "w"))
    print("encoded", s["id"], "frames", nd, "cls", c["cls_counts"], "kbps", c["kbps_actual"], flush=True)
    return c


def retruth_x265():
    """recompute x265 structural truth from the kept csv files (idempotent; covers truth.json written by an older parser)."""
    d = os.path.join(ADIR, LSUB)
    for s in specs(60):
        tj = os.path.join(d, s["id"] + ".truth.json")
        cp = os.path.join(d, s["id"] + ".csv")
        if s["family"] != "native" or s["codec"] != "x265" or not os.path.isfile(tj) or not os.path.isfile(cp):
            continue
        c = json.load(open(tj))
        cls, qp = tr.x265_struct(cp)
        if len(cls) != c["n_decoded"] or "?" in cls:
            raise RuntimeError("x265 truth mismatch " + s["id"])
        c.update(cls=cls, qp=qp, frames=c["n_decoded"], cls_counts={k: cls.count(k) for k in "IPRb?"})
        json.dump(c, open(tj, "w"))
        print("retruth", s["id"], c["cls_counts"], flush=True)


def nframes_decoded(mp4):
    r = run([tr.FFPROBE, "-v", "error", "-count_frames", "-select_streams", "v:0", "-show_entries", "stream=nb_read_frames",
             "-of", "csv=p=0", mp4])
    return int(r.stdout.strip().split(",")[0])


def decode_cmd(c):
    vf = ["scale=%d:%d:flags=lanczos" % (c["w"], c["h"]), "unsharp=lx=5:ly=5:la=0.6:cx=3:cy=3:ca=0.0"] if c["family"] == "scaled" else []
    vf.append("format=yuv420p10le")
    mp4 = c["mp4"] if c["family"] == "native" else os.path.join(ADIR, LSUB, c["src_case"] + ".mp4")
    return [FFMPEG, "-hide_banner", "-loglevel", "error", "-i", mp4, "-vf", ",".join(vf), "-fps_mode", "passthrough",
            "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-"]


def extract_one(c):
    out = os.path.join(ADIR, "feat" + ("" if LSUB == "long" else "_" + LSUB), c["id"] + ".npz")
    if os.path.isfile(out):
        return c["id"], 0.0
    t = time.time()
    os.makedirs(os.path.dirname(out), exist_ok=True)
    p = subprocess.Popen(decode_cmd(c), stdout=subprocess.PIPE, bufsize=1 << 24)
    try:
        F = a3.extract_v3(p.stdout, c["w"], c["h"], c["frames"], dedupe_tol=None)   # no dedupe: every truth frame stays scored
    finally:
        p.stdout.close()
        p.wait()
    av.save_feat(out, F)
    return c["id"], time.time() - t


def load_cases(only=()):
    d = os.path.join(ADIR, LSUB)
    cs = []
    for s in specs(60):
        tj = os.path.join(d, s["id"] + ".truth.json")
        if (os.path.isfile(tj) or s["family"] == "scaled") and (not only or s["id"] in only):
            c = json.load(open(tj)) if os.path.isfile(tj) else {}
            if s["family"] == "scaled":
                bj = os.path.join(d, s["src_case"] + ".truth.json")
                if not os.path.isfile(bj):
                    continue
                b = json.load(open(bj))
                c = dict(b)
                c.update(id=s["id"], family="scaled", src_case=s["src_case"], w=3840, h=1600)
            cs.append(c)
    return cs


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["encode", "extract", "retruth"])
    ap.add_argument("--dur", type=float, default=60.0)
    ap.add_argument("--only", default="")
    ap.add_argument("--workers", type=int, default=4)
    a = ap.parse_args(argv)
    only = [x for x in a.only.split(",") if x]
    if a.cmd == "retruth":
        retruth_x265()
    elif a.cmd == "encode":
        for s in specs(a.dur):
            if s["family"] == "native" and (not only or s["id"] in only):
                encode(s)
        print("ENCODES DONE")
    else:
        skip = [x for x in os.environ.get("TD2_SKIP_IDS", "").split(",") if x]     # ids another running extractor owns
        cs = [c for c in load_cases(only) if c["id"] not in skip]
        cs.sort(key=lambda c: -c["w"] * c["h"] * c["frames"])
        with mp.Pool(a.workers) as p:
            for cid, dt in p.imap_unordered(extract_one, cs):
                print("features4", cid, "%.0fs" % dt, flush=True)
        print("EXTRACT DONE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
