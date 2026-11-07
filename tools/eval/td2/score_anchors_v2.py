# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Scorer for anchors_v2 (S-13): extract features (cached), leave-one-clip-out training, per-codec I / P-anchor scoring,
cadence-repeat test. Truth anchor = I, or QP <= local-min(QP, +-2 frames) + 1; raw I/P/B truth also reported. Frame 0 and
cadence repeats are never scored.

  python -I tools/eval/td2/score_anchors_v2.py extract [--workers 3]
  python -I tools/eval/td2/score_anchors_v2.py score   [--out D:/codex/td2-study/anchors/SUMMARY-anchors.md]
  python -I tools/eval/td2/score_anchors_v2.py cadence
  python -I tools/eval/td2/score_anchors_v2.py all     (extract + cadence build + score + SUMMARY with end marker)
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

STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")
ADIR = os.path.join(STUDY, "anchors")
FEAT = os.path.join(ADIR, "feat")
END = "ANCHORS-SUMMARY-END"
CONF_HI, CONF_LO = 0.8, 0.2
WIN = int(os.environ.get("TD2_ANCHOR_WIN", "2"))


def all_cases():
    cs = json.load(open(os.path.join(STUDY, "data", "data.json")))["cases"]
    cs = [c for c in cs if not c["id"].startswith("synth")]     # synth_* belongs to the kit's own corpus (truth differs)
    for c in cs:
        c["codec"] = "x265"
    p = os.path.join(ADIR, "cases.json")
    if os.path.isfile(p):
        cs += json.load(open(p))["cases"]
    return cs


def _extract_one(c):
    out = os.path.join(FEAT, c["id"] + ".npz")
    if os.path.isfile(out):
        return c["id"], 0.0
    t = time.time()
    F = av.extract_case(c["coded"], c["w"], c["h"], c["frames"])
    av.save_feat(out, F)
    return c["id"], time.time() - t


def do_extract(workers):
    os.makedirs(FEAT, exist_ok=True)
    cs = all_cases()
    with mp.Pool(workers) as p:
        for cid, dt in p.imap_unordered(_extract_one, cs):
            print("features", cid, "%.0fs" % dt, flush=True)


# ------------------------------------------------------------------------------------------------ scoring

def rates(tp, nt, npred):
    return tp / max(nt, 1), tp / max(npred, 1)


class Acc:
    def __init__(self):
        self.v = dict(n=0, nconf=0, wrong=0, wrong_anchor_conf=0, anchor_conf=0, abst=0,
                      ta=0, pa=0, tpa=0, ti=0, pi=0, tpi=0, tp_=0, pp=0, tpp=0, rawI=0, rawI_hit=0, rawP=0, rawP_hit=0,
                      rawR=0, rawR_hit=0, rawb=0, rawb_false=0)

    def add(self, types, ref, truth, roles, pa):
        v = self.v
        sl = slice(1, None)
        ty = np.array(list(types))[sl]
        rf = np.array(list(ref))[sl]
        tr = np.asarray(truth)[sl]
        ro = np.array(roles)[sl]
        p = np.asarray(pa)[sl]
        pred_a = np.isin(ro, ["I", "P"])
        v["n"] += len(tr)
        conf = (p >= CONF_HI) | (p <= CONF_LO)
        v["nconf"] += int(conf.sum())
        v["wrong"] += int((conf & (((p >= CONF_HI) & ~tr) | ((p <= CONF_LO) & tr))).sum())
        v["anchor_conf"] += int((p >= CONF_HI).sum())
        v["wrong_anchor_conf"] += int(((p >= CONF_HI) & ~tr).sum())
        v["abst"] += int((ro == "?").sum())
        v["ta"] += int(tr.sum()); v["pa"] += int(pred_a.sum()); v["tpa"] += int((tr & pred_a).sum())
        tI = ty == "I"; pI = ro == "I"
        v["ti"] += int(tI.sum()); v["pi"] += int(pI.sum()); v["tpi"] += int((tI & pI).sum())
        tP = tr & ~tI; pP = ro == "P"
        v["tp_"] += int(tP.sum()); v["pp"] += int(pP.sum()); v["tpp"] += int((tP & pP).sum())
        v["rawI"] += int(tI.sum()); v["rawI_hit"] += int((tI & pred_a).sum())
        isP = ty == "P"
        v["rawP"] += int(isP.sum()); v["rawP_hit"] += int((isP & pred_a).sum())
        isR = (ty == "B") & (rf == "B")
        v["rawR"] += int(isR.sum()); v["rawR_hit"] += int((isR & pred_a).sum())
        isb = (ty == "B") & (rf != "B")
        v["rawb"] += int(isb.sum()); v["rawb_false"] += int((isb & pred_a).sum())

    def row(self, label):
        v = self.v
        ra, pra = rates(v["tpa"], v["ta"], v["pa"])
        ri, pri = rates(v["tpi"], v["ti"], v["pi"])
        rp, prp = rates(v["tpp"], v["tp_"], v["pp"])
        cw = v["wrong"] / max(v["nconf"], 1)
        cwa = v["wrong_anchor_conf"] / max(v["anchor_conf"], 1)
        return "| %s | %d | %d/%d | %.3f | %.3f | %d | %.2f / %.2f | %d | %.2f / %.2f | %.1f%% | %.1f%% | %.1f%% |" % (
            label, v["n"], v["ta"], v["pa"], ra, pra, v["ti"], ri, pri, v["tp_"], rp, prp, 100 * cw, 100 * cwa,
            100 * v["abst"] / max(v["n"], 1))


