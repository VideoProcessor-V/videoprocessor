# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Scorer for anchors v4. Differences from v3 (evaluation fixes):
  * TRUTH is the encoder's structure (I / P / R=ref-B / b), not QP. Anchor = I or P. Ref-B has its OWN row and is excluded from the
    hits and false positives of every anchor row (I, P, I+P, confident-wrong, abstain).
  * I and P-anchor are scored separately (I row: I called I; P row: P called P; "anchor" row: I or P called I or P).
  * FIXED training set; thresholds (0.60 / 0.40, confident 0.8 / 0.2) are fixed and not tuned on the reported rows.
    Held-out contents (the cosmos and meridian long clips, and the short cosmos clips) are never in training or tuning.
    Leave-one-content-out numbers (corpus + tos long) are labelled OPTIMISTIC (method choices were made looking at them).
  * Before-lock = the stage-1 score of the same detector (decision thresholds identical); after-lock = the final score.
  * Lock behaviour: time to first lock (s), resets per minute, locked share.
  python -I tools/eval/td2/score_anchors_v4.py final [--out D:/codex/td2-study/anchors/v4/SUMMARY-anchors-v4.md]
  python -I tools/eval/td2/score_anchors_v4.py exp   (corpus + tos-long LOCO table for method variants; no held-out rows)
