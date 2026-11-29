# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Per-tier summary of the shipping point and its gap parts across the streams of a sweep (owner 11-28: report per tier
and per region class; the gate adapts per source and region, it never switches TD off for a tier).

Run: python -I tiers.py <run[,run...]> [stream prefix ...]
Tier of a stream: its registry entry (streams.py / the generator suite): starved_hevc_8M, typical_hevc_16M, starved_av1_12M,
atv_25M (Apple-TV-like), *_cbr_control (fixed-bitrate control), 1080p tiers by name. Every number is the mean over the
streams of that tier of one measured arm (or the difference of two), valley dB, per region class; n = streams that had
both arms. Arms are looked up across the listed runs (GPU arms in one run, CPU oracles on 12 frames in another: the
oracle-based rows then use only the frames both runs share - see gap.py).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gap as G  # noqa: E402
import report as R  # noqa: E402
from streams import STREAMS  # noqa: E402

CLS = ["all", "dark", "flat", "texture", "edge", "moving", "chroma_edge"]
ROWS = [
    ("P0 shipping blind", "P0_prod", None),
    ("ceiling (perfect c, true peaks, no structure)", "OR_true_ungated", None),
    ("ceiling with adjacent refs", "OR_adj_ungated", None),
    ("structure loss", "OR_true_ungated", "ORP_all"),
    ("c-estimate loss", "ORP_all", "P0_prod+true"),
    ("role loss", "P0_prod+true", "P0_prod"),
    ("refsAll vs P0", "P0_prod+refsAll", "P0_prod"),
    ("carry (true roles)", "P0_prod+true+anchored", "P0_prod+true"),
    ("camera P7", "P0_prod", "P0_prod+noCamH"),
    ("Fable at P0", "P0_prod+fable", "P0_prod"),
    ("4K60 laptop preset vs P0", "P0_prod+4k60", "P0_prod"),
]


def tier_of(sid):
    st = STREAMS.get(sid, {})
    t = st.get("tier", "")
    if sid.startswith("g4k_"):
        if "_av1_" in sid:
            return "4K starved AV1 (12 Mb/s rung)"
        if "2160p_25000" in sid:
            return "4K Apple-TV-like (25 Mb/s rung)"
        if "2160p_16000" in sid:
            return "4K typical HEVC (16 Mb/s rung)"
        if "2160p_8000" in sid:
            return "4K starved HEVC (8 Mb/s rung)"
    if sid.startswith("4k_"):
        return "4K fixed-bitrate control (%s)" % t
    return "1080p %s" % (t or st.get("codec", "?"))


def main():
    runs = sys.argv[1].split(",")
    prefixes = sys.argv[2:] or [""]
    sids = set()
    for run in runs:
        rd = os.path.join(R.RUNS, run)
        if os.path.isdir(rd):
            sids |= {d for d in os.listdir(rd) if os.path.isdir(os.path.join(rd, d)) and any(d.startswith(p) for p in prefixes)}
    by_tier = {}
    for sid in sorted(sids):
        mets = {}
        for run in runs:
            try:
                S = R.load_stream(run, sid)
            except Exception:  # noqa: BLE001
                continue
            for arm in S["arms"]:
                if arm not in S["boxkind"]:
                    mets.setdefault(arm, R.arm_metrics(S, arm))
        by_tier.setdefault(tier_of(sid), []).append((sid, mets))
    for tier in sorted(by_tier):
        rows = by_tier[tier]
        print("\n## %s - %d stream(s): %s" % (tier, len(rows), ", ".join(s for s, _ in rows)))
        print("| row | n | " + " | ".join(CLS) + " |")
        print("|---|---|" + "---|" * len(CLS))
        for label, a, b in ROWS:
            acc = {c: [] for c in CLS}
            n = 0
            for sid, mets in rows:
                ma = G.find(mets, a)
                mb = G.find(mets, b) if b else None
                if ma is None or (b and mb is None):
                    continue
                n += 1
                for c in CLS:
                    x = ma.get("dB_" + c)
                    y = mb.get("dB_" + c) if mb else 0.0
                    if x is not None and y is not None:
                        acc[c].append(x - y)
            vals = ["%+.3f" % (sum(v) / len(v)) if v else "-" for v in (acc[c] for c in CLS)]
            print("| %s | %d | %s |" % (label, n, " | ".join(vals)))


if __name__ == "__main__":
    main()
