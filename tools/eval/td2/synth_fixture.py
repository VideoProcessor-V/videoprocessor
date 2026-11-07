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
FADE = (60, 120, 0.88)       # gain falls linearly 1.0 -> 0.88 over frames 60..120, then holds


def master_frame(t, rng, base):
    g = 1.0
    if t >= FADE[0]:
        g = 1.0 - (1.0 - FADE[2]) * min(1.0, (t - FADE[0]) / (FADE[1] - FADE[0]))
    v = 64.0 + (base - 64.0) * g
    n = cv2.GaussianBlur(rng.normal(0, 1, (H, W)).astype(np.float32), (0, 0), 0.7)
    n *= GRAIN / max(float(n.std()), 1e-6)
    dith = rng.random((H, W)).astype(np.float32) - rng.random((H, W)).astype(np.float32)
    return np.clip(np.round(v + n + dith), 0, 1023).astype(np.uint16)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=r"D:\codex\td2-study")
    ap.add_argument("--frames", type=int, default=300)
    a = ap.parse_args(argv)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    base = np.where(yy < H * 0.55, 160.0 + 90.0 * (0.7 * yy / (H * 0.55) + 0.3 * xx / W), 64.0 + 56.0 * xx / W)
    base = base.astype(np.float32)
    path = os.path.join(a.out, "src", "synth_720p_master.yuv")
    if not (os.path.isfile(path) and os.path.getsize(path) == W * H * 3 * a.frames):
        rng = np.random.default_rng(42)
        chroma = np.full((H // 2, W // 2), 512, np.uint16).tobytes()
        with open(path, "wb") as f:
            for t in range(a.frames):
                f.write(master_frame(t, rng, base).tobytes()); f.write(chroma); f.write(chroma)
    c = dict(fps=FPS)
    mc.RUNGS.update({"r15": ("720p", 1500)})
    cases = []
    for rung in ("r15", "r25", "c30"):
        cid, mp4, csvp, dec, key, kbps = mc.encode("synth", c, rung, path, W, H, a.frames, a.out)
        fpt, ct, refb, qp, bits = mc.truth(mp4, csvp, a.frames)
        print(cid, "types agree", sum(1 for x, y in zip(fpt, ct) if x == y), "/", a.frames, flush=True)
        cases.append(dict(id=cid, clip="synth", tier=rung, content="synthetic static dark ramp + sky, known grain, fade",
                          w=W, h=H, fps=FPS, frames=a.frames, types=ct, ref_types=refb, ffprobe_types=fpt, qp=qp, bits=bits,
                          kbps=kbps, keyint=key, master=path.replace("\\", "/"), coded=dec.replace("\\", "/"),
                          master_kind="synth", start_s=None, grain_sigma=GRAIN, fade=list(FADE)))
    p = os.path.join(a.out, "data", "data.json")
    old = {x["id"]: x for x in json.load(open(p))["cases"]}
    for x in cases:
        old[x["id"]] = x
    json.dump(dict(cases=list(old.values())), open(p, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
