# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Run prep.py on each registered stream as soon as its encode is finished (.ok marker), e.g. the 4K set.
Run: python -I prep_when_ready.py <prefix> [--frames N]    (prefix e.g. 4k_)"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import prep  # noqa: E402
from streams import STREAMS  # noqa: E402


def main():
    prefix = sys.argv[1]
    n = int(sys.argv[sys.argv.index("--frames") + 1]) if "--frames" in sys.argv else 120
    todo = [k for k in STREAMS if k.startswith(prefix)]
    tier_rank = {"starved": 0, "atv": 1}
    todo.sort(key=lambda k: (STREAMS[k]["prio"], tier_rank.get(STREAMS[k].get("tier"), 2), k))
    out = r"D:\testclips\td-step0\streams"
    while todo:
        progressed = False
        for sid in list(todo):
            st = STREAMS[sid]
            if os.path.exists(os.path.join(out, sid, "labels.json")):
                todo.remove(sid)
                continue
            if os.path.exists(st["encoded"] + ".ok") and os.path.exists(st["master"] + ".ok"):
                try:
                    prep.prep_stream(sid, n, out)
                except Exception as e:  # noqa: BLE001
                    print("FAILED", sid, e, flush=True)
                todo.remove(sid)
                progressed = True
                break  # re-scan from the top: a higher-priority stream may have become ready meanwhile
        if not progressed:
            time.sleep(60)


if __name__ == "__main__":
    main()
