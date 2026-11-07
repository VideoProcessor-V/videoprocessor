# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Anchor (I/P) detection for the TD2 kit: truth from encoder types, and a simple quality-pattern detector computed
ONLY from the decoded frames (per-frame coding evidence), scored against the truth (recall/precision).

Evidence per frame (luma, blocks of 16 px, trimmed means so moving/edge blocks do not dominate):
  f_detail   log fine-band energy E[(x - G1(x))^2]                      (anchors carry more fine detail than B)
  f_block    HEVC-grid blockiness proxy: mean |step| across the 8 px grid vs inside   (coarser QP -> larger)
  f_diff     log mean |x_t - x_{t-1}| (block-trimmed)                     (skip/copy runs vs refresh)
Detector (lead L frames, L=0 causal / L=2 lookahead): score s_t = z(f_detail) + z(f_block); t is an anchor when s_t is the
maximum of s over [t-2, t+L] and exceeds the median of s over [t-4, t+L] by delta x MAD. I vs P: an anchor whose f_diff
exceeds 1.6 x the median anchor f_diff is called I (refresh), else P. Frame 0 is always an anchor/I.
"""
import numpy as np

from kitlib import BLK, G, bmean, hb


def _trim_mean(x, lo=0.1, hi=0.9):
    v = np.sort(x.ravel())
    a, b = int(len(v) * lo), max(int(len(v) * hi), int(len(v) * lo) + 1)
    return float(v[a:b].mean())


def frame_features(C):
    T = len(C)
    out = dict(detail=np.zeros(T), block=np.zeros(T), diff=np.zeros(T), skip=np.zeros(T))
    for t in range(T):
        x = C[t]
        e = bmean(hb(x) ** 2)
        out["detail"][t] = np.log(_trim_mean(e) + 1e-3)
        dx = np.abs(np.diff(x, axis=1))
        w = dx.shape[1]
        cols = np.arange(w)
        edge = (cols % 8) == 7
        bs = (dx[:, edge].mean() - dx[:, ~edge].mean())
        out["block"][t] = bs
        if t > 0:
            ad_ = bmean(np.abs(x - C[t - 1]))
            out["diff"][t] = np.log(_trim_mean(ad_) + 1e-3)
            out["skip"][t] = float((ad_ < 1.0).mean())     # refresh/skip: share of blocks copied from the previous frame
        else:
            out["diff"][t] = np.nan
            out["skip"][t] = 0.0
    return out


def _z(v):
    v = np.asarray(v, float)
    s = np.nanstd(v)
    return (v - np.nanmean(v)) / (s if s > 1e-9 else 1.0)


SKIP_W = 0.5


def truth_anchor_flags(types, qp, win=3):
    """F5: truth anchor = I/P frame OR QP <= local minimum (+-win) + 1."""
    n = len(types)
    out = []
    for t in range(n):
        q = qp[t] if qp else None
        loc = [x for x in (qp[max(0, t - win):t + win + 1] if qp else []) if x is not None]
        out.append(types[t] in "IP" or (q is not None and loc and q <= min(loc) + 1.0))
    return out


def detect(feat, lead=2, delta=0.5):
    """returns string over {I,P,B} (display order). lead 0 = causal (past + current only)."""
    s = _z(feat["detail"]) + _z(feat["block"]) - SKIP_W * _z(feat["skip"])
    T = len(s)
    flags = np.zeros(T, bool)
    for t in range(T):
        a, b = max(0, t - 4), min(T, t + lead + 1)
        win = s[a:b]
        loc = s[max(0, t - 2):b]
        med = np.median(win)
        mad = 1.4826 * np.median(np.abs(win - med)) + 1e-6
        flags[t] = (s[t] >= loc.max() - 1e-12) and (s[t] > med + delta * mad)
    flags[0] = True
    d = np.where(flags, feat["diff"], np.nan)
    med_d = np.nanmedian(d[1:]) if np.isfinite(d[1:]).any() else 0.0
    ty = []
    for t in range(T):
        if not flags[t]:
            ty.append("B")
        elif t == 0 or (np.isfinite(feat["diff"][t]) and feat["diff"][t] > med_d + np.log(1.6)):
            ty.append("I")
        else:
            ty.append("P")
    return "".join(ty)


def score(truth, pred, truth_flags=None):
    """recall/precision of anchors (I|P) and of I, over all frames; confident-wrong = predicted anchor that is a B."""
    n = min(len(truth), len(pred))
    ta = np.array(truth_flags[:n] if truth_flags is not None else [c in "IP" for c in truth[:n]], bool)
    pa = np.array([c in "IP" for c in pred[:n]])
    ti = np.array([c == "I" for c in truth[:n]])
    pi = np.array([c == "I" for c in pred[:n]])
    ta[0] = pa[0] = ti[0] = pi[0] = False          # frame 0 excluded from scoring

    def rp(t, p):
        tp = int((t & p).sum())
        return (tp / max(int(t.sum()), 1), tp / max(int(p.sum()), 1))

    ra, pra = rp(ta, pa)
    ri, pri = rp(ti, pi)
    return dict(anchor_recall=ra, anchor_precision=pra, I_recall=ri, I_precision=pri,
                false_anchor_share=float((pa & ~ta).sum() / max(pa.sum(), 1)), n=n,
                truth_anchors=int(ta.sum()), pred_anchors=int(pa.sum()))
