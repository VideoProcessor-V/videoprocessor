# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Extra anchor-study corpus: x264 (10-bit) and SVT-AV1 encodes of the existing masters, decoded yuv420p10le, and truth
(display-order type / ref flag / frame QP) parsed from the encoders themselves:
  x264    : libx264 debug log lines (frame QP, slice type, POC, NAL ref idc)        -> QP on the x264 10-bit scale
  SVT-AV1 : trace_headers on the stream (base_q_idx, frame_type, show_existing)     -> qp = base_q_idx / 5 (6 per doubling)
Also builds the 2:3 pulldown case (59.94p with exact cadence repeats) from a decoded x265 case.
Writes <out>/cases.json (same schema as the kit data.json) ; nothing is committed.

  python -I tools/eval/td2/anchors_make_corpus.py [--out D:/codex/td2-study/anchors] [--only a,b]
"""
import argparse
import json
import os
import re
import subprocess
import sys

FFMPEG = os.environ.get("VP_FFMPEG_FULL", r"D:\tools\ffmpeg-full\bin\ffmpeg.exe")
STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")

# (clip, master, w, h, fps, frames, keyint)
CLIPS = {
    "bos": ("bos_1080p_master.yuv", 1920, 1080, 30.0, 120, 60),
    "tosdark": ("tosdark_800p_master.yuv", 1920, 800, 24000 / 1001.0, 144, 48),
    "yacht": ("yacht_1080p_master.yuv", 1920, 1080, 30.0, 120, 60),
    "jockey": ("jockey_1080p_master.yuv", 1920, 1080, 30.0, 120, 60),
    "shake": ("shake_1080p_master.yuv", 1920, 1080, 30.0, 75, 60),
    "bos4k": ("bos_2160p_master.yuv", 3840, 2160, 30.0, 96, 60),
}
JOBS3 = [("bos4k", "x264", 8000), ("bos4k", "av1", 8000)]
JOBS = [("bos", "x264", 2500), ("bos", "x264", 4500), ("tosdark", "x264", 2500), ("yacht", "x264", 2500),
        ("jockey", "x264", 2500), ("shake", "x264", 2500),
        ("bos", "av1", 2500), ("bos", "av1", 4500), ("tosdark", "av1", 2500), ("yacht", "av1", 2500),
        ("jockey", "av1", 2500), ("shake", "av1", 2500)]


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)
    return r


def x264_truth(log, n):
    """encode-order debug lines -> display order. POC restarts at every IDR (scenecut / keyint): display index =
    GOP base + POC/2, GOP base = frames in all earlier GOPs."""
    rows = []
    base = 0
    gop_max = -1
    for m in re.finditer(r"frame=\s*(\d+) QP=([\d.]+) NAL=(\d) Slice:(\w) Poc:(\d+)", log):
        poc = int(m.group(5)) // 2
        if poc == 0 and gop_max >= 0:
            base += gop_max + 1
            gop_max = -1
        gop_max = max(gop_max, poc)
        rows.append((base + poc, float(m.group(2)), int(m.group(3)), m.group(4)))
    rows.sort()
    rows = rows[:n]
    types = "".join(r[3] for r in rows)
    refb = "".join(("I" if r[3] == "I" else "P" if r[3] == "P" else ("B" if r[2] else "b")) for r in rows)
    return types, refb, [r[1] for r in rows]


def av1_truth(trace, n):
    slots = [None] * 8
    out = []
    cur = {}
    pending_show_existing = False
    for ln in trace.splitlines():
        m = re.search(r"\]\s+\d+\s+(\w+)\s+[01]*\s*=\s*(-?\d+)\s*$", ln)
        if not m:
            continue
        k, v = m.group(1), int(m.group(2))
        if k == "show_existing_frame":
            pending_show_existing = bool(v)
            cur = {}
        elif k == "frame_to_show_map_idx" and pending_show_existing:
            if slots[v] is not None:
                out.append(slots[v])
            pending_show_existing = False
        elif k == "frame_type":
            cur["ft"] = v
        elif k == "show_frame":
            cur["show"] = v
        elif k == "refresh_frame_flags":
            cur["refresh"] = v
        elif k == "base_q_idx":
            ft, show = cur.get("ft", 1), cur.get("show", 1)
            ref = cur.get("refresh", 255 if (ft == 0 and show) else 0)
            rec = ("I" if ft == 0 else "P", base_q(v), ref != 0)
            for i in range(8):
                if ref & (1 << i):
                    slots[i] = rec
            if show:
                out.append(rec)
            cur = {}
    out = out[:n]
    types = "".join(r[0] if r[0] == "I" else ("P" if r[2] else "B") for r in out)
    refb = "".join(r[0] if r[0] == "I" else ("P" if r[2] else "b") for r in out)
    return types, refb, [r[1] for r in out]


def base_q(v):
    return v / 5.0


def make(clip, codec, kbps, out):
    mname, w, h, fps, n, g = CLIPS[clip]
    cid = "%s_%s_r%d" % (clip, codec, kbps // 100)
    d = os.path.join(out, "data")
    os.makedirs(d, exist_ok=True)
    mp4 = os.path.join(out, "enc", cid + ".mp4")
    os.makedirs(os.path.dirname(mp4), exist_ok=True)
    dec = os.path.join(d, cid + "_coded.yuv")
    tj = os.path.join(out, "enc", cid + ".truth.json")
    if os.path.isfile(tj) and os.path.isfile(dec):
        return json.load(open(tj))
    src = os.path.join(STUDY, "src", mname)
    base = [FFMPEG, "-hide_banner", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "%dx%d" % (w, h),
            "-framerate", "%.6f" % fps, "-i", src, "-frames:v", str(n)]
    if codec == "x264":
        r = run(base + ["-loglevel", "debug", "-c:v", "libx264", "-preset", "medium", "-b:v", "%dk" % kbps,
                        "-maxrate", "%dk" % int(kbps * 1.5), "-bufsize", "%dk" % (kbps * 2), "-g", str(g),
                        "-pix_fmt", "yuv420p10le", "-threads", "4", "-an", mp4])
        types, refb, qp = x264_truth(r.stderr, n)
    else:
        r = run(base + ["-c:v", "libsvtav1", "-b:v", "%dk" % kbps, "-g", str(g), "-pix_fmt", "yuv420p10le",
                        "-svtav1-params", "lp=4", "-an", mp4])
        t = run([FFMPEG, "-hide_banner", "-i", mp4, "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"])
        types, refb, qp = av1_truth(t.stderr, n)
    run([FFMPEG, "-hide_banner", "-y", "-i", mp4, "-pix_fmt", "yuv420p10le", "-fps_mode", "passthrough",
         "-f", "rawvideo", dec])
    fb = w * h * 3
    nd = os.path.getsize(dec) // fb
    kb = os.path.getsize(mp4) * 8 / 1000.0 / (n / fps)
    c = dict(id=cid, clip=clip, tier="r%d" % (kbps // 100), codec=codec, w=w, h=h, fps=fps, frames=min(n, nd),
             types=types, ref_types=refb, qp=qp, kbps=kbps, kbps_actual=round(kb), keyint=g, coded=dec.replace("\\", "/"))
    json.dump(c, open(tj, "w"))
    print(cid, "frames", nd, "types", types[:40], "qp0", qp[:3], flush=True)
    return c


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(STUDY, "anchors"))
    ap.add_argument("--only", default="")
    a = ap.parse_args(argv)
    only = [s for s in a.only.split(",") if s]
    cases = []
    for clip, codec, kbps in (JOBS3 if os.environ.get("TD2_JOBS") == "3" else JOBS):
        cid = "%s_%s_r%d" % (clip, codec, kbps // 100)
        if only and cid not in only:
            continue
        cases.append(make(clip, codec, kbps, a.out))
        json.dump(dict(cases=cases), open(os.path.join(a.out, "cases3_native.json" if os.environ.get("TD2_JOBS") == "3" else "cases.json"), "w"))
    json.dump(dict(cases=cases), open(os.path.join(a.out, "cases3_native.json" if os.environ.get("TD2_JOBS") == "3" else "cases.json"), "w"))
    print("ENCODES DONE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