HEAD = ("| set | frames | anchors truth/pred | anchor recall | anchor precision | I truth | I recall / prec | "
        "P-anchor truth | P-anchor recall / prec | confident-wrong | wrong among conf. anchors | abstain |\n"
        "|---|---|---|---|---|---|---|---|---|---|---|---|\n")


def load_all():
    cs = all_cases()
    D = []
    for c in cs:
        p = os.path.join(FEAT, c["id"] + ".npz")
        if not os.path.isfile(p):
            continue
        F = av.load_feat(p)
        n = len(F["Eall"])
        types = c["types"][:n]
        qp = c["qp"][:n]
        assert len(c["types"]) >= n and len(qp) == n and c.get("ref_types"), c["id"]
        D.append(dict(c=c, F=F, n=n, types=types, ref=c["ref_types"][:n] if c.get("ref_types") else types,
                      qp=qp, truth=av.truth_anchor(qp, types, win=WIN), codec=c["codec"], clip=c["clip"]))
    return D


def loco(D, lead, train_codecs=None):
    clips = sorted(set(d["clip"] for d in D))
    res = []
    models = {}
    for cl in clips:
        tr = [d for d in D if d["clip"] != cl and (train_codecs is None or d["codec"] in train_codecs)]
        det = av.Detector(lead).fit([(d["F"], d["truth"], d["types"]) for d in tr], [d["clip"] for d in tr])
        models[cl] = det
        for d in D:
            if d["clip"] != cl:
                continue
            roles, pa, pi = det.predict(d["F"])
            res.append((d, roles, pa))
    return res, models


def sweep_table(res):
    out = ["Operating points (decision threshold on P(anchor); abstain none; recall / precision / predicted share):", "",
           "| codec | " + " | ".join("thr %.1f" % th for th in (0.4, 0.5, 0.6, 0.7, 0.8, 0.9)) + " |", "|---|---|---|---|---|---|---|"]
    for cdc in ("x265", "x264", "av1"):
        rr = [(d, pa) for d, r, pa in res if d["codec"] == cdc]
        if not rr:
            continue
        P = np.concatenate([pa[1:] for d, pa in rr]); T = np.concatenate([d["truth"][1:] for d, pa in rr])
        cells = []
        for th in (0.4, 0.5, 0.6, 0.7, 0.8, 0.9):
            pr = P >= th; tp = int((pr & T).sum())
            cells.append("%.2f / %.2f / %.2f" % (tp / max(int(T.sum()), 1), tp / max(int(pr.sum()), 1), pr.mean()))
        out.append("| %s | %s |" % (cdc, " | ".join(cells)))
    out.append("")
    return chr(10).join(out)


def section(D, lead, title, train_codecs=None):
    res, models = loco(D, lead, train_codecs)
    out = ["### " + title, "", HEAD.rstrip()]
    per = {}
    for d, roles, pa in res:
        per.setdefault(d["codec"], Acc()).add(d["types"], d["ref"], d["truth"], roles, pa)
    allacc = Acc()
    for d, roles, pa in res:
        allacc.add(d["types"], d["ref"], d["truth"], roles, pa)
    for cdc in ("x265", "x264", "av1"):
        if cdc in per:
            out.append(per[cdc].row(cdc))
    out.append(allacc.row("**all**"))
    out.append("")
    out.append(sweep_table(res))
    # raw type recall
    out.append("Raw truth recall (anchor-called): " + "; ".join(
        "%s I %.2f, P %.2f, ref-B %.2f (non-ref B called anchor %.1f%%)" % (
            cdc, a.v["rawI_hit"] / max(a.v["rawI"], 1), a.v["rawP_hit"] / max(a.v["rawP"], 1),
            a.v["rawR_hit"] / max(a.v["rawR"], 1), 100 * a.v["rawb_false"] / max(a.v["rawb"], 1)) for cdc, a in per.items()))
    out.append("")
    # per case
    out.append("<details><summary>per case</summary>\n\n" + HEAD.rstrip())
    for d, roles, pa in res:
        a = Acc(); a.add(d["types"], d["ref"], d["truth"], roles, pa)
        out.append(a.row(d["c"]["id"]))
    out.append("\n</details>\n")
    return "\n".join(out), res, models