"""
import argparse
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402
import anchors_v3 as a3  # noqa: E402
import anchors_v4 as a4  # noqa: E402
import anchors_v4_truth as tt  # noqa: E402
import anchors_v4_long as lg  # noqa: E402
import score_anchors_v3 as s3  # noqa: E402

V4 = os.path.join(s3.ADIR, "v4")
ENC = os.path.join(s3.ADIR, "enc")
END = "ANCHORS-V4-SUMMARY-END"
HELD_CONTENT = ("cosmos", "meridian")           # long clips (and cosdark short clips) that never enter training or tuning
CFG = dict(feats="v3", s2="peaklock", l2=10.0)                # method (chosen by the corpus + tos-long LOCO, see the summary)


# ------------------------------------------------------------------------------------------------ data

def corpus_classes():
    p = os.path.join(V4, "corpus_struct.json")
    cache = json.load(open(p)) if os.path.isfile(p) else {}
    cs = s3.all_cases()
    changed = False
    for c in cs:
        key = c.get("src_case") or c["id"]
        if c["id"] not in cache:
            cache[c["id"]] = tt.corpus_struct(c, ENC)
            changed = True
    if changed:
        json.dump(cache, open(p, "w"))
    return cache


def mk_row(d, cls_full, src):
    cls = np.array([cls_full[i] if i < len(cls_full) else "?" for i in src])
    d["cls"] = cls
    d["clsstr"] = "".join(cls)
    tr = np.isin(cls, ["I", "P"])
    if d.get("custom_truth") is not None:                      # overlay / blend rows: source truth, never ref-B
        tr = d["custom_truth"] & (cls != "R")
    d["truth4"] = tr
    d["mask4"] = (cls != "R") & (cls != "?")
    return d


def load_corpus():
    D = s3.load_all()
    st = corpus_classes()
    out = []
    for d in D:
        c = d["c"]
        d["custom_truth"] = d["truth"] if c.get("truth") is not None else None
        mk_row(d, st[c["id"]], d["F"]["_src"])
        d["fps"] = float(c.get("fps", 30.0))
        d["nin"] = int(d["F"]["_nin"][0])
        d["group"] = d["group"].replace("tosdark", "tos")
        d["content"] = d["group"]
        d["held"] = d["group"] == "cosdark"
        d["long"] = False
        out.append(d)
    return out


def load_long():
    out = []
    for c in lg.load_cases():
        p = os.path.join(lg.ADIR, "feat", c["id"] + ".npz")
        if not os.path.isfile(p):
            continue
        F = av.load_feat(p)
        d = dict(c=c, F=F, n=len(F["_src"]), id=c["id"], codec=c["codec"], family=c["family"], group=c["group"], content=c["content"],
                 score=np.ones(len(F["_src"]), bool), fps=float(c["fps"]), nin=int(F["_nin"][0]), custom_truth=None, events=[],
                 long=True, held=c["content"] in HELD_CONTENT)
        mk_row(d, c["cls"], F["_src"])
        out.append(d)
    return out


def native(d):
    return d["family"] == "native"


def item(d):
    return (d["F"], d["truth4"], d["clsstr"], d["mask4"])


# ------------------------------------------------------------------------------------------------ metrics

class Acc:
    """accumulates over cases for one (set, version). roles / p are the version's decision and anchor probability."""
    K = ("n", "nA", "tA", "pA", "tpA", "tI", "pI", "tpI", "tP", "pP", "tpP", "nR", "Rcalled", "Rnon", "Rabst", "nconf", "wrong", "abst",
         "frames_all")

    def __init__(self):
        self.v = dict.fromkeys(self.K, 0)

    def add(self, d, roles, p):
        v = self.v
        m = d["score"].copy()
        m[0] = False
        cls = d["cls"][m]
        ro = np.array(roles)[m]
        p = np.asarray(p)[m]
        A = (cls != "R") & (cls != "?")
        tI, tP = cls == "I", cls == "P"
        tA = tI | tP
        pI, pP = ro == "I", ro == "P"
        pA = pI | pP
        v["n"] += int(m.sum())
        v["nA"] += int(A.sum())
        v["tA"] += int(tA.sum()); v["pA"] += int((pA & A).sum()); v["tpA"] += int((tA & pA).sum())
        v["tI"] += int(tI.sum()); v["pI"] += int((pI & A).sum()); v["tpI"] += int((tI & pI).sum())
        v["tP"] += int(tP.sum()); v["pP"] += int((pP & A).sum()); v["tpP"] += int((tP & pP).sum())
        R = cls == "R"
        v["nR"] += int(R.sum()); v["Rcalled"] += int((R & pA).sum()); v["Rnon"] += int((R & (ro == "b")).sum())
        v["Rabst"] += int((R & np.isin(ro, ["?", "HALT"])).sum())
        nh = ro != "HALT"
        conf = ((p >= 0.8) | (p <= 0.2)) & nh & A
        v["nconf"] += int(conf.sum())
        v["wrong"] += int((conf & (((p >= 0.8) & ~tA) | ((p <= 0.2) & tA))).sum())
        v["abst"] += int((A & np.isin(ro, ["?", "HALT"])).sum())

    def row(self, label, ver):
        v = self.v

        def r(a, b):
            return "%.3f" % (a / b) if b else "n/a"
        return "| %s | %s | %d | %d | %s | %s | %d | %s / %s | %d | %s / %s | %d | %s | %s | %s |" % (
            label, ver, v["nA"], v["tA"], r(v["tpA"], v["tA"]), r(v["tpA"], v["pA"]),
            v["tI"], r(v["tpI"], v["tI"]), r(v["tpI"], v["pI"]), v["tP"], r(v["tpP"], v["tP"]), r(v["tpP"], v["pP"]),
            v["nR"], "%s called anchor / %s abstain" % (r(v["Rcalled"], v["nR"]), r(v["Rabst"], v["nR"])),
            "%.1f%%" % (100 * v["wrong"] / max(v["nconf"], 1)), "%.1f%%" % (100 * v["abst"] / max(v["nA"], 1)))


