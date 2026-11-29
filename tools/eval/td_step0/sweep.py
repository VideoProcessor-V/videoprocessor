# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Run the Step-0 harness over a list of streams, one after another (BelowNormal).

Run: python -I sweep.py <run_id> <arms|@set> <stream,stream,...|prefix*> [--threads N] [--gpu nvidia|warp] [--frames N]
GPU sweeps: start nvidia-smi logging yourself (clocks.gr, clocks.mem, pstate, 100 ms) and keep the laptop on mains;
the harness itself does not time anything for the budget (quality only).
"""
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from streams import STREAMS  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
LAB = r"D:\testclips\td-step0\streams"


def main():
    a = sys.argv[1:]
    run_id, arms, sel = a[0], a[1], a[2]
    extra = a[3:]
    if sel.endswith("*"):
        ids = sorted(k for k in STREAMS if k.startswith(sel[:-1]))
    else:
        ids = sel.split(",")
    todo = list(ids)
    while todo:
        # the first stream of the list whose labels exist (prep_when_ready.py writes them as encodes finish)
        sid = next((s for s in todo if os.path.exists(os.path.join(LAB, s, "labels.json"))), None)
        if sid is None:
            time.sleep(60)
            continue
        todo.remove(sid)
        done = os.path.join(r"D:\testclips\td-step0\runs", run_id, sid, "run.txt")
        if os.path.exists(done):
            continue
        t0 = time.time()
        cmd = [sys.executable, "-I", os.path.join(HERE, "run_harness.py"), sid, run_id, arms, "--wait"] + extra
        subprocess.run(cmd, creationflags=0x00004000)
        print("%s done in %.0f s" % (sid, time.time() - t0), flush=True)


if __name__ == "__main__":
    main()
