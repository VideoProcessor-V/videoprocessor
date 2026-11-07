# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""S-0 lite corpus for the TD stage-0 study: masters, streaming-like x265 Main10 rungs, decoded yuv, truth.

Per clip: master window (yuv420p10le raw, the rung's truth) and per rung the x265 encode, its decode (raw yuv,
bit-exact decoder output), frame types/QP from x265 --csv (encode order -> display order via POC) and ffprobe
pict_type (display order). Writes <out>/data/data.json in the td_vectors "cases" contract plus truth fields
(types, qp, ffprobe_types). Idempotent (existing files are kept). Everything goes under --out; nothing is committed.

  python -I tools/eval/td2/make_corpus.py --out D:/codex/td2-study [--only bos,yacht]
"""
import argparse
import csv
import json
import os
import re
import subprocess
import sys

FFMPEG = os.environ.get("VP_FFMPEG", r"D:\tools\ffmpeg\bin\ffmpeg.exe")
FFPROBE = os.environ.get("VP_FFPROBE", r"D:\tools\ffmpeg\bin\ffprobe.exe")
UVG = r"D:\hfr\%s_3840x2160_120fps_420_10bit_YUV.yuv"
TCV = r"D:\testclips\variants"

# kind: uvg (clean 10-bit 4K 120p raw master; start/stride in source frames) or file (8-bit compressed test clip:
# its decode IS the master, caveat recorded). cls = stage-0 classes the clip serves.
CLIPS = {
    "bos": dict(kind="uvg", src=UVG % "Bosphorus", start=120, stride=4, frames=120, fps=30.0, size=(3840, 2160),
                cls="static dark, sky/smooth (static harbour, dark foreground)"),
    "yacht": dict(kind="uvg", src=UVG % "YachtRide", start=120, stride=4, frames=120, fps=30.0, size=(3840, 2160),
                  cls="camera-moving, sky/smooth + sea"),
    "jockey": dict(kind="uvg", src=UVG % "Jockey", start=120, stride=4, frames=120, fps=30.0, size=(3840, 2160),
                   cls="camera-moving (tracking pan), texture"),
    "shake": dict(kind="uvg", src=UVG % "ShakeNDry", start=0, stride=4, frames=75, fps=30.0, size=(3840, 2160),
                  cls="texture (fur/water), static background"),
    "tosdark": dict(kind="file", src=TCV + r"\tos_dark_2stops_23976p_3min.mp4", fps=24000 / 1001.0, size=(1920, 800),
                    frames=144, cls="static dark (8-bit compressed master, H.264 crf 14)"),
    "cosdark": dict(kind="file", src=TCV + r"\cosmos_longtake_23976p_44s.mp4", fps=24000 / 1001.0, size=(1920, 800),
                    frames=144, cls="dark + sky/smooth gradients (animation; 8-bit compressed master)"),
}
# rungs: id -> (raster, kbps). "1080p" keeps the master width for the 1920x800 clips.
RUNGS = {"r25": ("1080p", 2500), "r45": ("1080p", 4500), "r8k4": ("2160p", 8000),
         "c30": ("1080p", 4500)}      # c30: capped CRF 30 (per-shot CRF emulation; easy content gets high QP -> banding)
CASE_RUNGS = {"bos": ["r25", "r45", "r8k4", "c30"], "yacht": ["r25", "r45"], "jockey": ["r25", "r45"],
              "shake": ["r25", "r45"], "tosdark": ["r25", "r45", "c30"], "cosdark": ["r25", "r45", "c30"]}


def run(cmd, cwd=None):
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=cwd)
    if r.returncode != 0:
        raise RuntimeError("failed (%d): %s\n%s" % (r.returncode, " ".join(cmd), r.stderr[-1500:]))
    return r


def scan_file_clip(c):
    """per-0.5 s mean luma and scene-cut times of a file clip."""
    r = subprocess.run([FFMPEG, "-hide_banner", "-i", c["src"], "-vf",
                        "fps=2,scdet=t=8,signalstats,metadata=print:file=-", "-an", "-f", "null", "-"],
                       capture_output=True, text=True)
    ts, yavg, cut = [], [], []
    for ln in r.stdout.splitlines():
        m = re.search(r"pts_time:([\d.]+)", ln)
        if m:
            ts.append(float(m.group(1))); yavg.append(None)
        m = re.search(r"YAVG=([\d.]+)", ln)
        if m and yavg:
            yavg[-1] = float(m.group(1))
        m = re.search(r"lavfi.scd.time=([\d.]+)", ln)
        if m:
            cut.append(float(m.group(1)))
    return ts, yavg, cut


def pick_window(c, cache):
    if os.path.isfile(cache):
        return json.load(open(cache))["start_s"]
    ts, yavg, cut = scan_file_clip(c)
    L = c["frames"] / c["fps"]
    best = None
    for t in ts:
        t1 = t + L
        if t1 > ts[-1]:
            break
        if any(t - 0.3 < k < t1 + 0.3 for k in cut):
            continue
        ys = [y for tt, y in zip(ts, yavg) if t <= tt < t1 and y is not None]
        if len(ys) < 4:
            continue
        v = sum(ys) / len(ys)
        score = abs(v - 40.0)       # dark but not black (8-bit mean luma)
        if best is None or score < best[0]:
            best = (score, t, v)
    if best is None:
        raise RuntimeError("no cut-free window for " + c["src"])
    json.dump(dict(start_s=best[1], yavg=best[2], cuts=cut), open(cache, "w"))
    return best[1]


def make_master(name, c, out, raster):
    """master yuv for the rung raster; returns (path, w, h, n)."""
    w0, h0 = c["size"]
    w, h = (1920, 1080) if (raster == "1080p" and w0 == 3840) else (w0, h0)
    n = c["frames"] if (raster == "1080p" or c["kind"] != "uvg") else min(c["frames"], 96)
    path = os.path.join(out, "src", "%s_%dp_master.yuv" % (name, h))
    if os.path.isfile(path) and os.path.getsize(path) == w * h * 3 * n:
        return path, w, h, n
    if c["kind"] == "uvg":
        vf = "select='not(mod(n\\,%d))',setpts=N/%g/TB" % (c["stride"], c["fps"])
        if (w, h) != (w0, h0):
            vf += ",scale=%d:%d:flags=lanczos" % (w, h)
        vf += ",format=yuv420p10le"
        cmd = [FFMPEG, "-hide_banner", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "%dx%d" % (w0, h0),
               "-framerate", "120", "-ss", "%g" % (c["start"] / 120.0), "-i", c["src"],
               "-vf", vf, "-fps_mode", "passthrough", "-frames:v", str(n), "-f", "rawvideo", path]
    else:
        ss = pick_window(c, os.path.join(out, "src", name + "_window.json"))
        c["start_s"] = ss
        cmd = [FFMPEG, "-hide_banner", "-y", "-ss", "%.3f" % ss, "-i", c["src"], "-frames:v", str(n), "-vf",
               "format=yuv420p10le", "-fps_mode", "passthrough", "-f", "rawvideo", path]
    run(cmd)
    got = os.path.getsize(path) // (w * h * 3)
    if got != n:
        raise RuntimeError("%s: master has %d frames, expected %d" % (path, got, n))
    return path, w, h, n


def encode(name, c, rung, master, w, h, n, out):
    kbps = RUNGS[rung][1]
    key = int(round(2 * c["fps"]))
    cid = "%s_%s" % (name, rung)
    ed = os.path.join(out, "enc")
    mp4 = os.path.join(ed, cid + ".mp4")
    csvp = cid + ".csv"
    if not os.path.isfile(mp4):
        rc = ("crf=%d" % int(rung[1:])) if rung[0] == "c" and rung[1:].isdigit() else "bitrate=%d" % kbps
        xp = ("keyint=%d:min-keyint=%d:scenecut=0:open-gop=0:bframes=4:b-adapt=2:b-pyramid=1:aq-mode=2:"
              "%s:vbv-maxrate=%d:vbv-bufsize=%d:csv=%s:csv-log-level=1:log-level=error"
              % (key, key, rc, int(kbps * 1.5), int(kbps * 2), csvp))
        run([FFMPEG, "-hide_banner", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "%dx%d" % (w, h),
             "-framerate", "%.6f" % c["fps"], "-i", master, "-frames:v", str(n), "-c:v", "libx265", "-preset", "medium",
             "-pix_fmt", "yuv420p10le", "-x265-params", xp, "-an", cid + ".mp4"], cwd=ed)
    dec = os.path.join(out, "data", cid + "_coded.yuv")
    if not (os.path.isfile(dec) and os.path.getsize(dec) == w * h * 3 * n):
        run([FFMPEG, "-hide_banner", "-y", "-i", mp4, "-pix_fmt", "yuv420p10le", "-fps_mode", "passthrough",
             "-f", "rawvideo", dec])
    return cid, mp4, os.path.join(ed, csvp), dec, key, kbps


def truth(mp4, csvp, n):
    """display-order types from ffprobe; display-order types/QP/bits from the x265 csv (via POC)."""
    r = run([FFPROBE, "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=pict_type,pts", "-of",
             "csv=p=0", mp4])
    pairs = []
    for ln in r.stdout.splitlines():
        f_ = ln.strip().strip(",").split(",")
        if len(f_) == 2 and f_[0] not in ("", "N/A"):
            pairs.append((int(f_[0]), f_[1]))
    fp = [t for _, t in sorted(pairs)]       # display order by pts
    rows, hdr = [], None
    with open(csvp, encoding="utf8", errors="replace") as f:
        for row in csv.reader(f):
            row = [x.strip() for x in row]
            if not row:
                continue
            if hdr is None:
                if "POC" in row:
                    hdr = row
                continue
            if len(row) >= len(hdr):
                rows.append(dict(zip(hdr, row)))
    by_poc = {}
    base = 0
    for k, r_ in enumerate(rows):          # closed GOPs: POC restarts at each I (IDR); display = base + POC
        try:
            if k > 0 and r_["Type"].startswith("I"):
                base = k
            by_poc[base + int(r_["POC"])] = r_
        except (KeyError, ValueError):
            pass
    types, refb, qp, bits = "", "", [], []
    for t in range(n):
        r_ = by_poc.get(t)
        if r_ is None:
            types += "?"; refb += "?"; qp.append(None); bits.append(None)
            continue
        ty = r_.get("Type", "?")
        types += {"I-SLICE": "I", "P-SLICE": "P", "B-SLICE": "B", "b-SLICE": "B"}.get(ty, "?")
        refb += "b" if ty == "b-SLICE" else ty[:1].upper()
        qp.append(float(r_.get("QP", "nan"))); bits.append(int(r_.get("Bits", 0)))
    return "".join(fp[:n]), types, refb, qp, bits


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=r"D:\codex\td2-study")
    ap.add_argument("--only", default="")
    a = ap.parse_args(argv)
    out = a.out
    for d in ("src", "enc", "data", "res", "vec", "logs"):
        os.makedirs(os.path.join(out, d), exist_ok=True)
    masters, cases = {}, []
    for name in [s for s in a.only.split(",") if s] or list(CLIPS):
        c = CLIPS[name]
        for rung in CASE_RUNGS[name]:
            raster = RUNGS[rung][0]
            if (name, raster) not in masters:
                masters[(name, raster)] = make_master(name, c, out, raster)
                print("master", name, raster, masters[(name, raster)][1:], flush=True)
            mpath, w, h, n = masters[(name, raster)]
            cid, mp4, csvp, dec, key, kbps = encode(name, c, rung, mpath, w, h, n, out)
            fpt, ct, refb, qp, bits = truth(mp4, csvp, n)
            agree = sum(1 for x, y in zip(fpt, ct) if x == y)
            print(cid, "frames", n, "ffprobe/csv type agreement %d/%d" % (agree, n), "types", ct[:24], flush=True)
            cases.append(dict(id=cid, clip=name, tier=rung, content=c["cls"], w=w, h=h, fps=c["fps"], frames=n,
                              types=ct, ref_types=refb, ffprobe_types=fpt, qp=qp, bits=bits, kbps=kbps, keyint=key,
                              master=mpath.replace("\\", "/"), coded=dec.replace("\\", "/"),
                              master_kind=c["kind"], start_s=c.get("start_s")))
    p = os.path.join(out, "data", "data.json")
    old = {}
    if os.path.isfile(p):
        old = {x["id"]: x for x in json.load(open(p))["cases"]}
    for x in cases:
        old[x["id"]] = x
    json.dump(dict(cases=list(old.values())), open(p, "w"), indent=1)
    print("wrote", p, len(old), "cases")
    return 0


if __name__ == "__main__":
    sys.exit(main())
