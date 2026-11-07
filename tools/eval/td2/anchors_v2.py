# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Stage-0 anchor detector v2 (offline study prototype, S-13): anchors (the encoder's high-quality reference frames:
I, P, ref-B at low QP) from DECODED PIXELS ONLY.

Per-frame evidence (luma, 8x8 blocks; extract_case):
  QP proxies   : B8/B4   blockiness at the dominant 8/4 px grid phase, flat areas only, relative to the in-block gradient
                 dead    share of ~zero AC coefficients of the 8x8 DCT on flat blocks (quantisation zero-pattern)
                 hfr     median log(high-band / low-band) 8x8 DCT energy (quantiser roll-off)
  detail       : Eflat/Eall   log fine-band energy (flat / all blocks)
  pair terms   : for k = 1, 2, 4 back: dE_k (median log fine-energy step over blocks whose low-pass matches, i.e. the
                 temporal quality step normalised by content/motion), mad_k (mean abs difference), msh_k (matched share =
                 motion proxy)
  refresh/skip : copy_k, k = 1..8: share of 8x8 blocks equal within 1 code to frame t-k (skip/copy evidence)
  cut1         : share of blocks whose low-pass changed by > 24 codes vs t-1 (scene cut)
Relative, never clip z-scores: pair terms are differences between frames of the same clip region; absolute terms are
normalised by the median over the local window [t-4, t+L]. Cadence repeats are detected (copy of the last kept frame
within tol on >= 99.5 % of pixels) and removed from the stream before any history is formed; they are never labelled.

