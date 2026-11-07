# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Anchor detector v4 (study prototype): the v3 method with switchable parts, so the ablation can separate them, and a training
mask (frames that are neither positives nor negatives, e.g. ref-B under the structural truth, are dropped from every fit).
  feats : "v2" (v2 feature matrix only) | "v3" (v2 + flow residual + skip signature)
  s2    : "none" (stage 1 only) | "peak" (v2 local-peak context on the stage-1 score) | "lock" (v3 cadence lock)
Same causality as v3: the decision at t uses frames <= t + lead.
"""
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402
import anchors_v3 as a3  # noqa: E402


class Det4:
    def __init__(self, lead, feats="v3", s2="lock", gridfree=False, l2=3.0, thr=0.6, lthr=None, l2s2=None):
        self.lead, self.feats, self.s2, self.gridfree, self.l2, self.thr = lead, feats, s2, gridfree, l2, thr
        self.lthr = thr if lthr is None else lthr          # stage-1 score the lock itself counts as an anchor
        self.l2s2 = l2 if l2s2 is None else l2s2            # ridge strength of the stage-2 models
        self.uselock = s2 in ("lock", "peaklock")
        self._cache = {}

    def _X(self, F):
        k = id(F)
        if k not in self._cache:
            if self.feats == "v2":
                X, nm = av.feature_matrix(F, self.lead)
                if self.gridfree:
                    keep = [i for i, n in enumerate(nm) if not any(g in n for g in a3.GRID_NAMES)]
                    X = X[:, keep]
            else:
                X = a3.feature_matrix3(F, self.lead, self.gridfree)[0]
            self._cache[k] = (F, X)      # keep F alive so id(F) stays unique
        return self._cache[k][1]

    def _S(self, p1, F, pI=None):
        """stage-2 input matrix for p1 (+ lock bookkeeping)."""
        if self.s2 == "peak":
            return av.stage2_matrix(p1, 0), None
        z = av._logit(p1)
        st, off, per, atI, reason = a3.lock_run(p1, np.nan_to_num(F["cut1"]), F["halt"], self.lthr, pI)
        L = a3.lock_features(st, off, per, atI)
        S = np.hstack([z[:, None], L, z[:, None] * L[:, :1]])
        if self.s2 == "peaklock":
            S = np.hstack([av.stage2_matrix(p1, 0), S[:, 1:]])
        return S, (st, off, per, reason)

    def fit(self, items, groups):
        """items: (F, truth, types, mask); mask False rows (and frame 0) are excluded from every fit."""
        X = [self._X(F) for F, *_ in items]
        ya = [t.astype(float) for _, t, *_ in items]
        keep = []
        for (F, t, ty, m) in items:
            k = m.copy()
            k[0] = False
            keep.append(k)
        isI = [np.array([c == "I" for c in ty]).astype(float) for _, _, ty, _ in items]
        L2 = self.l2

        def cat(xs, ks):
            return np.vstack([x[k] for x, k in zip(xs, ks)])

        def cy(ys, ks):
            return np.concatenate([y[k] for y, k in zip(ys, ks)])

        self.m1 = av.Logit(L2).fit(cat(X, keep), cy(ya, keep))
        kI = [k & (t > 0.5) for k, t in zip(keep, ya)]
        self.mI0 = av.Logit(L2).fit(cat(X, kI), cy(isI, kI))
        if self.s2 == "none":
            self.mI = self.mI0
            return self
        oof, oofI = [], []
        for i in range(len(items)):
            tr = [j for j in range(len(items)) if groups[j] != groups[i]]
            m = av.Logit(L2).fit(cat([X[j] for j in tr], [keep[j] for j in tr]), cy([ya[j] for j in tr], [keep[j] for j in tr]))
            oof.append(m.proba(X[i]))
            if self.uselock:
                mi = av.Logit(L2).fit(cat([X[j] for j in tr], [kI[j] for j in tr]), cy([isI[j] for j in tr], [kI[j] for j in tr]))
                oofI.append(mi.proba(X[i]))
            else:
                oofI.append(None)
        S = []
        for p, pi_, it in zip(oof, oofI, items):
            p = p.copy()
            p[0] = 0.5
            S.append(self._S(p, it[0], pi_)[0])
        self.m2 = av.Logit(self.l2s2).fit(cat(S, keep), cy(ya, keep))
        if self.uselock:
            SI = [np.hstack([x, s]) for x, s in zip(X, S)]
            self.mI = av.Logit(L2).fit(cat(SI, kI), cy(isI, kI))
        else:
            self.mI = self.mI0
        return self

    def predict(self, F, hi=av.HI, lo=av.LO, i_thr=0.5):
        X = self._X(F)
        p1 = self.m1.proba(X)
        p1[0] = 0.5
        pI0 = self.mI0.proba(X)
        st = off = per = reason = None
        if self.s2 == "none":
            pa = p1
            pi = pI0
        else:
            S, lk = self._S(p1, F, pI0)
            pa = self.m2.proba(S)
            if self.uselock:
                st, off, per, reason = lk
                pi = self.mI.proba(np.hstack([X, S]))
            else:
                pi = pI0
        cut = np.nan_to_num(F["cut1"]) > 0.6
        halt = F["halt"] > 0
        roles, why = self._roles(pa, pi, cut, halt, st, off, hi, lo, i_thr)
        roles1, _ = self._roles(p1, pI0, cut, halt, None, None, hi, lo, i_thr)       # stage 1 only (before the second stage)
        if st is None:
            st = np.zeros(len(pa), int)
            off = np.full(len(pa), 99)
            per = np.zeros(len(pa))
            reason = [""] * len(pa)
        self.last = dict(state=st, off=off, period=per, reason=reason, why=why, p1=p1, roles1=roles1)
        return roles, pa, pi

    @staticmethod
    def _roles(pa, pi, cut, halt, st, off, hi, lo, i_thr):
        roles, why = [], []
        for t in range(len(pa)):
            if t == 0:
                roles.append("I"); why.append("stream_start")
            elif halt[t]:
                roles.append("HALT"); why.append("overlay_halt")
            elif cut[t]:
                roles.append("I"); why.append("cut_I")
            elif pa[t] >= hi:
                roles.append("I" if pi[t] >= i_thr else "P")
                why.append("pattern_predicted" if (st is not None and st[t] >= 2 and abs(off[t]) <= 1) else "pixel_confirmed")
            elif pa[t] <= lo:
                roles.append("b"); why.append("pixel_confirmed")
            else:
                roles.append("?"); why.append("weak_evidence")
        return roles, why
