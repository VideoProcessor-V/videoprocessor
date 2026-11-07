# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Anchor study v3 corpus rows (written under <study>/anchors/data3, cases in <study>/anchors/cases3.json):
  scaled   : decoded 1080p / 1440p / 800p encodes upscaled to 4K (Lanczos or bicubic, mild unsharp, chroma resampled) - an
             Apple-TV-like source; truth = the source case's truth
  overlay  : burnt-in subtitles; a menu panel over the picture mid-GOP; menu stop/start (full-screen static UI, then the stream
             resumes from another GOP); frame-rate-converted playback (2:3 exact repeats are the v2 cadence rows; here a
             blended 23.976 -> 59.94 conversion)
Each case: id, family, group (content, for leave-one-out), w, h, frames, types, ref_types, qp, truth (optional bool list),
score (optional bool list, frames that are scored), events (list of [frame, kind]), coded (raw yuv420p10le path).
  python -I tools/eval/td2/anchors_v3_corpus.py [--study D:/codex/td2-study] [--only a,b]
"""
import argparse
import json
import os
import subprocess
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402

FFMPEG = os.environ.get("VP_FFMPEG_FULL", r"D:\tools\ffmpeg-full\bin\ffmpeg.exe")
STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")
ADIR = os.path.join(STUDY, "anchors")
D3 = os.path.join(ADIR, "data3")


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if r.returncode:
        raise RuntimeError(r.stderr[-800:])
    return r


def base_cases():
    cs = json.load(open(os.path.join(STUDY, "data", "data.json")))["cases"]
    for c in cs:
        c["codec"] = "x265"
    cs = [c for c in cs if not c["id"].startswith("synth")]
    p = os.path.join(ADIR, "cases.json")
    if os.path.isfile(p):
        cs += json.load(open(p))["cases"]
    return {c["id"]: c for c in cs}


def scale_case(src, w2, h2, kernel, sharp, out_id, family):
    os.makedirs(D3, exist_ok=True)
    out = os.path.join(D3, out_id + "_coded.yuv")
    if not os.path.isfile(out):
        vf = "scale=%d:%d:flags=%s" % (w2, h2, kernel)
        if sharp:
            vf += ",unsharp=lx=5:ly=5:la=0.6:cx=3:cy=3:ca=0.0"
        vf += ",format=yuv420p10le"
        run([FFMPEG, "-hide_banner", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", "%dx%d" % (src["w"], src["h"]),
             "-i", src["coded"], "-frames:v", str(src["frames"]), "-vf", vf, "-f", "rawvideo", out])
    c = dict(src)
    c.update(id=out_id, family=family, w=w2, h=h2, coded=out.replace("\\", "/"), src_case=src["id"],
             group=src.get("clip", src["id"]).replace("bos4k", "bos"))
    return c


def read_frames(path, w, h, a, b):
    fb = w * h * 3
    with open(path, "rb") as f:
        f.seek(a * fb)
        return [bytearray(f.read(fb)) for _ in range(b - a)]


def set_luma(buf, w, h, fn):
    y = np.frombuffer(buf, np.uint16, w * h).reshape(h, w).copy()
    y = fn(y)
    buf[:w * h * 2] = y.astype(np.uint16).tobytes()


def text_mask(w, h, lines, box):
    m = np.zeros((h, w), np.uint8)
    x0, y0, x1, y1 = box
    for i, ln in enumerate(lines):
        cv2.putText(m, ln, (x0 + 12, y0 + 60 + i * 70), cv2.FONT_HERSHEY_SIMPLEX, 1.6 * h / 1080, 255, max(2, h // 300))
    return m


def overlay_case(base, kind, out_id):
    os.makedirs(D3, exist_ok=True)
    w, h, n = base["w"], base["h"], base["frames"]
    out = os.path.join(D3, out_id + "_coded.yuv")
    c = dict(base)
    c.update(id=out_id, family="overlay", coded=out.replace("\\", "/"), src_case=base["id"],
             group=base.get("clip"), events=[])
    fb = w * h * 3
    if os.path.isfile(out) and os.path.isfile(out + ".json"):
        return json.load(open(out + ".json"))
    if kind == "subs":
        segs = [(10, 50, ["The harbour is quiet tonight."]), (60, 100, ["Nobody comes here anymore,", "not since the ferry stopped."])]
        masks = {}
        with open(base["coded"], "rb") as f, open(out, "wb") as g:
            for t in range(n):
                buf = bytearray(f.read(fb))
                for a, b, lines in segs:
                    if a <= t < b:
                        if a not in masks:
                            masks[a] = text_mask(w, h, lines, (0, int(0.80 * h), w, h))
                        m = masks[a]
                        set_luma(buf, w, h, lambda y: np.where(m > 0, 940, np.where(cv2.dilate(m, np.ones((5, 5), np.uint8)) > 0, 64, y)))
                g.write(buf)
        c["events"] = [[10, "sub_on"], [50, "sub_off"], [60, "sub_on"], [100, "sub_off"]]
    elif kind == "menu_panel":
        a, b = 40, 75
        with open(base["coded"], "rb") as f, open(out, "wb") as g:
            panel = np.zeros((h, w), np.uint8)
            x0, x1, y0, y1 = int(.30 * w), int(.70 * w), int(.20 * h), int(.80 * h)
            panel[y0:y1, x0:x1] = 1
            tm = text_mask(w, h, ["Settings", "Audio", "Subtitles", "Display"], (x0, y0 + 20, x1, y1))
            for t in range(n):
                buf = bytearray(f.read(fb))
                if a <= t < b:
                    def fn(y):
                        y = np.where(panel > 0, 260, y)
                        y[:, x0:x0 + 4] = np.where(panel[:, x0:x0 + 4] > 0, 900, y[:, x0:x0 + 4])
                        return np.where(tm > 0, 900, y)
                    set_luma(buf, w, h, fn)
                g.write(buf)
        c["events"] = [[a, "menu_on"], [b, "menu_off"]]
    elif kind == "menu_startstop":
        # stream A frames 0..40, static full-screen menu 20 frames (exact repeats), stream B (another clip) from its start
        other = base["_other"]
        na, nm, nb = 40, 20, min(60, other["frames"])
        ui = np.full((h, w), 180, np.float32)
        ui += np.linspace(0, 120, w)[None, :]
        for i in range(6):
            x0 = int(.08 * w) + i * int(.14 * w)
            ui[int(.35 * h):int(.65 * h), x0:x0 + int(.11 * w)] = 700
        uim = text_mask(w, h, ["Apple TV"], (int(.35 * w), int(.1 * h), w, h))
        ui = np.where(uim > 0, 940, ui)
        with open(out, "wb") as g, open(base["coded"], "rb") as fa, open(other["coded"], "rb") as fb_:
            for t in range(na):
                g.write(fa.read(fb))
            buf = bytearray(fb)
            buf[:w * h * 2] = ui.astype(np.uint16).tobytes()
            buf[w * h * 2:] = (np.full(w * h // 2, 512, np.uint16)).tobytes()
            for t in range(nm):
                g.write(buf)
            for t in range(nb):
                g.write(fb_.read(fb))
        ta = av.truth_anchor(base["qp"], base["types"])[:na]
        tb = av.truth_anchor(other["qp"], other["types"])[:nb]
        c["frames"] = na + nm + nb
        c["types"] = base["types"][:na] + "B" * nm + other["types"][:nb]
        c["ref_types"] = base["ref_types"][:na] + "b" * nm + other["ref_types"][:nb]
        c["qp"] = list(base["qp"][:na]) + [None] * nm + list(other["qp"][:nb])
        c["truth"] = [bool(x) for x in ta] + [False] * nm + [bool(x) for x in tb]
        c["score"] = [True] * na + [False] * nm + [True] * nb
        c["events"] = [[na, "menu_start"], [na + nm, "stream_resume"]]
        c["group"] = base.get("clip")
        c["group2"] = other.get("clip")
    elif kind == "blend":
        # 23.976p -> 59.94p by time-weighted blending (no exact repeats except phase 0)
        ids, fr = [], []
        j = 0
        while True:
            tt = 0.4 * j
            i = int(np.floor(tt + 1e-9))
            if i + 1 >= n:
                break
            ids.append(i); fr.append(tt - i); j += 1
        with open(base["coded"], "rb") as f:
            src = [np.frombuffer(f.read(fb), np.uint16).astype(np.float32) for _ in range(n)]
        with open(out, "wb") as g:
            for i, f_ in zip(ids, fr):
                x = (1 - f_) * src[i] + f_ * src[i + 1] if f_ > 1e-6 else src[i]
                g.write(np.round(x).astype(np.uint16).tobytes())
        qa = av.truth_anchor(base["qp"], base["types"])
        tr, ty, rf, qp = [], "", "", []
        for i, f_ in zip(ids, fr):
            if f_ >= 0.8 - 1e-6:
                tr.append(False); ty += base["types"][i + 1]; rf += base["ref_types"][i + 1]; qp.append(None)   # unscored twin phase
            elif f_ <= 0.2 + 1e-6:
                tr.append(bool(qa[i])); ty += base["types"][i]; rf += base["ref_types"][i]; qp.append(base["qp"][i])
            else:
                tr.append(False); ty += "B"; rf += "b"; qp.append(None)
        c.update(frames=len(ids), types=ty, ref_types=rf, qp=qp, truth=tr, w=w, h=h,
                 score=[not (f_ >= 0.8 - 1e-6) for f_ in fr])
        c["events"] = [[0, "fps_conv_blend_23.976_to_59.94"]]
    c.pop("_other", None)
    json.dump(c, open(out + ".json", "w"))
    return c


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="")
    a = ap.parse_args(argv)
    only = [s for s in a.only.split(",") if s]
    B = base_cases()
    out = []

    def want(i):
        return not only or i in only

    sc = [("bos_r25", 3840, 2160, "lanczos", True), ("bos_x264_r25", 3840, 2160, "lanczos", True),
          ("bos_av1_r25", 3840, 2160, "lanczos", True), ("tosdark_r25", 3840, 1600, "bicubic", True),
          ("yacht_r25", 3840, 2160, "lanczos", True), ("shake_r25", 3840, 2160, "bicubic", True)]
    for sid, w2, h2, kern, sh in sc:
        oid = sid + "_up4k"
        if want(oid):
            out.append(scale_case(B[sid], w2, h2, kern, sh, oid, "scaled"))
            print("built", oid, flush=True)
    for ov, base in (("subs", "bos_r25"), ("menu_panel", "bos_r25"), ("blend", "tosdark_r25")):
        oid = "%s_%s" % (base, ov)
        if want(oid):
            out.append(overlay_case(B[base], ov, oid))
            print("built", oid, flush=True)
    if want("menu_startstop"):
        b = dict(B["yacht_r25"]); b["_other"] = B["bos_r25"]
        out.append(overlay_case(b, "menu_startstop", "yacht_menu_startstop"))
        print("built menu_startstop", flush=True)
    p = os.path.join(ADIR, "cases3.json")
    old = json.load(open(p))["cases"] if os.path.isfile(p) else []
    ids = {c["id"] for c in out}
    json.dump(dict(cases=[c for c in old if c["id"] not in ids] + out), open(p, "w"))
    print("CORPUS3 DONE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
