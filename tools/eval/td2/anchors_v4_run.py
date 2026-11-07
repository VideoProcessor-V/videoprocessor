# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Background driver for the final anchors-v4 run: encode (skips finished encodes) -> extract through the decode pipe (skips finished
features) -> score -> D:/codex/td2-study/anchors/SUMMARY-anchors-v4.md ending with ANCHORS-V4-SUMMARY-END.
  python -I tools/eval/td2/anchors_v4_run.py [--workers 4]
Status lines go to stdout (redirect to a log); a failed step writes ANCHORS-V4-FAILED and stops."""
import argparse
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")
OUT = os.path.join(STUDY, "anchors", "SUMMARY-anchors-v4.md")


def step(name, args):
    t = time.time()
    print("STEP %s start %s" % (name, time.strftime("%H:%M:%S")), flush=True)
    r = subprocess.run([sys.executable, "-I"] + args)
    print("STEP %s rc=%d %.0fs" % (name, r.returncode, time.time() - t), flush=True)
    if r.returncode:
        print("ANCHORS-V4-FAILED at " + name, flush=True)
        sys.exit(r.returncode)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workers", default="4")
    a = ap.parse_args()
    step("encode", [os.path.join(HERE, "anchors_v4_long.py"), "encode", "--dur", "60"])
    step("retruth", [os.path.join(HERE, "anchors_v4_long.py"), "retruth"])
    step("extract", [os.path.join(HERE, "anchors_v4_long.py"), "extract", "--workers", a.workers])
    step("score", [os.path.join(HERE, "score_anchors_v4.py"), "final", "--out", OUT])
    print("DONE", OUT, flush=True)


if __name__ == "__main__":
    main()
