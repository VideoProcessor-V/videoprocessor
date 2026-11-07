# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""Anchor detector v3 (offline study prototype for the quality_pattern unit, S-13). Adds to v2:
  1. GOP cadence lock: a phase-locked loop over the stage-1 anchor decisions (period / phase of the P anchors, and of the I's);
     it PREDICTS the next anchor position, each prediction is CONFIRMED frame by frame, the lock is held while confirmations
     agree and RESET at a scene cut, an overlay onset (HALT), a miss streak or sustained
     disagreement. The lock state and the offset to the predicted position are features of the stage-2 model (learned weights).
  2. "B is a stitch": per-frame residual of the motion-compensated blend of t-1 and t+1 (lead) / of t-1 (causal), half-res
     Farneback flow computed here (the kit vectors on disk cover only a few cases).
  3. Skip signature after an I: copy share of t+1 against t minus copy share of t against t-1.
  4. Overlay exclusion: blocks that are exact copies of the previous frame over 8 consecutive pairs and carry gradient (static
     sharp pixels: subtitles, menu panels) are excluded from the features; an abrupt compact change (overlay onset/removal)
     raises HALT for 8 frames until the exclusion mask has formed, and resets the lock once at the onset. (Repeat-drop discontinuities arrive as cut/onset flags of the next kept frame; no separate input.)
  5. Optional grid-free mode (gridfree=True): drops the coding-grid features (blockiness, DCT zero pattern); used for rescaled
     sources when no native-geometry estimate is available.
The decision at t uses frames <= t + lead only: stage 1 sees `lead` frames ahead, the lock and stage 2 use past decisions and the
current stage-1 score.
"""
import os
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anchors_v2 as av  # noqa: E402
from anchors_v2 import _blk, _bmean, _trim  # noqa: E402

cv2.setNumThreads(1)
HALT_FRAMES = 8
GRID_NAMES = ("B8", "B4", "dead", "hfr")


def _half(x):
    h, w = x.shape
    return cv2.resize(x, (w // 2, h // 2), interpolation=cv2.INTER_AREA)


def _warp(src, flow):
    h, w = src.shape
    gx, gy = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    return cv2.remap(src, gx + flow[..., 0], gy + flow[..., 1], cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)


def _flow(ga, gb):
    return cv2.calcOpticalFlowFarneback(ga, gb, None, 0.5, 3, 15, 3, 5, 1.2, 0)


def _g8(hf):
    return np.clip(hf / 4.0, 0, 255).astype(np.uint8)


def _resblock(r, valid_blocks):
    b = _bmean(np.abs(r))
    if valid_blocks is not None:
        vb = valid_blocks[::2, ::2][:b.shape[0], :b.shape[1]]
        if vb.shape == b.shape and vb.any():
            b = b[vb]
    return float(np.log(_trim(b) + 1e-3))


def extract_v3(coded, w, h, nframes, dedupe_tol=0, progress=None):
    """-> dict name -> array over the kept (unique) frames; '_src' maps to input indices, '_nin' = input frames."""
    F = {}
    src = []
    T = nframes

    def put(n, t, v):
        if n not in F:
            F[n] = np.full(T, np.nan)
        F[n][t] = v

    ring = []          # FrameInfo history (8)
    cp_hist = []       # per-block exact-copy flags of the last 8 pairs
    half = []          # (H, g8) of the last two kept frames
    wm1_prev = None    # warp of t-1 into t (for res_bi of t at the next step)
    flow_prev_to_prev = None
    nin = 0
    onset_t = -10 ** 6
    import contextlib
    with (contextlib.nullcontext(coded) if hasattr(coded, "read") else open(coded, "rb")) as f:    # path or readable stream (decode pipe)
        for i in range(T):
            x = av.read_frame(f, w, h)
            if x is None:
                break
            nin += 1
            if dedupe_tol is not None and ring and float((np.abs(x - ring[-1].x) <= dedupe_tol).mean()) >= 0.995:
                continue
            t = len(src)
            src.append(i)
            fi = av.FrameInfo(x)
            # overlay mask from the last 8 exact-copy pairs and the cut/onset detector
            ovl = np.zeros_like(fi.flat)
            onset = 0.0
            if ring:
                d1 = np.abs(x - ring[-1].x)
                cp = _blk(d1).max(axis=(1, 3)) <= 1.0
                cp_hist.append(cp)
                if len(cp_hist) > 8:
                    cp_hist.pop(0)
                if len(cp_hist) == 8:
                    ovl = np.logical_and.reduce(cp_hist) & (fi.g > 6.0)
                lp = _bmean(np.abs(fi.L2 - ring[-1].L2))
                ch = lp > 24.0
                share = float(ch.mean())
                if 0.03 <= share <= 0.6:
                    ys, xs = np.where(ch)
                    bb = (ys.max() - ys.min() + 1) * (xs.max() - xs.min() + 1)
                    if ch.sum() / bb >= 0.6 and bb <= 0.7 * ch.size:
                        onset = 1.0
            if onset:
                onset_t = t
            fi.valid = ~ovl if (~ovl).mean() > 0.2 else np.ones_like(ovl)
            put("ovl_share", t, float(ovl.mean()))
            put("onset", t, onset)
            put("halt", t, float(t - onset_t < HALT_FRAMES))
            for n, v in av.abs_features(fi).items():
                put(n, t, v)
            for k in av.COPYK:
                if t - k < 0:
                    continue
                if k in av.PAIRS:
                    pf = av.pair_features(fi, ring[-k], k)
                    put("copy%d" % k, t, pf["copy"])
                    for n in ("mad", "msh", "dE", "nsel"):
                        put("%s%d" % (n, k), t, pf[n])
                    if k == 1:
                        for n in ("cut1", "rep0", "rep1"):
                            put(n, t, pf[n])
                else:
                    d = np.abs(fi.x - ring[-k].x)
                    v = fi.valid & ring[-k].valid
                    put("copy%d" % k, t, float((_blk(d).max(axis=(1, 3)) <= 1.0)[v].mean()))
            # stitch residuals at half res
            H = _half(x)
            g8 = _g8(H)
            if half:
                fl = _flow(g8, half[-1][1])                      # t -> t-1
                Wm1 = _warp(half[-1][0], fl)
                put("res_prev", t, _resblock(H - Wm1, fi.valid))
                if t >= 2 and wm1_prev is not None:
                    # residual of t-1 against the blend of t-2 (stored) and t (now)
                    flb = _flow(half[-1][1], g8)                 # t-1 -> t
                    Wp1 = _warp(H, flb)
                    Hm = half[-1][0]
                    put("res_bi", t - 1, _resblock(Hm - 0.5 * (wm1_prev + Wp1), ring[-1].valid))
                    put("res_pair", t - 1, _resblock(wm1_prev - Wp1, ring[-1].valid))
                elif t == 1:
                    pass
                wm1_prev = Wm1
            half.append((H, g8))
            if len(half) > 2:
                half.pop(0)
            ring.append(fi)
            if len(ring) > 8:
                ring.pop(0)
            if progress:
                progress(i)
    n = len(src)
    for k in list(F):
        F[k] = F[k][:n]
    for k in ("cut1", "rep0", "rep1", "res_prev", "res_bi", "res_pair") + \
            tuple("%s%d" % (a_, k) for a_ in ("mad", "msh", "dE", "nsel") for k in av.PAIRS) + \
            tuple("copy%d" % k for k in av.COPYK):
        F.setdefault(k, np.full(n, np.nan))
    F["_src"] = np.array(src)
    F["_nin"] = np.array([nin])
    return F


# ------------------------------------------------------------------ features

def feature_matrix3(F, lead, gridfree=False):
    M, names = av.feature_matrix(F, lead)
    cols, nm = [M], list(names)

    def add(n, v, ind=False):
        v = np.asarray(v, float)
        if ind:
            cols.append(((~np.isfinite(v)).astype(float))[:, None]); nm.append(n + "_nan")
        cols.append(np.where(np.isfinite(v), v, 0.0)[:, None]); nm.append(n)

    rp = F["res_prev"]
    add("z_res_prev", av._winz(rp, 8, lead), ind=True)
    add("d1_res_prev", rp - av._shift(rp, 1))
    if lead >= 1:
        rb = F["res_bi"]
        add("z_res_bi", av._winz(rb, 8, lead - 1), ind=True)
        add("res_ratio", F["res_bi"] - F["res_pair"])
        add("z_res_ratio", av._winz(F["res_bi"] - F["res_pair"], 8, lead - 1))
        add("z_res_gap", av._winz(rp - rb, 8, lead - 1))
        c1 = F["copy1"]
        add("skipsig", av._shift(c1, -1) - c1)
    X = np.hstack(cols)
    if gridfree:
        keep = [i for i, n in enumerate(nm) if not any(g in n for g in GRID_NAMES)]
        return X[:, keep], [nm[i] for i in keep]
    return X, nm


# ------------------------------------------------------------------ cadence lock (PLL)

def lock_run(p1, cut, halt, thr=0.6, pI=None):
    """Causal phase-locked loop over the stage-1 anchor decisions. Per frame returns the state BEFORE the frame's own decision
    updates it (a prediction): lock state (0 unlocked, 1 candidate, 2 locked, 3 holding after misses), offset to the predicted
    position (None when unlocked), period, and the reset reason."""
    n = len(p1)
    state = np.zeros(n, int)
    off = np.full(n, 99, int)
    per = np.zeros(n)
    atI = np.zeros(n)
    reason = [""] * n
    st, last, T, miss, dis = 0, None, None, 0, 0
    anchors = []
    Ilist = []
    for t in range(n):
        reset = None
        if cut[t] > 0.6:
            reset = "lock_reset_cut"
        elif halt[t] > 0 and (t == 0 or halt[t - 1] == 0):
            reset = "lock_reset_overlay"
        elif halt[t] > 0:
            st, last, T, miss, dis, anchors = 0, None, None, 0, 0, []
        if reset:
            st, last, T, miss, dis, anchors = 0, None, None, 0, 0, []
            reason[t] = reset
        state[t] = st
        per[t] = T or 0
        if st >= 2 and last is not None:
            e = last + T
            off[t] = t - e
        if len(Ilist) >= 2:
            gI = np.median(np.diff(Ilist[-3:]))
            atI[t] = float(abs(t - (Ilist[-1] + gI)) <= 1)
        a = (p1[t] >= thr) and t > 0
        if cut[t] > 0.6 and t > 0:
            a = True
            Ilist.append(t)
            anchors = [t]
            last = None
            continue
        if a and pI is not None and pI[t] >= 0.5:
            Ilist.append(t)
        if st >= 2:
            e = last + T
            if a and abs(t - e) <= 1:
                gaps = np.diff((anchors + [t])[-4:])
                anchors.append(t)
                T = int(round(np.median(np.clip(gaps, 2, 32))))
                last, miss, dis, st = t, 0, 0, 2
            elif t > e + 1:
                miss += 1
                last = e
                st = 3
                if a:
                    dis += 1
                if miss >= 2:
                    st, last, T, miss, dis, anchors = 0, None, None, 0, 0, []
                    reason[t] = "lock_reset_misses"
            elif a:
                dis += 1
                if dis >= 3:
                    st, last, T, miss, dis, anchors = 0, None, None, 0, 0, [t]
                    reason[t] = "lock_reset_disagreement"
        else:
            if a:
                anchors.append(t)
                if len(anchors) >= 3:
                    g = np.diff(anchors[-4:])
                    if g.min() >= 3 and g.max() <= 24 and g.max() - g.min() <= max(2, 0.25 * g.max()):
                        st, T, last, miss, dis = 2, int(round(np.median(g))), anchors[-1], 0, 0
                        reason[t] = "lock_acquired"
                    else:
                        st = 1
                elif len(anchors) == 2:
                    st = 1
    return state, off, per, atI, reason


def lock_features(state, off, per, atI):
    locked = (state >= 2).astype(float)
    at0 = locked * (off == 0)
    near = locked * (np.abs(off) == 1)
    far = locked * (np.abs(off) > 1) * (np.abs(off) < 50)
    # not yet due: locked and the predicted position lies ahead (negative off)
    early = locked * (off < -1)
    return np.stack([locked, at0, near, far, early, (state == 1).astype(float), (state == 3).astype(float), atI], axis=1)


# ------------------------------------------------------------------ model

class Detector3:
    def __init__(self, lead, gridfree=False, l2=3.0, thr=0.6):
        self.lead, self.gridfree, self.l2, self.thr = lead, gridfree, l2, thr

    _cache = {}

    def _X(self, F):
        k = (id(F), self.lead, self.gridfree)
        if k not in Detector3._cache:
            Detector3._cache[k] = feature_matrix3(F, self.lead, self.gridfree)[0]
        return Detector3._cache[k]

    def _s2(self, p1, F, pI=None):
        z = av._logit(p1)
        st, off, per, atI, reason = lock_run(p1, F["cut1"] if "cut1" in F else np.zeros(len(p1)), F["halt"], self.thr, pI)
        L = lock_features(st, off, per, atI)
        return np.hstack([z[:, None], L, (z[:, None] * L[:, :1])]), (st, off, per, reason)

    def fit(self, items, groups):
        """items: (F, truth, types)."""
        X = [self._X(F) for F, _, _ in items]
        ya = [t.astype(float) for _, t, _ in items]
        isI = [np.array([c == "I" for c in ty]) for _, _, ty in items]
        self.m1 = av.Logit(self.l2).fit(np.vstack([x[1:] for x in X]), np.concatenate([y[1:] for y in ya]))
        self.mI0 = av.Logit(self.l2).fit(np.vstack([x[1:][t[1:]] for x, (_, t, _) in zip(X, items)]),
                                         np.concatenate([i[1:][t[1:]].astype(float) for i, (_, t, _) in zip(isI, items)]))
        oof, oofI = [], []
        for i in range(len(items)):
            tr = [j for j in range(len(items)) if groups[j] != groups[i]]
            m = av.Logit(self.l2).fit(np.vstack([X[j][1:] for j in tr]), np.concatenate([ya[j][1:] for j in tr]))
            oof.append(m.proba(X[i]))
            mi = av.Logit(self.l2).fit(np.vstack([X[j][1:][items[j][1][1:]] for j in tr]),
                                       np.concatenate([isI[j][1:][items[j][1][1:]].astype(float) for j in tr]))
            oofI.append(mi.proba(X[i]))
        S = []
        for p, pi_, (F, _, _) in zip(oof, oofI, items):
            p = p.copy(); p[0] = 0.5
            S.append(self._s2(p, F, pi_)[0])
        self.m2 = av.Logit(self.l2).fit(np.vstack([s[1:] for s in S]), np.concatenate([y[1:] for y in ya]))
        SI = [np.hstack([x, s]) for x, s in zip(X, S)]
        self.mI = av.Logit(self.l2).fit(np.vstack([s[1:][t[1:]] for s, (_, t, _) in zip(SI, items)]),
                                        np.concatenate([i[1:][t[1:]].astype(float) for i, (_, t, _) in zip(isI, items)]))
        return self

    def predict(self, F, hi=av.HI, lo=av.LO, i_thr=0.5):
        X = self._X(F)
        p1 = self.m1.proba(X)
        p1[0] = 0.5
        pI0 = self.mI0.proba(X)
        S, (st, off, per, reason) = self._s2(p1, F, pI0)
        pa = p1 if os.environ.get("TD2_NO_S2") else self.m2.proba(S)
        pi = self.mI.proba(np.hstack([X, S]))
        cut = np.nan_to_num(F["cut1"]) > 0.6
        halt = F["halt"] > 0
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
                why.append("pattern_predicted" if (st[t] >= 2 and abs(off[t]) <= 1) else "pixel_confirmed")
            elif pa[t] <= lo:
                roles.append("b"); why.append("pixel_confirmed")
            else:
                roles.append("?"); why.append("weak_evidence")
        self.last = dict(state=st, off=off, period=per, reason=reason, why=why)
        return roles, pa, pi
