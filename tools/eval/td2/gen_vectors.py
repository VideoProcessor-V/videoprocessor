# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Chunked/parallel front end for td_vectors/vecgen.py (same functions, same output contract).

Writes <out>/flow_<a>_<b>.npy for t in [t0, t1) (pairs (t, t-1) and (t-1, t)), skipping files that exist, reading only
frames t0-1 .. t1-1 of the yuv. Run several processes with disjoint ranges to use the cores (CPU budget: <= 4).

  python -I tools/eval/td2/gen_vectors.py --yuv X.yuv --w 1920 --h 1080 --source disref --out DIR --t0 1 --t1 31
  python -I tools/eval/td2/gen_vectors.py --yuv X.yuv --w 1920 --h 1080 --frames 120 --source disref --out DIR --procs 3
"""
import argparse
import os
import subprocess
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "td_vectors"))
import vecgen as vg  # noqa: E402


def read_range(path, w, h, a, b):
    fb = w * h * 3
    out = np.empty((b - a, h, w), np.float32)
    with open(path, "rb") as f:
        f.seek(a * fb)
        for i in range(b - a):
            raw = f.read(fb)
            out[i] = np.frombuffer(raw[:w * h * 2], np.uint16).reshape(h, w)
    return out


def work(yuv, w, h, source, out, t0, t1):
    os.makedirs(out, exist_ok=True)
    a = max(t0 - 1, 0)
    Y = read_range(yuv, w, h, a, t1)
    Y8 = {a + i: vg.to8(y) for i, y in enumerate(Y)}
    t_start = time.time()
    for t in range(max(t0, 1), t1):
        for (ia, ib) in ((t, t - 1), (t - 1, t)):
            p = os.path.join(out, "flow_%06d_%06d.npy" % (ia, ib))
            if os.path.exists(p):
                continue
            F = vg.dis(Y8[ia], Y8[ib])
            if source.endswith("ref"):
                F = vg.refine(Y[ia - a] / 4.0, Y[ib - a] / 4.0, F)
            np.save(p + ".tmp.npy", vg.grid_down(F))
            os.replace(p + ".tmp.npy", p)
        print("  t=%d %.0fs" % (t, time.time() - t_start), flush=True)
    print("gen_vectors %s [%d,%d) done %.0fs" % (out, t0, t1, time.time() - t_start), flush=True)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--yuv", required=True)
    ap.add_argument("--w", type=int, required=True)
    ap.add_argument("--h", type=int, required=True)
    ap.add_argument("--frames", type=int, default=0)
    ap.add_argument("--source", default="disref", choices=["dis", "disref"])
    ap.add_argument("--out", required=True)
    ap.add_argument("--t0", type=int, default=1)
    ap.add_argument("--t1", type=int, default=0)
    ap.add_argument("--procs", type=int, default=1)
    a = ap.parse_args(argv)
    n = a.frames or os.path.getsize(a.yuv) // (a.w * a.h * 3)
    if a.procs > 1:
        # interleaved chunks of 4 frames so the work is balanced and chains stay readable early
        ch = [(s, min(s + 4, n)) for s in range(1, n, 4)]
        ps = []
        for k in range(a.procs):
            mine = ch[k::a.procs]
            cmds = [sys.executable, "-I", os.path.abspath(__file__), "--yuv", a.yuv, "--w", str(a.w), "--h", str(a.h),
                    "--source", a.source, "--out", a.out]
            ps.append(subprocess.Popen(["cmd", "/c", " & ".join(" ".join(cmds + ["--t0", str(s), "--t1", str(e)])
                                                               for s, e in mine)]))
        return max(p.wait() for p in ps)
    work(a.yuv, a.w, a.h, a.source, a.out, a.t0, a.t1 or n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
