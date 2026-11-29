# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Grain tiles for the band / grain sweep (owner 2026-11-28): the tools/eval flat-tile rule on the MASTER.

Run: python -I grain_tiles.py <run> <stream_id> [--dark]
Selects the grain tiles with tools/eval/eval_metrics.select_flat_tiles on the time-mean master luma of the stream's
window (the eval harness's fixed rule: mid-tone, near-zero low-passed gradient, the 16 flattest), adds a margin of
ceil(4 x GRAIN_SIGMA) px (the lowpass support of eval_metrics.grain_residual, scipy truncate 4.0) clipped to the frame,
and writes <runs>\\<run>\\<stream>\\grain_regions.txt ("y0 x0 h w", read by the harness's +gt arms) and grain_tiles.json.
--dark: the same rule with the mid-tone band lowered to the dark class (5-35 % of the range); a LABELLED variant for dark
masters where the mid-tone rule finds nothing (written as dark=true in grain_tiles.json).
--defocus (TD lead 4, 11-29, package B audit M4): a LABELLED variant for grain on out-of-focus regions. The defocus label
(streams\\<sid>\\defocus.u8, master + engine focus law, written by the harness) excludes structure-free cells, so the strict
flatness bound would leave no tile: the gradient bound is relaxed to DEFOCUS_GRAD_X x GRAIN_MAX_GRADIENT, and only tiles whose
16-px cells are defocus-labelled in >= DEFOCUS_MIN_SHARE of (cell, frame) pairs are kept, flattest first, at most
GRAIN_MAX_TILES. Combines with --dark. Written as defocus=true (with the share and the relaxed bound) in grain_tiles.json."""
import json
import math
import os
import sys

import numpy as np
import av

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))
import eval_metrics as em  # noqa: E402  (tools/eval/eval_metrics.py: the grain measures of the eval harness)

STREAMS = r"D:\testclips\td-step0\streams"
RUNS = r"D:\testclips\td-step0\runs"
DEFOCUS_GRAD_X = 4.0      # --defocus: relaxed low-passed gradient bound (x eval_metrics.GRAIN_MAX_GRADIENT)
DEFOCUS_MIN_SHARE = 0.5   # --defocus: minimum defocus-labelled share of the tile's (cell, frame) pairs


def luma10(fr):
    p = fr.planes[0]
    a = np.frombuffer(p, np.uint16).reshape(p.height, p.line_size // 2)[:, : fr.width]
    return a.astype(np.float64)


def main():
    run, sid = sys.argv[1], sys.argv[2]
    dark = "--dark" in sys.argv
    defocus = "--defocus" in sys.argv
    lab = json.load(open(os.path.join(STREAMS, sid, "labels.json")))
    s0, n, W, H = lab["window_start"], lab["window_len"], lab["width"], lab["height"]
    c = av.open(lab["master"])
    acc, k = None, 0
    for i, fr in enumerate(c.decode(video=0)):
        if i < s0:
            continue
        if i >= s0 + n:
            break
        if fr.format.name not in ("yuv420p10le", "yuv420p10"):
            fr = fr.reformat(format="yuv420p10le")
        y = luma10(fr)
        acc = y if acc is None else acc + y
        k += 1
    c.close()
    m = acc / k
    if dark:
        em.GRAIN_MID = (0.05, 0.35)
    if defocus:
        dfc = np.fromfile(os.path.join(STREAMS, sid, "defocus.u8"), np.uint8)
        cell = 16
        ch, cw = (H + cell - 1) // cell, (W + cell - 1) // cell
        dfc = dfc[: (dfc.size // (ch * cw)) * ch * cw].reshape(-1, ch, cw) > 0
        share = dfc.mean(axis=0)
        keep_max, keep_grad = em.GRAIN_MAX_TILES, em.GRAIN_MAX_GRADIENT
        em.GRAIN_MAX_TILES, em.GRAIN_MAX_GRADIENT = 1 << 30, keep_grad * DEFOCUS_GRAD_X
        cand = em.select_flat_tiles(m, 10)
        em.GRAIN_MAX_TILES, em.GRAIN_MAX_GRADIENT = keep_max, keep_grad
        tiles = []
        for (y, x, t) in cand:
            s = share[y // cell:(y + t) // cell, x // cell:(x + t) // cell]
            if s.size and float(s.mean()) >= DEFOCUS_MIN_SHARE:
                tiles.append((y, x, t))
            if len(tiles) >= keep_max:
                break
    else:
        tiles = em.select_flat_tiles(m, 10)
    mg = int(math.ceil(4.0 * em.GRAIN_SIGMA))
    regs = []
    for (y, x, t) in tiles:
        y0, x0 = max(0, y - mg), max(0, x - mg)
        y1, x1 = min(H, y + t + mg), min(W, x + t + mg)
        regs.append(dict(y0=y0, x0=x0, h=y1 - y0, w=x1 - x0, ty=y - y0, tx=x - x0, t=t))
    od = os.path.join(RUNS, run, sid)
    os.makedirs(od, exist_ok=True)
    with open(os.path.join(od, "grain_regions.txt"), "w") as f:
        for r in regs:
            f.write("%d %d %d %d\n" % (r["y0"], r["x0"], r["h"], r["w"]))
    json.dump(dict(stream=sid, window_start=s0, window_len=n, frames_mean=k, dark=dark, defocus=defocus,
                   defocus_min_share=DEFOCUS_MIN_SHARE if defocus else None, defocus_grad_x=DEFOCUS_GRAD_X if defocus else None,
                   grain_mid=list(em.GRAIN_MID),
                   grain_sigma=em.GRAIN_SIGMA, margin=mg, regions=regs), open(os.path.join(od, "grain_tiles.json"), "w"), indent=1)
    print("%s: %d grain tiles (tile %s px, margin %d, dark rule %s, defocus rule %s) -> %s" % (sid, len(regs), regs[0]["t"] if regs else "-", mg, dark, defocus, od))


if __name__ == "__main__":
    main()
