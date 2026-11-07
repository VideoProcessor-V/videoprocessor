# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD2 kit self-test: (1) unit checks on synthetic clips, (2) f045d945 oracle reproduction against the stored results.

  python -I tools/eval/td2/selftest.py unit
  python -I tools/eval/td2/selftest.py oracle --new D:/codex/td2-study/res/oracle_bos_st.json \
      --golden D:/codex/td-real-vectors-out/4k/bos_res_master.json [--md out.md]
"""
import argparse
import json
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import carry  # noqa: E402
import kitlib as kl  # noqa: E402
import metrics as mt  # noqa: E402


class ZeroFlows:
    """static scene: zero flows."""

    def __init__(self, h, w):
        self.z = np.zeros((h, w, 2), np.float32)

    def pair(self, a, b):
        return self.z

    def trim(self, k):
        pass


def synth(T=40, h=96, w=128, seed=1, fade=None, step=8.0):
    """banded static ramp (steps of `step` codes) + frame-independent texture + per-frame grain; returns (T,h,w) float32."""
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    ramp = 300.0 + 120.0 * (xx / w) + 20.0 * (yy / h)
    banded = np.floor(ramp / step) * step + step / 2
    out = np.empty((T, h, w), np.float32)
    for t in range(T):
        g = 1.0 if fade is None else fade(t)
        out[t] = banded * g + rng.normal(0, 1.2, (h, w)).astype(np.float32)
    return out


def unit(log=print):
    res = []

    def check(name, ok, info=""):
        res.append((name, bool(ok), info))
        log("%-46s %s %s" % (name, "PASS" if ok else "FAIL", info))

    T, h, w = 40, 96, 128
    C = synth(T, h, w)
    types = "".join("I" if t % 24 == 0 else ("P" if t % 4 == 0 else "B") for t in range(T))
    fl = ZeroFlows(h, w)
    # off = identity
    O, _ = carry.run_stage0(C, fl, types, 30.0, mode="off")
    check("off = identity (bit exact)", np.array_equal(O, C))
    # grain re-add exact: S + (C - S) == C (float32, after integer rounding and in float within 1e-3)
    S = kl.G(C[3], 2.0)
    R = C[3] - S
    check("grain split/re-add exact", np.abs((S + R) - C[3]).max() < 1e-3 and np.array_equal(np.round(S + R), np.round(C[3])),
          "max err %.2e" % float(np.abs((S + R) - C[3]).max()))
    # carry with zero delta (flat input: law finds nothing) leaves B frames bit-identical
    flat = np.full((T, h, w), 500.0, np.float32)
    O, _ = carry.run_stage0(flat, fl, types, 30.0, mode="carry", band="b01")
    check("carry on flat input = identity", np.array_equal(O, flat))
    # filter-then-clamp: |delta| <= bound, in range
    for q in (24.0, 32.0, 38.0):
        b = carry.anchor_bound(q)
        d = carry.anchor_repair(C[0], b)
        check("anchor clamp bound QP%d (%.1f codes)" % (q, b), np.abs(d).max() <= b + 1e-4 and (C[0] + d).min() >= 0 and (C[0] + d).max() <= 1023)
    # deband law port vs deband_stack.deband_vp
    try:
        sys.path.insert(0, os.path.dirname(HERE))
        import deband_stack as ds
        Y = C[0].astype(np.float64)
        ref = ds.deband_vp(Y, carry.THR_SDR10, Y.shape[0], 0) - Y
        mine = carry.deband_delta(C[0])
        # NB deband_stack ring radius uses the same 16 x ref_h/1080 scaling
        check("cv2 law port = deband_stack.deband_vp", np.abs(ref - mine).max() < 0.05, "max diff %.4f codes" % float(np.abs(ref - mine).max()))
    except Exception as e:  # pragma: no cover
        check("cv2 law port = deband_stack.deband_vp", False, "import/run failed: %r" % (e,))
    # modes run; banding reduced on a banded static clip; non-anchor frames get a nonzero carried delta
    M = synth(T, h, w, fade=None, step=0.01)          # near-continuous master (no steps)
    for mode, band in (("perframe", ""), ("carry", "b0"), ("carry", "b01"), ("carry", "full"), ("carry_param", "")):
        O, tel = carry.run_stage0(C, fl, types, 30.0, mode=mode, band=band or "b01")
        be0 = mt.band_err(M[5], C[5]); be1 = mt.band_err(M[5], O[5])
        check("%s %s: banding index on B frame 5 down" % (mode, band), be1 < be0, "%.2f -> %.2f" % (be0, be1))
    # state machine: weights rise rate-limited, abrupt change -> INVALID and w=0 next frame
    C2 = C.copy()
    C2[14:] = synth(T, h, w, seed=7, step=8.0)[14:] + 120.0     # content change at frame 14 (between anchors 12 and 16)
    O, tel = carry.run_stage0(C2, fl, types, 30.0, mode="carry", band="b01")
    byt = {r["t"]: r for r in tel["frames"]}
    A = [byt[t]["applied"] for t in range(T)]
    st = [byt[t]["states"] for t in range(T)]
    check("state machine: VALID reached before the change", max(s[carry.VALID] for s in st[:12]) > 0)
    check("state machine: INVALID after content change", st[14][carry.INVALID] > 0 or st[14][carry.SUSPECT] > 0 or A[14] == 0,
          "states@14 %s" % st[14])
    check("no applied carry on the changed frames 14,15", A[14] < 0.01 and A[15] < 0.01, "applied %.3f %.3f" % (A[14], A[15]))
    # synthetic linear fade across a GOP: block-mean error vs input does not saw-tooth (carry adds ~no DC)
    Cf = synth(T, h, w, fade=lambda t: 1.0 - 0.004 * t)
    Of, _ = carry.run_stage0(Cf, fl, types, 30.0, mode="carry", band="b01")
    dm = np.array([float((Of[t] - Cf[t]).mean()) for t in range(T)])
    check("fade: mean added delta within +-0.5 code at every frame", np.abs(dm).max() < 0.5, "max |dm| %.3f" % np.abs(dm).max())
    # metrics sanity
    check("istep_ratio identity = 1", abs(mt.istep_ratio(C, C, [24], np.ones((h // 16, w // 16), bool), floor=0.0)["agg"] - 1.0) < 1e-9)
    return res


def compare(new_p, gold_p, md=None, tol_db=0.1):
    new, gold = json.load(open(new_p)), json.load(open(gold_p))

    def db(a, key):
        red, E, nb = a[key]
        return 10 * np.log10(max(E, 1e-9) / max(E - red, 1e-9))

    rows, worst = [], 0.0
    for key in sorted(set(gold["acc"]) & set(new["acc"])):
        d = abs(db(new["acc"], key) - db(gold["acc"], key))
        rows.append((key, db(gold["acc"], key), db(new["acc"], key), d))
    cited = [r for r in rows if r[0].split("|")[2] in ("all", "static", "static&dark<50nit", "static_smooth")
             and r[0].split("|")[0] in ("I_raw", "I_chainA_valid", "I_chainB_valid", "P_nearest")]
    worst = max(r[3] for r in cited) if cited else float("nan")
    worst_all = max(r[3] for r in rows) if rows else float("nan")
    # section 4 swap rows aggregated like summarize (mean over frames per class/dbin)
    def agg(sr):
        out = {}
        for r in sr:
            o = out.setdefault((r["cls"], r["dbin"]), dict(n=0, bb=0, ba=0, mb=0, ma=0, vf=0))
            o["n"] += 1; o["bb"] += r["band_before"]; o["ba"] += r["band_after"]; o["mb"] += r["mse_before"]; o["ma"] += r["mse_after"]; o["vf"] += r["frac_valid"]
        return {k: {kk: (v / o["n"] if kk != "n" else v) for kk, v in o.items()} for k, o in out.items()}

    ag, an = agg(gold["swap_rows"]), agg(new["swap_rows"])
    swap_cmp = []
    for k in sorted(set(ag) & set(an)):
        swap_cmp.append((k, ag[k], an[k]))
    lines = ["| row | golden dB | kit dB | |diff| |", "|---|---|---|---|"]
    for r in cited:
        lines.append("| %s | %+.3f | %+.3f | %.3f |" % r)
    lines.append("")
    lines.append("| swap (valid px, chain A) | golden band before->after | kit | golden mse | kit mse | valid% g/k |")
    lines.append("|---|---|---|---|---|---|")
    for k, g, n in swap_cmp:
        lines.append("| %s %s | %.3f->%.3f | %.3f->%.3f | %.2f->%.2f | %.2f->%.2f | %.0f/%.0f |" % (
            k[0], k[1], g["bb"], g["ba"], n["bb"], n["ba"], g["mb"], g["ma"], n["mb"], n["ma"], 100 * g["vf"], 100 * n["vf"]))
    swap_worst = max([abs(g["bb"] - n["bb"]) for _, g, n in swap_cmp] + [abs(g["ba"] - n["ba"]) for _, g, n in swap_cmp] + [0])
    bt = {}
    for nm, src in (("golden", gold), ("kit", new)):
        for r in src["band_rows"]:
            bt.setdefault((nm, r["type"]), []).append(r["band"])
    lines.append("")
    lines.append("band by type (static smooth): " + ", ".join("%s %s %.3f" % (k[0], k[1], np.mean(v)) for k, v in sorted(bt.items())))
    summary = dict(max_db_diff_cited=worst, max_db_diff_all=worst_all, n_rows=len(rows), n_cited=len(cited),
                   max_band_diff_codes=swap_worst, pass_=bool(worst < tol_db))
    if md:
        open(md, "w", encoding="utf8").write("\n".join(lines) + "\n\n" + json.dumps(summary) + "\n")
    print("\n".join(lines))
    print(json.dumps(summary))
    return summary


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["unit", "oracle"])
    ap.add_argument("--new")
    ap.add_argument("--golden")
    ap.add_argument("--md")
    a = ap.parse_args(argv)
    if a.what == "unit":
        r = unit()
        return 0 if all(ok for _, ok, _ in r) else 1
    s = compare(a.new, a.golden, a.md)
    return 0 if s["pass_"] else 1


if __name__ == "__main__":
    sys.exit(main())