# ------------------------------------------------------------------------------------------------ cadence

def build_pulldown(c, noisy):
    """2:3 pulldown of a 23.976p case to 59.94p: frame i repeated 3,2,3,2,... ; noisy: +-1 code on 30 % of the pixels of
    every repeat (capture-like), the first presentation of a frame stays exact."""
    w, h, fb = c["w"], c["h"], c["w"] * c["h"] * 3
    out = os.path.join(ADIR, "data", c["id"] + ("_pd2332n" if noisy else "_pd2332") + ".yuv")
    if os.path.isfile(out):
        return out
    rng = np.random.default_rng(7)
    ids = []
    with open(c["coded"], "rb") as f, open(out, "wb") as g:
        for i in range(min(c["frames"], c.get("n", c["frames"]))):
            b = f.read(fb)
            n = 3 if i % 2 == 0 else 2
            for r in range(n):
                if noisy and r > 0:
                    a = np.frombuffer(b, np.uint16).copy()
                    m = rng.random(w * h) < 0.3
                    a[:w * h][m] = np.clip(a[:w * h][m].astype(np.int32) + rng.choice([-1, 1], m.sum()), 0, 1023).astype(np.uint16)
                    g.write(a.tobytes())
                else:
                    g.write(b)
                ids.append(i)
    json.dump(ids, open(out + ".ids.json", "w"))
    return out


def do_cadence(D, models, lines):
    lines.append("## Cadence repeats (2:3 pulldown, 23.976p -> 59.94p)\n")
    lines.append("Repeats are detected (>= 99.5 % of pixels within tol of the last kept frame) and removed before history/features; "
                 "the detector sees unique frames only (S-13 / Q9). Models are the leave-clip-out ones (clip not in training).\n")
    lines.append("| case | tol | input frames | repeats found / true | unique frames lost (false repeat) | repeats called anchor | "
                 "unique roles identical to plain run | anchor recall (causal) | anchor recall (lead 2) |")
    lines.append("|---|---|---|---|---|---|---|---|---|")
    for cid in ("tosdark_r25", "cosdark_r25"):
        d = next((x for x in D if x["c"]["id"] == cid), None)
        if d is None:
            continue
        for noisy, tol in ((False, 0), (True, 1)):
            pdp = build_pulldown(d["c"], noisy)
            ids = json.load(open(pdp + ".ids.json"))
            nin = len(ids)
            F = av.extract_case(pdp, d["c"]["w"], d["c"]["h"], nin, dedupe_tol=tol)
            src = F["_src"]
            truth_first = {}
            for j, i in enumerate(ids):
                truth_first.setdefault(i, j)
            true_rep = nin - len(truth_first)
            kept_orig = [ids[s] for s in src]
            lost = len(set(range(d["n"])) - set(kept_orig))
            uniq_ok = len(src) - len(set(kept_orig))      # kept frames that are repeats of an already-kept original
            repeats_found = nin - len(src)
            row = []
            same = None
            called_rep = 0
            for lead in (0, 2):
                det = models[(d["clip"], lead)]
                roles, pa, pi = det.predict(F)
                # map to the plain-case index of each kept frame
                orig = np.array(kept_orig)
                tr = d["truth"][orig]
                ro = np.array(roles)
                seen = set(); dup = np.zeros(len(orig), bool)
                for j, o in enumerate(orig):
                    dup[j] = o in seen; seen.add(o)
                called_rep = max(called_rep, int((dup & np.isin(ro, ["I", "P"])).sum()))
                # frames removed as repeats get role 'R' by construction (never reach the classifier)
                roles_plain, _, _ = det.predict(d["F"])
                rp = np.array(roles_plain)[orig]
                same = float((ro == rp).mean())
                m = np.arange(len(ro)) > 0
                pred_a = np.isin(ro, ["I", "P"])
                row.append(float((tr & pred_a & m).sum() / max((tr & m).sum(), 1)))
            lines.append("| %s%s | %d | %d | %d / %d | %d | %d | %.1f%% | %.3f | %.3f |" % (
                cid, " (noisy repeats)" if noisy else "", tol, nin, repeats_found, true_rep, lost, called_rep, 100 * same, row[0], row[1]))
    lines.append("")
    # false-repeat rate on the coded corpus
    n0 = n1 = tot = a0 = a1 = 0
    for d in D:
        r0 = np.nan_to_num(d["F"]["rep0"][1:]) >= 0.995
        r1 = np.nan_to_num(d["F"]["rep1"][1:]) >= 0.995
        tr = d["truth"][1:]
        tot += len(r0); n0 += int(r0.sum()); n1 += int(r1.sum()); a0 += int((r0 & tr).sum()); a1 += int((r1 & tr).sum())
    lines.append("False repeats on the plain corpus (%d unique frames, none is a true repeat): tol 0 flags %d (%.2f %%, %d of them "
                 "truth anchors), tol 1 flags %d (%.2f %%, %d truth anchors).\n" % (tot, n0, 100 * n0 / tot, a0, n1, 100 * n1 / tot, a1))