HEAD = ("| set | version | scored frames (excl. ref-B) | truth anchors (I+P) | anchor recall | anchor precision | I truth | I recall / prec | "
        "P-anchor truth | P-anchor recall / prec | ref-B frames | ref-B row | confident-wrong | abstain+HALT |\n"
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n")


def lock_stats(d, last):
    st = np.asarray(last["state"])
    reasons = [x for x in last["reason"] if x]
    nres = sum(1 for x in reasons if x in ("lock_reset_misses", "lock_reset_disagreement"))   # unforced resets (cuts/overlays excluded)
    first = np.where(st >= 2)[0]
    src = d["F"]["_src"]
    ttl = (src[first[0]] / d["fps"]) if len(first) else None
    minutes = max(d["nin"] / d["fps"] / 60.0, 1e-9)
    return dict(ttl=ttl, resets=nres, per_min=nres / minutes, locked=float((st >= 2).mean()), minutes=minutes)


def tables(D, res, sets):
    """res: id -> (roles, pa, pi, last). sets: [(label, select)]. -> markdown (before / after rows) + lock table."""
    L = [HEAD.rstrip()]
    LK = ["| set | cases | median time to first lock | never locked | locked share | lock resets per minute |", "|---|---|---|---|---|---|"]
    for label, sel in sets:
        ds = [d for d in D if sel(d) and d["id"] in res]
        if not ds:
            continue
        ab, aa = Acc(), Acc()
        ls = []
        for d in ds:
            r, pa, pi, last = res[d["id"]]
            ab.add(d, last["roles1"], last["p1"])
            aa.add(d, r, pa)
            ls.append(lock_stats(d, last))
        L.append(ab.row(label, "before lock (stage 1)"))
        L.append(aa.row(label, "after lock / stage 2"))
        t = [x["ttl"] for x in ls if x["ttl"] is not None]
        mins = sum(x["minutes"] for x in ls)
        LK.append("| %s | %d | %s | %d | %.2f | %.2f |" % (label, len(ds), ("%.1f s" % np.median(t)) if t else "n/a", len(ls) - len(t),
                                                           np.mean([x["locked"] for x in ls]), sum(x["resets"] for x in ls) / mins))
    return "\n".join(L), "\n".join(LK)


def percase(D, res):
    L = [HEAD.rstrip()]
    for d in D:
        if d["id"] in res:
            r, pa, pi, last = res[d["id"]]
            ab, aa = Acc(), Acc()
            ab.add(d, last["roles1"], last["p1"])
            aa.add(d, r, pa)
            L.append(ab.row(d["id"], "before"))
            L.append(aa.row(d["id"], "after"))
    return "\n".join(L)


SETS = [("x265 (native)", lambda d: native(d) and d["codec"] == "x265" and d["c"]["w"] < 3840),
        ("x264 (native)", lambda d: native(d) and d["codec"] == "x264" and d["c"]["w"] < 3840),
        ("av1 (native)", lambda d: native(d) and d["codec"] == "av1" and d["c"]["w"] < 3840),
        ("native 4K (all codecs)", lambda d: native(d) and d["c"]["w"] >= 3840),
        ("scaled to 4K (grid-free)", lambda d: d["family"] == "scaled")]


# ------------------------------------------------------------------------------------------------ models

def fit_pair(pool, lead, cfg):
    nat = [d for d in pool if native(d)]
    scl = [d for d in pool if d["family"] == "scaled"]
    full = a4.Det4(lead, gridfree=False, **cfg).fit([item(d) for d in nat], [d["group"] for d in nat])
    gf = a4.Det4(lead, gridfree=True, **cfg).fit([item(d) for d in nat + scl], [d["group"] for d in nat + scl])
    return full, gf


def predict_into(res, ds, full, gf):
    for d in ds:
        det = gf if d["family"] == "scaled" else full
        r, pa, pi = det.predict(d["F"])
        res[d["id"]] = (r, pa, pi, dict(det.last))


def loco(D_eval, pool, lead, cfg):
    """leave-one-content-out: for each content group g the models are trained on the pool without g, then predict g's rows."""
    res = {}
    for g in sorted(set(d["group"] for d in D_eval)):
        tr = [d for d in pool if d["group"] != g]
        full, gf = fit_pair(tr, lead, cfg)
        predict_into(res, [d for d in D_eval if d["group"] == g], full, gf)
    return res


# ------------------------------------------------------------------------------------------------ runs

def exp(argv):
    """method variants on the corpus + tos-long LOCO (training set only; nothing held-out is read)."""
    D = [d for d in load_corpus() + load_long() if not d["held"] and d["family"] in ("native", "scaled")]
    variants = json.loads(argv[0]) if argv else {"base": CFG}
    print("rows: %d (%d long)" % (len(D), sum(d["long"] for d in D)), flush=True)
    for name, cfg in variants.items():
        t = time.time()
        res = loco(D, D, 2, cfg)
        md, lk = tables(D, res, SETS)
        print("### %s %s (%.0fs)\n%s\n%s\n" % (name, json.dumps(cfg), time.time() - t, md, lk), flush=True)


def final(out):
    t0 = time.time()
    corpus = load_corpus()
    long_ = load_long()
    D = corpus + long_
    train = [d for d in D if not d["held"] and d["family"] in ("native", "scaled")]
    held = [d for d in D if d["held"]]
    seen_long = [d for d in long_ if not d["held"]]
    L = ["# ANCHORS-v4 - SUMMARY", "",
         "Method: features %s, second stage %s (v3 lock available as the `lock` variant, see the ablation). Truth = encoder structure "
         "(I / P / ref-B / b); anchor = I or P; ref-B has its own row and is excluded from the hits and false positives of every anchor "
         "row. Decision: anchor if P >= 0.60, non-anchor if <= 0.40, else abstain (a miss in recall, not a false positive). Confident = "
         "P >= 0.8 or <= 0.2. Targets (unchanged): recall >= 0.95, precision >= 0.90, confident-wrong <= 2%%, per codec. Fixed training "
         "set: %d rows (corpus rows + tos long clips; cosdark and every cosmos / meridian row excluded). Thresholds were fixed before "
         "the held-out rows were read." % (CFG["feats"], CFG["s2"], len(train)), "",
         "Caveats: (1) the 0.6/0.4 thresholds and ridge defaults come from v2/v3, which were tuned on corpus folds that included the cosdark "
         "short clips, so cosdark is NOT clean for thresholds; the cosmos and meridian long clips are clean. (2) Held-out is thin: meridian "
         "is one footage at 3 rates/geometries, cosmos one clip; set 'native 4K' held = meridian 4K x265 only, 'scaled' held = meridian "
         "x264 only. (3) Long-clip features are extracted without de-duplication, so every truth frame is scored. (4) Confident-wrong is "
         "computed on the score, not the role (a cut-forced I role is not judged by it). (5) Overlay / menu / rate-conversion rows of v3 "
         "were not re-run in v4. (6) Posteriors come from a class-balanced logistic model, not calibrated probabilities.", ""]
    ab = os.path.join(V4, "ablation.md")
    if os.path.isfile(ab):
        L += ["## Ablation (cached v3 features, v3 QP truth, optimistic LOCO, native non-4K-x264/av1 rows)", "", open(ab, encoding="utf8").read(), ""]
    for lead, title in ((2, "Lead-2 (frames <= t+2)"), (0, "Causal (frames <= t)")):
        full, gf = fit_pair(train, lead, CFG)
        res = {}
        predict_into(res, held, full, gf)
        md, lk = tables(held, res, SETS)
        md2, _ = tables(held, res, [("content %s" % c_, (lambda d, c_=c_: d["content"] == c_ and d["long"])) for c_ in HELD_CONTENT] +
                        [("cosdark short clips (x265)", lambda d: not d["long"])])
        L += ["## HELD-OUT, %s (cosmos / meridian long clips and cosdark short clips; never trained or tuned)" % title, "", md, "",
              "Per held-out content (frame-pooled; meridian = mer30 + mer60 + mer4k + scaled copy of the same footage, cosmos = one clip):", "", md2, "",
              "Lock behaviour (resets = unforced resets only: miss streak or sustained disagreement; cut / overlay resets excluded; "
              "locked share counts held states too):", "", lk, "",
              "<details><summary>held-out per case</summary>\n\n" + percase(held, res) + "\n\n</details>\n"]
        res2 = {}
        predict_into(res2, seen_long, full, gf)
        L += ["### tos long clips (a film the training corpus also contains; trained on, NOT held out; shown for reference)", "",
              tables(seen_long, res2, SETS)[0], ""]
        print("held-out lead %d done %.0fs" % (lead, time.time() - t0), flush=True)
    # optimistic leave-one-content-out over the whole training set (+ overlay rows with the model of the other contents)
    ev = [d for d in D if not d["held"] and d["family"] in ("native", "scaled")]
    for lead, title in ((2, "Lead-2"), (0, "Causal")):
        res = loco(ev, train, lead, CFG)
        md, lk = tables(ev, res, SETS)
        L += ["## OPTIMISTIC leave-one-content-out, %s (corpus + tos long; method choices were made looking at these)" % title, "", md, "",
              lk, ""]
        print("loco lead %d done %.0fs" % (lead, time.time() - t0), flush=True)
    L.append("\n" + END)
    open(out, "w", encoding="utf8").write("\n".join(L) + "\n")
    print("wrote", out, "%.0fs" % (time.time() - t0), flush=True)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["final", "exp"])
    ap.add_argument("--out", default=os.path.join(V4, "SUMMARY-anchors-v4.md"))
    ap.add_argument("rest", nargs="*")
    a = ap.parse_args(argv)
    if a.cmd == "exp":
        exp(a.rest)
    else:
        final(a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
