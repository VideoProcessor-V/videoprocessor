# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Run prep.py on each registered stream as soon as its encode is finished (.ok marker), e.g. the 4K set.
Run: python -I prep_when_ready.py <prefix[,prefix]> [--frames N] [--forever]   (prefix e.g. 4k_,g4k_)
--forever keeps watching (the generator suite registers new g4k_ cases as their encodes finish)."""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import importlib  # noqa: E402

import prep  # noqa: E402
import streams  # noqa: E402


def main():
    prefix = sys.argv[1]
    n = int(sys.argv[sys.argv.index("--frames") + 1]) if "--frames" in sys.argv else 120
    tier_rank = {"starved": 0, "atv": 1}
    out = r"D:\testclips\td-step0\streams"
    done = set()
    while True:
        # re-read the registry each pass: the generator suite gains cases while this runs (streams.suite_streams)
        importlib.reload(streams)
        S = streams.STREAMS
        prep.STREAMS.clear()
        prep.STREAMS.update(S)
        todo = [k for k in S if any(k.startswith(x) for x in prefix.split(",")) and k not in done]
        todo.sort(key=lambda k: (S[k]["prio"], tier_rank.get(S[k].get("tier"), 2), k))
        if not todo and "--forever" not in sys.argv:
            break
        progressed = False
        for sid in list(todo):
            st = S[sid]
            if os.path.exists(os.path.join(out, sid, "labels.json")):
                done.add(sid)
                continue
            if st.get("ready") or (os.path.exists(st["encoded"] + ".ok") and os.path.exists(st["master"] + ".ok")):
                try:
                    prep.prep_stream(sid, n, out)
                except Exception as e:  # noqa: BLE001
                    print("FAILED", sid, e, flush=True)
                done.add(sid)
                progressed = True
                break  # re-scan from the top: a higher-priority stream may have become ready meanwhile
        if not progressed:
            time.sleep(60)


if __name__ == "__main__":
    main()