def models_for(models, d, lead):
    # models were trained for both leads per held-out clip
    return models[(d["clip"], lead)] if (d["clip"], lead) in models else models[d["clip"]]


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["extract", "score", "cadence", "all"])
    ap.add_argument("--nocadence", action="store_true")
    ap.add_argument("--workers", type=int, default=3)
    ap.add_argument("--out", default=os.path.join(ADIR, "SUMMARY-anchors.md"))
    a = ap.parse_args(argv)
    if a.cmd in ("extract", "all"):
        do_extract(a.workers)
        if a.cmd == "extract":
            return 0
    D = load_all()
    lines = ["# Anchor detector v2 (S-13) - SUMMARY", "",
             "Truth anchor = I, or frame QP <= local-min(QP over +-%d frames) + 1" % WIN + " (x264: debug-log frame QP; SVT-AV1: base_q_idx/5; "
             "x265: --csv). Frame 0 excluded. Confident = P(anchor) >= 0.8 or <= 0.2; confident-wrong = wrong share of confident "
             "decisions. Decision: anchor if P >= %.2f, non-anchor if <= %.2f, else abstain (counts as a miss). Leave-one-clip-out "
             "(all rungs and codecs of the held-out clip are excluded from training). %d cases." % (av.HI, av.LO, len(D)), ""]
    tr_models = {}
    for lead, title in ((2, "Lead-2 (frames <= t+2)"), (0, "Causal (frames <= t)")):
        txt, res, models = section(D, lead, title)
        lines.append(txt)
        for k, v in models.items():
            tr_models[(k, lead)] = v
        if lead == 2:
            lead2_res = res
    txt, _, _ = section(D, 2, "Lead-2, trained on x265 only (codec generalisation: x264 / AV1 are unseen)", train_codecs=("x265",))
    lines.append(txt)
    txt, _, _ = section(D, 0, "Causal, trained on x265 only", train_codecs=("x265",))
    lines.append(txt)
    # truth composition
    comp = {}
    for d in D:
        t = d["types"][1:]
        s = comp.setdefault(d["codec"], dict(n=0, I=0, P=0, Pa=0, R=0, Ra=0, b=0, ba=0, ta=0))
        tr = d["truth"][1:]
        for ch, rf, x in zip(t, d["ref"][1:], tr):
            s["n"] += 1; s["ta"] += int(x)
            if ch == "I": s["I"] += 1
            elif ch == "P": s["P"] += 1; s["Pa"] += int(x)
            elif rf == "B": s["R"] += 1; s["Ra"] += int(x)
            else: s["b"] += 1; s["ba"] += int(x)
    lines.append("### Truth composition (frames 1..)\n")
    lines.append("| codec | frames | I | P (anchor by QP) | ref-B (anchor by QP) | non-ref B (anchor by QP) | truth anchors |")
    lines.append("|---|---|---|---|---|---|---|")
    for cdc, s in comp.items():
        lines.append("| %s | %d | %d | %d (%d) | %d (%d) | %d (%d) | %d (%.0f%%) |" % (
            cdc, s["n"], s["I"], s["P"], s["Pa"], s["R"], s["Ra"], s["b"], s["ba"], s["ta"], 100 * s["ta"] / s["n"]))
    lines.append("")
    if not a.nocadence:
        do_cadence(D, tr_models, lines)
    lines.append("\n" + END)
    open(a.out, "w", encoding="utf8").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
