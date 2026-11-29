# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Oracle-blind gap at the shipping point, broken into its parts (coordinator 11-28), per region class.

Run: python -I gap.py <run[,run...]> <stream_id> [--frames N]
Arms are looked up across the listed runs of the SAME stream and window (report.load_stream / arm_metrics, the same
masks and valley frames). Every component is a difference of two measured arms; a missing arm leaves its line '-'.
  total      = OR_true_ungated - P0_prod                   (perfect c, true peaks, no engine structure  vs  shipping blind)
  structure  = OR_true_ungated - ORP_all                   (the engine's gates / pooling / Huber / bounds with perfect c)
    gate / pool / Huber / bound: ORP_noX - ORP_all          (what leaving ONE part out recovers; the gate split into the
                                                            motion gate and FocusGuard; engine-order oracle since bin21:
                                                            span-normalised gate, gateH on H, gated-out refs leave the QP)
  c estimate = ORP_all - P0_prod+true                       (oracle vs blind c, same true references, same structure)
  roles      = P0_prod+true - P0_prod                       (true vs detected references, blind c)
               ORP_none - ORP_none+blindRefs               (the same at the ceiling: perfect c, no structure)
  refsAll    = P0_prod+refsAll - P0_prod                    (Reference-role frames also used as references)
  carry      = P0_prod+anchored(+refsAll) - its base;  P0_prod+true+anchored - P0_prod+true
  camera     = P0_prod - P0_prod+noCamH
P0_prod may carry +chroma / +cdiag (outputs only); the luma numbers are unaffected by them.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import report as R  # noqa: E402

CLS = ["all", "dark", "flat", "texture", "edge", "moving", "chroma_edge"]


def find(mets, base):
    """The arm whose name is `base` plus only output suffixes (+chroma / +cdiag / +gpu)."""
    io = {"chroma", "cdiag", "gpu"}
    for name in sorted(mets):
        parts = name.split("+")
        if "+".join([parts[0]] + [p for p in parts[1:] if p not in io]) == base:
            return mets[name]
    return None


def main():
    runs, sid = sys.argv[1].split(","), sys.argv[2]
    mets = {}
    for run in runs:
        S = R.load_stream(run, sid)
        for arm in S["arms"]:
            if arm in S["boxkind"]:
                continue
            mets.setdefault(arm, R.arm_metrics(S, arm))
    rows = [
        ("total (ceiling - shipping blind)", "OR_true_ungated", "P0_prod"),
        ("structure (perfect c)", "OR_true_ungated", "ORP_all"),
        ("  gate left out (motion gate + FocusGuard)", "ORP_noGate", "ORP_all"),
        ("    motion gate left out", "ORP_noMotionGate", "ORP_all"),
        ("    FocusGuard left out", "ORP_noFocus", "ORP_all"),
        ("  pooling left out", "ORP_noPool", "ORP_all"),
        ("  Huber upsample left out", "ORP_noHuber", "ORP_all"),
        ("  bounds left out", "ORP_noBound", "ORP_all"),
        ("c estimate (same refs, same structure)", "ORP_all", "P0_prod+true"),
        ("roles (true vs detected refs, blind c)", "P0_prod+true", "P0_prod"),
        ("roles at the ceiling (true vs detected refs, perfect c, no structure)", "ORP_none", "ORP_none+blindRefs"),
        ("Reference roles at the ceiling (detected Peak+Reference vs Peak)", "ORP_none+blindRefs+refsAll", "ORP_none+blindRefs"),
        ("refsAll variant", "P0_prod+refsAll", "P0_prod"),
        ("carry (refsAll base)", "P0_prod+anchored+refsAll", "P0_prod+refsAll"),
        ("carry (true roles)", "P0_prod+true+anchored", "P0_prod+true"),
        ("camera P7 (prev side)", "P0_prod", "P0_prod+noCamH"),
        ("Fable at P0", "P0_prod+fable", "P0_prod"),
        ("kappa 2 at P0", "P0_prod+k2", "P0_prod"),
    ]
    print("## Oracle-blind gap at the shipping point: %s (runs %s), valley dB differences per region class" % (sid, ",".join(runs)))
    print("| component | " + " | ".join(CLS) + " |")
    print("|---|" + "---|" * len(CLS))
    for label, a, b in rows:
        ma, mb = find(mets, a), find(mets, b)
        if ma is None or mb is None:
            print("| %s | %s |" % (label, " | ".join("-" for _ in CLS)))
            continue
        vals = []
        for c in CLS:
            x, y = ma.get("dB_" + c), mb.get("dB_" + c)
            vals.append("-" if x is None or y is None else "%+.3f" % (x - y))
        print("| %s | %s |" % (label, " | ".join(vals)))
    print("\nabsolute valley dB of the arms used:")
    for name in sorted(mets):
        print("- %s: all %+.3f, dark %+.3f, worst5 %s" % (name, mets[name]["dB_all"], mets[name]["dB_dark"],
                                                          "%+.3f" % mets[name]["dB_worst5"] if mets[name].get("dB_worst5") is not None else "-"))


if __name__ == "__main__":
    main()