detect(F, lead): lead 0 = causal (frames <= t), lead 2 = frames <= t+2. A logistic model (numpy, trained
leave-one-clip-out in the scorer) gives P(anchor) and P(I | anchor); output roles I / P / b (non-anchor) / ? (abstain).
"""
import json
import os
import sys

import numpy as np

import cv2

cv2.setNumThreads(1)
HERE = os.path.dirname(os.path.abspath(__file__))

BS = 8
_D = np.array([[np.sqrt(1 / 8) if u == 0 else np.sqrt(2 / 8) * np.cos((2 * x + 1) * u * np.pi / 16) for x in range(8)]
               for u in range(8)], np.float32)
_UV = np.add.outer(np.arange(8), np.arange(8))
LOW = (_UV >= 1) & (_UV <= 2)
HIGH = _UV >= 6
AC = _UV >= 1
PAIRS = (1, 2, 4)
COPYK = tuple(range(1, 9))


def _blk(x):
    h, w = x.shape
    gh, gw = h // BS, w // BS
    return x[:gh * BS, :gw * BS].reshape(gh, BS, gw, BS)


def _bmean(x):
    return _blk(x).mean(axis=(1, 3))


def _trim(v, lo=0.1, hi=0.9):
    v = np.sort(np.asarray(v).ravel())
    a, b = int(len(v) * lo), max(int(len(v) * hi), int(len(v) * lo) + 1)
    return float(v[a:b].mean())


def _G(x, s):
    return cv2.GaussianBlur(x, (0, 0), s, borderType=cv2.BORDER_REPLICATE)


def read_frame(f, w, h):
    fb = w * h * 3
    b = f.read(fb)
    if len(b) < fb:
        return None
    return np.frombuffer(b[:w * h * 2], np.uint16).reshape(h, w).astype(np.float32)


class FrameInfo:
    """per-frame data kept in the history ring (block level + the pixels needed for pair terms)."""

    def __init__(self, x):
        self.x = x
        self.L2 = _G(x, 2.0)
        fine = x - _G(x, 1.0)
        self.e = _bmean(fine * fine)
        gx = cv2.Sobel(self.L2, cv2.CV_32F, 1, 0, ksize=3) / 8.0
        gy = cv2.Sobel(self.L2, cv2.CV_32F, 0, 1, ksize=3) / 8.0
        self.g = _bmean(np.sqrt(gx * gx + gy * gy))
        self.flat = self.g < 1.5
        self.valid = np.ones_like(self.flat)     # blocks not excluded as overlay (set by the v3 extractor before use)


def _fold_excess(prof, cnt):
    ok = cnt > 0
    if ok.sum() < len(prof):
        return 0.0
    m = prof / cnt
    best = 0.0
    for p in range(len(m)):
        o = np.delete(m, p).mean()
        best = max(best, m[p] / max(o, 1e-3) - 1.0)
    return float(best)


def abs_features(fi):
    x = fi.x
    h, w = x.shape
    flat = fi.flat & fi.valid
    nflat = int(flat.sum())
    out = {}
    out["Eall"] = float(np.log(_trim(fi.e[fi.valid]) + 0.05)) if fi.valid.any() else np.nan
    out["Eflat"] = float(np.median(np.log(fi.e[flat] + 0.05))) if nflat >= 20 else np.nan
    # blockiness at the grid phase (flat pixels only, abs steps clipped so real edges do not dominate)
    fpx = np.kron(flat.astype(np.uint8), np.ones((BS, BS), np.uint8)).astype(bool)
    fpx = np.pad(fpx, ((0, h - fpx.shape[0]), (0, w - fpx.shape[1])), mode="edge")
    for name, per in (("B8", 8), ("B4", 4)):
        res = []
        for ax in (1, 0):
            d = np.abs(np.diff(x, axis=ax))
            m = (fpx[:, 1:] & fpx[:, :-1]) if ax == 1 else (fpx[1:, :] & fpx[:-1, :])
            cap = 4.0 * float(np.median(d[m])) + 1.0 if m.any() else 4.0
            d = np.minimum(d, cap) * m
            n = d.shape[ax]
            idx = (np.arange(n) + 1) % per
            s = d.sum(axis=1 - ax)
            c = m.sum(axis=1 - ax)
            prof = np.array([s[idx == p].sum() for p in range(per)])
            cnt = np.array([c[idx == p].sum() for p in range(per)], float)
            res.append(_fold_excess(prof, cnt))
        out[name] = float(np.mean(res))
    # DCT zero-pattern on flat blocks, quantiser roll-off on all (every 2nd block each way)
    B = _blk(x)[::2, ::2].reshape(-1, 8, 8)
    fsel = flat[::2, ::2].reshape(-1)
    C = np.einsum("ij,njk,lk->nil", _D, B - B.mean(axis=(1, 2), keepdims=True), _D, optimize=True)
    C2 = C * C
    if fsel.sum() >= 10:
        out["dead"] = float((np.abs(C[fsel][:, AC]) < 1.0).mean())
    else:
        out["dead"] = np.nan
    el = C2[:, LOW].mean(axis=1)
    eh = C2[:, HIGH].mean(axis=1)
    ok = el > 1.0
    out["hfr"] = float(np.median(np.log((eh[ok] + 0.01) / el[ok]))) if ok.sum() >= 20 else np.nan
    return out


def pair_features(a, b, k):
    """a = current FrameInfo, b = frame t-k."""
    d = np.abs(a.x - b.x)
    r = {}
    bm = _blk(d).max(axis=(1, 3))
    v = a.valid & b.valid
    if not v.any():
        v = np.ones_like(v)
    r["copy"] = float((bm <= 1.0)[v].mean())
    r["mad"] = float(np.log(_trim(_bmean(d)[v]) + 1e-3))
    lp = _bmean(np.abs(a.L2 - b.L2))
    match = lp < 1.5
    r["msh"] = float(match[v].mean())
    # re-coded blocks only: exact-copy (skip) blocks carry a zero step by construction and would pin the median at 0
    sel = match & (bm > 1.0) & (a.e > 0.05) & (b.e > 0.05) & v
    r["dE"] = float(np.median(np.log(a.e[sel] + 0.05) - np.log(b.e[sel] + 0.05))) if sel.sum() >= 0.02 * sel.size else np.nan
    r["nsel"] = float(sel.mean())
    if k == 1:
        r["cut1"] = float((lp > 24.0).mean())
        r["rep0"] = float((d == 0).mean())
        r["rep1"] = float((d <= 1.0).mean())
    return r


def extract_case(coded, w, h, nframes, dedupe_tol=None, progress=None):
    """-> dict name -> float array (T,). dedupe_tol (0/1): cadence repeats (>= 99.5 % of pixels within tol codes of the
    last kept frame) are dropped before any history is formed; F['_src'] maps unique index -> input index, F['_nin']."""
    F = {}
    src = []
    T = nframes

    def put(n, t, v):
        if n not in F:
            F[n] = np.full(T, np.nan)
        F[n][t] = v

    ring = []
    nin = 0
    with open(coded, "rb") as f:
        for i in range(T):
            x = read_frame(f, w, h)
            if x is None:
                break
            nin += 1
            if dedupe_tol is not None and ring and                     float((np.abs(x - ring[-1].x) <= dedupe_tol).mean()) >= 0.995:
                continue
            t = len(src)
            src.append(i)
            fi = FrameInfo(x)
            for n, v in abs_features(fi).items():
                put(n, t, v)
            for k in COPYK:
                if t - k < 0:
                    continue
                if k in PAIRS:
                    pf = pair_features(fi, ring[-k], k)
                    put("copy%d" % k, t, pf["copy"])
                    for n in ("mad", "msh", "dE", "nsel"):
                        put("%s%d" % (n, k), t, pf[n])
                    if k == 1:
                        for n in ("cut1", "rep0", "rep1"):
                            put(n, t, pf[n])
                else:
                    d = np.abs(fi.x - ring[-k].x)
                    put("copy%d" % k, t, float((_blk(d).max(axis=(1, 3)) <= 1.0).mean()))
            ring.append(fi)
            if len(ring) > 8:
                ring.pop(0)
            if progress:
                progress(i)
    n = len(src)
    for k in list(F):
        F[k] = F[k][:n]
    for k in ("cut1", "rep0", "rep1") + tuple("%s%d" % (a_, k) for a_ in ("mad", "msh", "dE", "nsel") for k in PAIRS) +             tuple("copy%d" % k for k in COPYK):
        F.setdefault(k, np.full(n, np.nan))
    F["_src"] = np.array(src)
    F["_nin"] = np.array([nin])
    return F


def save_feat(path, F):
    np.savez_compressed(path, **F)


def load_feat(path):
    z = np.load(path)
    return {k: z[k] for k in z.files}


# ------------------------------------------------------------------ features -> matrix

def _shift(a, s):
    """a[t - s] with NaN where out of range (s>0 past, s<0 future)."""
    out = np.full_like(a, np.nan)
    T = len(a)
    if s >= 0:
        out[s:] = a[:T - s] if s else a
    else:
        out[:T + s] = a[-s:]
    return out


def _winrel(a, past, fut):
    """a[t] - median over [t-past, t+fut] (NaN-aware), local-window normalisation."""
    T = len(a)
    out = np.full(T, np.nan)
    for t in range(T):
        w = a[max(0, t - past):min(T, t + fut + 1)]
        w = w[np.isfinite(w)]
        if len(w) >= 2 and np.isfinite(a[t]):
            out[t] = a[t] - np.median(w)
    return out


def _winz(a, past, fut):
    """robust local z-score of a[t] in the window [t-past, t+fut]: (a - median) / max(1.4826 MAD, floor). The floor is a
    fraction of the robust spread of the PAST 64 frames up to t+fut (never the whole clip: causal when fut == 0), so a flat
    window cannot blow the score up; it never replaces the local centre."""
    T = len(a)
    out = np.full(T, np.nan)
    for t in range(T):
        w = a[max(0, t - past):min(T, t + fut + 1)]
        w = w[np.isfinite(w)]
        if len(w) >= 3 and np.isfinite(a[t]):
            h = a[max(0, t - 64):min(T, t + fut + 1)]
            h = h[np.isfinite(h)]
            g = 0.5 * (np.percentile(h, 75) - np.percentile(h, 25))
            m = np.median(w)
            out[t] = (a[t] - m) / max(1.4826 * np.median(np.abs(w - m)), 0.35 * g, 1e-6)
    return np.clip(out, -6, 6)


ABS = ("B8", "B4", "dead", "hfr", "Eflat", "Eall")


def feature_matrix(F, lead):
    """(T, d) matrix + names for lead 0 (causal) / lead >= 1."""
    T = len(F["Eall"])
    cols, names = [], []

    def add(n, v, fill=0.0, ind=False):
        v = np.asarray(v, float)
        if ind:
            cols.append((~np.isfinite(v)).astype(float)); names.append(n + "_nan")
        cols.append(np.where(np.isfinite(v), v, fill)); names.append(n)

    for n in ABS:
        add("rel_" + n, _winrel(F[n], 4, lead), ind=(n in ("dead", "Eflat")))
        add("z_" + n, _winz(F[n], 8, lead))
        for k in (1, 2):
            add("d%d_%s" % (k, n), F[n] - _shift(F[n], k))
    for k in PAIRS:
        add("dE%d" % k, F["dE%d" % k], ind=True)
        if k <= 2:
            add("zdE%d" % k, _winz(F["dE%d" % k], 8, lead))
            add("zmad%d" % k, _winz(F["mad%d" % k], 8, lead))
        add("mad%d" % k, F["mad%d" % k])
        add("msh%d" % k, F["msh%d" % k])
        add("nsel%d" % k, F["nsel%d" % k])
    for k in COPYK:
        add("copy%d" % k, F["copy%d" % k])
    add("cmax8", np.nanmax(np.stack([np.nan_to_num(F["copy%d" % k]) for k in COPYK]), axis=0))
    add("cut1", F["cut1"])
    if lead >= 1:
        for k in (1, 2):
            if k > lead:
                continue
            for n in ("dE", "mad", "msh"):
                v = _shift(F["%s%d" % (n, k)], -k)
                if n == "dE":
                    v = -v
                add("f%d_%s" % (k, n), v, ind=(n == "dE"))
            add("f%d_copy" % k, _shift(F["copy%d" % k], -k))
            for n in ("B8", "dead", "Eflat"):
                add("f%d_d%s" % (k, n), F[n] - _shift(F[n], -k))
            add("f%d_cut" % k, _shift(F["cut1"], -k))
        for n in ("Eall", "hfr", "B8", "Eflat"):
            nb = np.stack([_shift(F[n], s) for s in (1, 2, -1, -2) if s >= -lead])
            add("pk_" + n, F[n] - np.nanmax(np.where(np.isfinite(nb), nb, -1e9), axis=0) * (np.isfinite(nb).any(axis=0)))
    return np.stack(cols, axis=1), names


# ------------------------------------------------------------------ cadence repeats

# ------------------------------------------------------------------ logistic model (numpy)

class Logit:
    def __init__(self, l2=1.0):
        self.l2 = l2

    def fit(self, X, y, w=None, iters=40):
        n, d = X.shape
        self.mu = np.median(X, axis=0)
        q = np.percentile(X, 75, axis=0) - np.percentile(X, 25, axis=0)
        sd = np.std(X, axis=0)
        self.sc = np.where(q > 1e-9, q, np.where(sd > 1e-9, sd, 1.0))
        Z = np.hstack([(X - self.mu) / self.sc, np.ones((n, 1))])
        Z = np.clip(Z, -8, 8)
        if w is None:
            w = np.ones(n)
        pos = (w * y).sum()
        neg = (w * (1 - y)).sum()
        w = w * np.where(y > 0.5, 0.5 * (pos + neg) / max(pos, 1e-9), 0.5 * (pos + neg) / max(neg, 1e-9))
        b = np.zeros(d + 1)
        R = np.eye(d + 1) * self.l2
        R[-1, -1] = 0
        for _ in range(iters):
            p = 1 / (1 + np.exp(-np.clip(Z @ b, -30, 30)))
            g = Z.T @ (w * (p - y)) + R @ b
            H = (Z * (w * p * (1 - p))[:, None]).T @ Z + R + 1e-6 * np.eye(d + 1)
            step = np.linalg.solve(H, g)
            b -= step
            if np.abs(step).max() < 1e-5:
                break
        self.b = b
        return self

    def proba(self, X):
        Z = np.clip((X - self.mu) / self.sc, -8, 8)
        Z = np.hstack([Z, np.ones((len(Z), 1))])
        return 1 / (1 + np.exp(-np.clip(Z @ self.b, -30, 30)))


# ------------------------------------------------------------------ truth

def truth_anchor(qp, types, win=2, tol=1.0):
    """anchor = I, or QP <= local-min(QP over +-win) + tol (so a ref-B at low QP counts, a high-QP P does not)."""
    q = np.array([np.nan if v is None else v for v in qp], float)
    T = len(q)
    out = np.zeros(T, bool)
    for t in range(T):
        w = q[max(0, t - win):min(T, t + win + 1)]
        w = w[np.isfinite(w)]
        out[t] = (types[t] == "I") or (len(w) > 0 and np.isfinite(q[t]) and q[t] <= w.min() + tol)
    return out


# ------------------------------------------------------------------ detection

HI, LO = 0.6, 0.4
I_THR = float(os.environ.get("TD2_I_THR", "0.5"))


def _logit(p):
    p = np.clip(p, 1e-4, 1 - 1e-4)
    return np.log(p / (1 - p))


def stage2_matrix(pa, lead):  # lead here = stage-2 lookahead only
    """local-peak context on the stage-1 score (learned weights, no hard suppression of close anchors)."""
    z = _logit(pa)
    cols = [z]
    for s in (1, 2, -1, -2):
        if s < -lead:
            continue
        nb = _shift(z, s)
        cols.append(np.where(np.isfinite(nb), z - nb, 0.0))
    nbs = np.stack([_shift(z, s) for s in (1, 2, -1, -2) if s >= -lead])
    mx = np.nanmax(np.where(np.isfinite(nbs), nbs, -50), axis=0)
    cols.append(z - mx)
    return np.stack(cols, axis=1)


class Detector:
    """two-stage logistic anchor detector: stage 1 on the pixel features, stage 2 on the local pattern of stage-1 scores;
    plus P(I | anchor). Trained from lists of (F, truth_anchor, types)."""

    def __init__(self, lead, l2=3.0, l1=None):
        """lookahead budget: stage-1 rows see l1 future frames, stage-2 context rows see lead-l1 more, so the decision at t
        never depends on frames beyond t+lead (stage 2 reads stage-1 scores of t+1.., each of which looks l1 ahead)."""
        self.lead = lead
        self.l1 = (lead if lead == 0 else int(os.environ.get("TD2_L1", "2"))) if l1 is None else l1
        self.s2 = lead - self.l1
        self.l2 = l2

    @staticmethod
    def _xy(items, lead):  # lead = stage-1 lookahead
        X, ya, xi, yi = [], [], [], []
        for F, truth, types in items:
            M, _ = feature_matrix(F, lead)
            isI = np.array([ch == "I" for ch in types])
            X.append(M[1:]); ya.append(truth[1:].astype(float))
            xi.append(M[1:][truth[1:]]); yi.append(isI[1:][truth[1:]].astype(float))
        return X, ya, xi, yi

    def fit(self, items, groups=None):
        """groups: clip label per item, for the out-of-fold stage-1 scores that stage 2 is trained on."""
        lead = self.l1
        X, ya, xi, yi = self._xy(items, lead)
        self.m1 = Logit(self.l2).fit(np.vstack(X), np.concatenate(ya))
        self.mI = Logit(self.l2).fit(np.vstack(xi), np.concatenate(yi))
        groups = groups or list(range(len(items)))
        oof = []
        for i in range(len(items)):
            tr = [j for j in range(len(items)) if groups[j] != groups[i]]
            m = Logit(self.l2).fit(np.vstack([X[j] for j in tr]), np.concatenate([ya[j] for j in tr]))
            oof.append(m.proba(X[i]))
        S = [stage2_matrix(np.concatenate([[0.5], p]), self.s2)[1:] for p in oof]
        self.m2 = Logit(self.l2).fit(np.vstack(S), np.concatenate(ya))
        return self

    def predict(self, F, hi=HI, lo=LO):
        """-> roles per unique frame ('I', 'P' P-like anchor, 'b' non-anchor, '?' abstain), p_anchor, p_I."""
        M, _ = feature_matrix(F, self.l1)
        p1 = self.m1.proba(M)
        p1[0] = 0.5
        pa = self.m2.proba(stage2_matrix(p1, self.s2))
        pi = self.mI.proba(M)
        roles = []
        for t in range(len(pa)):
            if t == 0:
                roles.append("I")
            elif pa[t] >= hi:
                roles.append("I" if (pi[t] >= I_THR or np.nan_to_num(F["cut1"][t]) > 0.6) else "P")
            elif pa[t] <= lo:
                roles.append("b")
            else:
                roles.append("?")
        return roles, pa, pi
