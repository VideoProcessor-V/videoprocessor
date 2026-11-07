# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Scorer for anchors_v3 (cadence-lock detector): feature extraction (cached, v3 features), leave-one-content-out training,
per-family I / P-anchor scoring for causal and lead 2, high-precision operating point, overlay / menu / rate-conversion rows
with lock behaviour.
  python -I tools/eval/td2/score_anchors_v3.py extract [--workers 3] [--delete-yuv]
  python -I tools/eval/td2/score_anchors_v3.py score   [--out D:/codex/td2-study/anchors/SUMMARY-anchors-v3.md]
Families: x265 / x264 / av1 = native (full features); scaled = Apple-TV-like 4K upscales (grid-free features);
overlay rows use the full-feature models of the other contents.
"""
import argparse
import json
import multiprocessing as mp
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402
import anchors_v3 as a3  # noqa: E402

STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")
ADIR = os.path.join(STUDY, "anchors")
FEAT = os.path.join(ADIR, "feat3")
END = "ANCHORS-V3-SUMMARY-END"
WIN = 2


def all_cases():
    cs = json.load(open(os.path.join(STUDY, "data", "data.json")))["cases"]
    cs = [c for c in cs if not c["id"].startswith("synth")]
    for c in cs:
        c["codec"] = "x265"; c["family"] = "native"
    for fn in ("cases.json", "cases3_native.json", "cases3.json"):
        p = os.path.join(ADIR, fn)
        if os.path.isfile(p):
            for c in json.load(open(p))["cases"]:
                c.setdefault("family", "native")
                cs.append(c)
    for c in cs:
        c["group"] = c.get("group") or c.get("clip") or c["id"]
        c["group"] = c["group"].replace("bos4k", "bos")
    return cs


def _extract_one(args):
    c, delete = args
    out = os.path.join(FEAT, c["id"] + ".npz")
    if os.path.isfile(out):
        return c["id"], 0.0
    if not os.path.isfile(c["coded"]):
        return c["id"], -1.0
    t = time.time()
    F = a3.extract_v3(c["coded"], c["w"], c["h"], c["frames"], dedupe_tol=0)
    av.save_feat(out, F)
    if delete and c["family"] != "native":
        try:
            os.remove(c["coded"])
        except OSError:
            pass
    return c["id"], time.time() - t


def do_extract(workers, delete):
    os.makedirs(FEAT, exist_ok=True)
    cs = all_cases()
    cs.sort(key=lambda c: -c["w"] * c["h"] * c["frames"])
    with mp.Pool(workers) as p:
        for cid, dt in p.imap_unordered(_extract_one, [(c, delete) for c in cs]):
            print("features3", cid, "%.0fs" % dt, flush=True)


# ------------------------------------------------------------------------------------------------ data

def load_all():
    D = []
    for c in all_cases():
        p = os.path.join(FEAT, c["id"] + ".npz")
        if not os.path.isfile(p):
            continue
        F = av.load_feat(p)
        src = F["_src"]
        types = "".join(c["types"][i] for i in src)
        ref = "".join(c["ref_types"][i] for i in src)
        qp = [c["qp"][i] for i in src]
        if c.get("truth") is not None:
            truth = np.array([c["truth"][i] for i in src], bool)
        else:
            tr_full = av.truth_anchor(c["qp"][:len(c["types"])], c["types"], win=WIN)
            truth = tr_full[src]
        score = np.array([c["score"][i] for i in src], bool) if c.get("score") is not None else np.ones(len(src), bool)
        events = [(int(np.searchsorted(src, e[0])), e[1]) for e in c.get("events", [])]
        D.append(dict(c=c, F=F, n=len(src), types=types, ref=ref, qp=qp, truth=truth, score=score, events=events,
                      codec=c.get("codec", "x265"), group=c["group"], family=c["family"], id=c["id"],
                      kept_menu=(c["id"] == "yacht_menu_startstop")))
    return D


def items(Ds):
    return [(d["F"], d["truth"], d["types"]) for d in Ds], [d["group"] for d in Ds]


# ------------------------------------------------------------------------------------------------ metrics

class Acc:
    K = ("n", "nconf", "wrong", "conf_a", "wrong_a", "abst", "halt", "ta", "pa", "tpa", "ti", "pi", "tpi", "tp_", "pp", "tpp")

    def __init__(self):
        self.v = dict.fromkeys(self.K, 0)
        self.P = []
        self.T = []

    def add(self, d, roles, pa):
        v = self.v
        m = d["score"].copy(); m[0] = False
        ty = np.array(list(d["types"]))[m]
        tr = d["truth"][m]
        ro = np.array(roles)[m]
        p = pa[m]
        self.P.append(p); self.T.append(tr)
        pred = np.isin(ro, ["I", "P"])
        v["n"] += len(tr)
        nh = ro != "HALT"
        conf = ((p >= 0.8) | (p <= 0.2)) & nh
        v["nconf"] += int(conf.sum())
        v["wrong"] += int((conf & (((p >= 0.8) & ~tr) | ((p <= 0.2) & tr))).sum())
        v["conf_a"] += int((pred).sum()); v["wrong_a"] += int((pred & ~tr).sum())
        v["abst"] += int((ro == "?").sum()); v["halt"] += int((ro == "HALT").sum())
        v["ta"] += int(tr.sum()); v["pa"] += int(pred.sum()); v["tpa"] += int((tr & pred).sum())
        tI = ty == "I"; pI = ro == "I"
        v["ti"] += int(tI.sum()); v["pi"] += int(pI.sum()); v["tpi"] += int((tI & pI).sum())
        tP = tr & ~tI; pP = ro == "P"
        v["tp_"] += int(tP.sum()); v["pp"] += int(pP.sum()); v["tpp"] += int((tP & pP).sum())

    def op_point(self, prec=0.9):
        P = np.concatenate(self.P); T = np.concatenate(self.T)
        best = None
        for th in np.arange(0.3, 0.96, 0.025):
            pr = P >= th
            if pr.sum() < 5:
                continue
            tp = (pr & T).sum()
            if tp / pr.sum() >= prec:
                best = (th, tp / max(T.sum(), 1), tp / pr.sum())
                break
        return best

    def row(self, label):
        v = self.v
        r = lambda a, b: a / max(b, 1)
        op = self.op_point()
        ops = "%.2f: R %.2f P %.2f" % op if op else "none reaches P 0.90"
        return "| %s | %d | %d | %.3f | %.3f | %d | %.2f / %.2f | %d | %.2f / %.2f | %.1f%% | %.1f%% | %.1f%% | %s |" % (
            label, v["n"], v["ta"], r(v["tpa"], v["ta"]), r(v["tpa"], v["pa"]), v["ti"], r(v["tpi"], v["ti"]), r(v["tpi"], v["pi"]),
            v["tp_"], r(v["tpp"], v["tp_"]), r(v["tpp"], v["pp"]), 100 * r(v["wrong"], v["nconf"]), 100 * r(v["wrong_a"], v["conf_a"]),
            100 * r(v["abst"] + v["halt"], v["n"]), ops)


HEAD = ("| set | frames | truth anchors | anchor recall | anchor precision | I truth | I recall / prec | P-anchor truth | "
        "P-anchor recall / prec | confident-wrong | wrong among called anchors | abstain+HALT | high-precision op. point (thr: recall, precision) |\n"
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|\n")


def native(d):
    return d["family"] == "native"


def run_lead(D, lead):
    """returns dict id -> (roles, pa, pi, detector.last) using leave-one-content-out models; plus per-family accumulators."""
    out = {}
    groups = sorted(set(d["group"] for d in D if d["family"] in ("native", "scaled")))
    for g in groups:
        nat = [d for d in D if native(d) and d["group"] != g]
        scl = [d for d in D if d["family"] == "scaled" and d["group"] != g]
        it, gr = items(nat)
        full = a3.Detector3(lead, gridfree=False).fit(it, gr)
        it2, gr2 = items(nat + scl)
        gf = a3.Detector3(lead, gridfree=True).fit(it2, gr2)
        for d in D:
            if d["group"] != g and d.get("group2") != g:
                continue
            if native(d):
                r, pa, pi = full.predict(d["F"]); out[d["id"]] = (r, pa, pi, full.last, "full")
                r2, pa2, pi2 = gf.predict(d["F"]); out[d["id"] + "#gf"] = (r2, pa2, pi2, gf.last, "gridfree")
            elif d["family"] == "scaled":
                r, pa, pi = gf.predict(d["F"]); out[d["id"]] = (r, pa, pi, gf.last, "gridfree")
            elif d["family"] == "overlay":
                if d.get("group2"):
                    continue
                r, pa, pi = full.predict(d["F"]); out[d["id"]] = (r, pa, pi, full.last, "full")
    for d in D:
        if d["family"] == "overlay" and d.get("group2"):
            tr = [x for x in D if native(x) and x["group"] not in (d["group"], d["group2"])]
            it, gr = items(tr)
            full = a3.Detector3(lead, gridfree=False).fit(it, gr)
            r, pa, pi = full.predict(d["F"]); out[d["id"]] = (r, pa, pi, full.last, "full")
    return out


def lock_stats(d, res):
    r, pa, pi, last, mode = res
    st = last["state"]; why = last["why"]
    n = len(st)
    out = {"locked_share": float((st >= 2).mean())}
    reasons = [x for x in last["reason"] if x]
    out["resets"] = sum(1 for x in reasons if x.startswith("lock_reset"))
    out["halt_frames"] = int(sum(1 for x in r if x == "HALT"))
    return out


def family_tables(D, res, lead):
    lines = []
    groups = [("x265 (native)", lambda d: native(d) and d["codec"] == "x265", "full"),
              ("x264 (native)", lambda d: native(d) and d["codec"] == "x264", "full"),
              ("av1 (native)", lambda d: native(d) and d["codec"] == "av1", "full"),
              ("native 4K only (x265/x264/av1)", lambda d: native(d) and d["c"]["w"] >= 3840, "full"),
              ("scaled 4K (grid-free)", lambda d: d["family"] == "scaled", "full"),
              ("native, grid-free features", lambda d: native(d), "#gf")]
    lines.append(HEAD.rstrip())
    for label, sel, key in groups:
        a = Acc()
        for d in D:
            if sel(d):
                rr = res.get(d["id"] + ("#gf" if key == "#gf" else ""))
                if rr is None:
                    continue
                a.add(d, rr[0], rr[1])
        if a.v["n"]:
            lines.append(a.row(label))
    return "\n".join(lines)


def event_rows(D, res0, res2):
    L = ["| row | version | recall (all scored) | locked share | lock resets | HALT frames | notes |", "|---|---|---|---|---|---|---|"]
    byid = {d["id"]: d for d in D}

    def rec(d, rr):
        a = Acc(); a.add(d, rr[0], rr[1])
        v = a.v
        return v["tpa"] / max(v["ta"], 1), v["tpa"] / max(v["pa"], 1)

    for rid, base in (("bos_r25_subs", "bos_r25"), ("bos_r25_menu_panel", "bos_r25"), ("tosdark_r25_blend", "tosdark_r25"),
                      ("yacht_menu_startstop", None)):
        d = byid.get(rid)
        if d is None:
            continue
        for lead, res in ((2, res2), (0, res0)):
            rr = res.get(rid)
            if rr is None:
                continue
            r_, p_ = rec(d, rr)
            ls = lock_stats(d, rr)
            note = ""
            if base and base in byid and base in res:
                b_r, b_p = rec(byid[base], res[base])
                note = "clean base: recall %.2f / precision %.2f" % (b_r, b_p)
            if rid == "yacht_menu_startstop":
                st = rr[3]["state"]
                ev = dict((k, v) for v, k in d["events"])
                ms, rs = ev.get("menu_start"), ev.get("stream_resume")
                if ms is not None and rs is not None:
                    pre = st[max(ms - 1, 0)]
                    after = [t for t in range(rs, len(st)) if st[t] >= 2]
                    relock = (after[0] - rs) if after else None
                    seg = np.arange(len(st)) >= rs
                    m = d["score"] & seg
                    ro = np.array(rr[0]); tr = d["truth"]
                    pred = np.isin(ro, ["I", "P"])
                    rec_after = (tr & pred & m).sum() / max((tr & m).sum(), 1)
                    note = ("locked before menu: %s; role at menu frame: %s (%s); first frame after resume: %s (%s); relock after %s frames; recall "
                            "after resume %.2f" % ("yes" if pre >= 2 else "no", ro[ms], rr[3]["why"][ms], ro[rs], rr[3]["why"][rs],
                                                  relock, rec_after))
            if rid == "tosdark_r25_blend" and lead == 2:
                per = rr[3]["period"]
                lk = per[rr[3]["state"] >= 2]
                note += "; median locked period %.1f output frames (source P spacing ~4-5 x 2.5)" % (np.median(lk) if len(lk) else float("nan"))
            L.append("| %s | %s | %.2f | %.2f | %d | %d | %s |" % (rid, "lead 2" if lead else "causal", r_, ls["locked_share"],
                                                             ls["resets"], ls["halt_frames"], note))
    return "\n".join(L)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["extract", "score", "all"])
    ap.add_argument("--workers", type=int, default=3)
    ap.add_argument("--delete-yuv", action="store_true")
    ap.add_argument("--out", default=os.path.join(ADIR, "SUMMARY-anchors-v3.md"))
    a = ap.parse_args(argv)
    if a.cmd in ("extract", "all"):
        do_extract(a.workers, a.delete_yuv)
        if a.cmd == "extract":
            return 0
    D = load_all()
    nat = [d for d in D if native(d)]
    lines = ["# ANCHORS-v3 - SUMMARY (cadence-lock detector)", "",
             "Truth: I, or QP <= local-min(QP, +-2 frames) + 1 (overlay/blend rows: source truth, blend rows snapped to the nearer source "
             "frame within 0.2 else non-anchor). Frame 0 and menu frames excluded. Decision: anchor if P >= %.2f, non-anchor if <= %.2f, "
             "else abstain (a miss). Confident = P >= 0.8 or <= 0.2. Leave-one-content-out (all rungs/codecs/rescalings of the held-out "
             "content are excluded from training); thresholds were tuned on these folds, so numbers are optimistic. %d cases "
             "(%d native, %d scaled, %d overlay/rate rows)." % (av.HI, av.LO, len(D), len(nat),
                                                                sum(d["family"] == "scaled" for d in D),
                                                                sum(d["family"] == "overlay" for d in D)), ""]
    R = {}
    for lead, title in ((2, "Lead-2 (frames <= t+2)"), (0, "Causal (frames <= t)")):
        res = run_lead(D, lead)
        R[lead] = res
        lines += ["## " + title, "", family_tables(D, res, lead), ""]
        det_any = [d for d in D if d["id"] in res and native(d)]
        # per-case
        lines.append("<details><summary>per case</summary>\n\n" + HEAD.rstrip())
        for d in D:
            rr = res.get(d["id"])
            if rr:
                a_ = Acc(); a_.add(d, rr[0], rr[1]); lines.append(a_.row(d["id"]))
        lines.append("\n</details>\n")
    lines += ["## Overlay, menu and rate-conversion rows (lock behaviour)", "", event_rows(D, R[0], R[2]), ""]
    lines.append("\n" + END)
    open(a.out, "w", encoding="utf8").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
