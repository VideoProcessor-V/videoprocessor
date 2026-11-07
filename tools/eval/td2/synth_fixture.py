# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Synthetic 10-bit fixture (corpus b): sky gradient (160-250 codes) over a static dark ramp (64-120), float master
dithered (triangular, +-1 LSB) so it has no steps, spatially correlated known film grain (sigma GRAIN codes, temporally
WHITE), and a slow linear fade across the second GOP. Encoded with x265 at the study rungs. 1280x720, 30p, 300 frames.

  python -I tools/eval/td2/synth_fixture.py --out D:/codex/td2-study [--frames 300]
"""
import argparse
import json
import os
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_corpus as mc  # noqa: E402

W, H, FPS = 1280, 720, 30.0
GRAIN = 3.0
SKY = (420.0, 520.0)         # codes: v = (code-64)/876 > 0.35 needs code > 371 even after the fade (class "sky" non-empty)
DARK = (64.0, 120.0)
FADE = (60, 120, 0.88)       # gain falls linearly 1.0 -> 0.88 over frames 60..120, then holds


def base_field():
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    s0, s1 = SKY
    return np.where(yy < H * 0.55, s0 + (s1 - s0) * (0.7 * yy / (H * 0.55) + 0.3 * xx / W),
                    DARK[0] + (DARK[1] - DARK[0]) * xx / W).astype(np.float32)


def clean_frame(t, base):
    """grain-free, dither-free float truth of frame t (codes)."""
    g = 1.0
    if t >= FADE[0]:
        g = 1.0 - (1.0 - FADE[2]) * min(1.0, (t - FADE[0]) / (FADE[1] - FADE[0]))
    return 64.0 + (base - 64.0) * g


def master_frame(t, rng, base, grain=GRAIN):
    v = clean_frame(t, base)
    n = cv2.GaussianBlur(rng.normal(0, 1, (H, W)).astype(np.float32), (0, 0), 0.7)
    n *= grain / max(float(n.std()), 1e-6)
    dith = rng.random((H, W)).astype(np.float32) - rng.random((H, W)).astype(np.float32)
    return np.clip(np.round(v + n + dith), 0, 1023).astype(np.uint16)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="D:/codex/td2-study")
    ap.add_argument("--frames", type=int, default=300)
    ap.add_argument("--sigmas", default="3", help="comma list of grain sigmas; one fixture (sky over dark ramp) each")
    ap.add_argument("--rungs", default="r15,r25,c30")
    ap.add_argument("--name", default="s", help="case id is <name>g<sigma*10>_<rung>, e.g. sg05_r25")
    a = ap.parse_args(argv)
    base = base_field()
    for sg in [float(x) for x in a.sigmas.split(",")]:
        name = "%sg%02d" % (a.name, int(round(sg * 10)))
        path = os.path.join(a.out, "src", "%s_720p_master.yuv" % name)
        if not (os.path.isfile(path) and os.path.getsize(path) == W * H * 3 * a.frames):
            rng = np.random.default_rng(42)
            chroma = np.full((H // 2, W // 2), 512, np.uint16).tobytes()
            with open(path, "wb") as f:
                for t in range(a.frames):
                    f.write(master_frame(t, rng, base, sg).tobytes()); f.write(chroma); f.write(chroma)
        c = dict(fps=FPS)
        mc.RUNGS.update({"r15": ("720p", 1500), "c38": ("720p", 1500)})
        cases = []
        for rung in [r for r in a.rungs.split(",") if r]:
            cid, mp4, csvp, dec, key, kbps = mc.encode(name, c, rung, path, W, H, a.frames, a.out)
            fpt, ct, refb, qp, bits = mc.truth(mp4, csvp, a.frames)
            print(cid, "types agree", sum(1 for x, y in zip(fpt, ct) if x == y), "/", a.frames, flush=True)
            cases.append(dict(id=cid, clip=name, tier=rung, content="synthetic sky + static dark ramp, known grain, fade",
                              w=W, h=H, fps=FPS, frames=a.frames, types=ct, ref_types=refb, ffprobe_types=fpt, qp=qp, bits=bits,
                              kbps=kbps, keyint=key, master=path.replace("\\", "/"), coded=dec.replace("\\", "/"),
                              master_kind="synth", start_s=None, grain_sigma=sg, fade=list(FADE),
                              clean=dict(sky=list(SKY), dark=list(DARK), fade=list(FADE))))
        p = os.path.join(a.out, "data", "data.json")
        old = {x["id"]: x for x in json.load(open(p))["cases"]}
        for x in cases:
            old[x["id"]] = x
        json.dump(dict(cases=list(old.values())), open(p, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
