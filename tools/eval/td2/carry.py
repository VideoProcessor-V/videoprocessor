# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD2 kit-lite: CPU model of STAGE 0 (REPAIR CARRY + still/dark floor) per plan 1.3 (d)/(e), B.4 (stage-0 subset).

Terms 1 only (no field B, no bounds projection of the memory): the anchor's repair delta travels along existing
vectors (past-only references), gated by per-block validity and the B.4 state machine. Luma, 10-bit float codes.

Modes (run_stage0 `mode`):
  off          identity (the received frame)
  perframe     the anchor law applied to every frame, filter-then-clamp to the frame's own bounds
  carry        anchor repair DELTA carried at band `band` ('b0' 1/4 res; 'b01' B0 + B1 at full res; 'full' unfiltered)
  carry_param  PARAMETER carry: guided-filter (a, b) fitted at the anchor (guide = low band, target = repaired low
               band), carried at 1/4 res, applied per frame to the CURRENT frame's low band
  carry_fit    FIT carry (law 'rangefit' only): the anchor's fit PARAMETERS (smooth surface, support index, region mask on the
               work grid) are warped along the trails; every frame re-evaluates them against its OWN received values (level
               correction at the carried support, step re-measured) and projects into its OWN interval (S-17d)

Pieces: anchor law (deband_stack.deband_vp, cv2 port, unit-checked), filter-then-clamp bound, band split B0/B1, delta
carry along composed backward flows, validity (fwd-bwd + residual against the lit RECEIVED reference), per-frame
lighting layer (gain/offset, causal EMA longer than a mini-GOP, never clamped), own grain split with exact re-add
(out = S + delta + (C - S)), and the per-16 px state machine (EMPTY/FILLED/VALID/SUSPECT/INVALID) with hysteresis,
rise-limited weights and one-frame falls.
"""
import time

import numpy as np

import cv2

import rangefit  # noqa: E402
from kitlib import BLK, G, bmean, bilinear, warp, px_mask, block_motion  # noqa: F401

EMPTY, FILLED, VALID, SUSPECT, INVALID = 0, 1, 2, 3, 4
STATE_NAMES = ["EMPTY", "FILLED", "VALID", "SUSPECT", "INVALID"]
THR_SDR10 = 12.0           # deband threshold, SDR 10-bit codes (td_banding: 6 + 6)

_HASH = {}


def _hash_field(shape):
    if shape not in _HASH:
        rng = np.random.default_rng(1000)
        _HASH[shape] = (rng.random(shape).astype(np.float32), rng.random(shape).astype(np.float32))
    return _HASH[shape]


def _ring_avg(L, rad, ang):
    h, w = L.shape
    xx, yy = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    dx, dy = (rad * np.cos(ang)).astype(np.float32), (rad * np.sin(ang)).astype(np.float32)
    acc = 0.0
    for sy, sx in ((1, 1), (1, -1), (-1, -1), (-1, 1)):
        acc = acc + cv2.remap(L, xx + sx * dx, yy + sy * dy, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
    return 0.25 * acc


def deband_delta_hash(Y, thr=THR_SDR10):
    """WP4/5 anchor law (deband_stack.deband_vp, same hash field and ring) as a DELTA: wgt * (ring_avg(L) - L), L the
    sigma-2 low band; the grain residual Y - L is untouched by construction."""
    Y = Y.astype(np.float32)
    L = G(Y, 2.0)
    u, v = _hash_field(Y.shape)
    rad = (16.0 * Y.shape[0] / 1080.0 * (0.5 + 0.5 * u)).astype(np.float32)
    avg = _ring_avg(L, rad, v * np.float32(2 * np.pi))
    d = np.abs(L - avg)
    wgt = np.clip((thr - d) / (0.4 * thr), 0.0, 1.0)
    return (wgt * (avg - L)).astype(np.float32)


def _ring8(L, rad):
    h, w = L.shape
    xx, yy = np.meshgrid(np.arange(w, dtype=np.float32), np.arange(h, dtype=np.float32))
    acc = 0.0
    for k in range(8):
        a = k * np.pi / 4
        acc = acc + cv2.remap(L, xx + np.float32(rad * np.cos(a)), yy + np.float32(rad * np.sin(a)), cv2.INTER_LINEAR,
                              borderMode=cv2.BORDER_REPLICATE)
    return acc / 8.0


S_DENOISE = 3.0     # sigma of the grain-free layer the law reads (F2: the law must not see grain)
S_BAND = 3.0        # delta is band-limited to this sigma BEFORE the clamp (F1)


def deband_delta(Y, thr=THR_SDR10, rad_mul=1.0, iters=1):
    """smooth anchor law: reads a denoised layer S = G(Y, 3) (no grain), fixed-radius 8-tap ring (no per-pixel hash),
    weight 1 -> 0 as |S - ring| goes 0.6 x thr -> thr, delta band-limited (sigma 3) before the caller clamps.
    S-17b knobs: rad_mul scales the ring radius (12 px at 1080 rows), iters repeats the ring step on the running layer."""
    Y = Y.astype(np.float32)
    S = G(Y, S_DENOISE)
    cur = S
    for _ in range(max(1, int(iters))):
        avg = _ring8(cur, rad_mul * 12.0 * Y.shape[0] / 1080.0)
        d = np.abs(cur - avg)
        wgt = np.clip((thr - d) / (0.4 * thr), 0.0, 1.0)
        cur = cur + wgt * (avg - cur)
    return G((cur - S).astype(np.float32), S_BAND)


class Bound:
    """pixel-domain bound INTERFACE (Fable A5): limits(qp, Y) -> (lo, hi) half-widths in codes for the delta
    (negative side, positive side); scalars or per-pixel arrays. A verified-grid transform-domain bound plugs in here.
    Default: QP-derived step estimate, symmetric (lower hard / upper soft asymmetry needs a per-block step estimate)."""

    def limits(self, qp, Y=None):
        b = anchor_bound(qp)
        return b, b


BOUND = Bound()


def anchor_bound(qp):
    """filter-then-clamp half-width in 10-bit codes from the anchor QP (provisional model: 2 + 0.08 x Qstep10,
    clipped 3..12; Qstep10 = 4 x 2^((QP-4)/6)). Unknown QP -> 6."""
    if qp is None or not np.isfinite(qp):
        return 6.0
    q10 = 4.0 * 2.0 ** ((qp - 4.0) / 6.0)
    return float(np.clip(2.0 + 0.08 * q10, 3.0, 12.0))


def anchor_repair(Y, bound, thr=THR_SDR10, rad_mul=1.0, iters=1, cfg=None, params=None):
    """repair delta of an anchor: law, then clamp |delta| <= bound and to the 10-bit range. cfg.law 'rangefit' selects the
    range-constrained law (rangefit.py); anything else is the S-17 fixed-ring law. `params` (a dict) receives the fit
    parameters of the rangefit law (carry_fit)."""
    lo, hi = bound if isinstance(bound, tuple) else (bound, bound)
    if cfg is not None and cfg.law == "rangefit":
        S, P = rangefit.rangefit_fit(Y, kappa=cfg.rf_kappa, qmax=cfg.rf_qmax, curv=cfg.rf_curv)
        d0 = rangefit.rangefit_apply(S, P["U"], P["q"], P["m1"], cfg.rf_qmax, cfg.rf_iters)
        if params is not None:
            params.update(P)
    else:
        d0 = deband_delta(Y, thr, rad_mul, iters)
    d = np.clip(d0, -lo, hi)
    return np.clip(Y + d, 0.0, 1023.0).astype(np.float32) - Y


def carried_fit_delta(P, F, Ct, cfg):
    """carry_fit: warp the stored fit parameters P along F (current -> anchor), re-evaluate against Ct, project."""
    f0 = P["f0"]
    S = G(Ct, 3.0)
    Sd = cv2.resize(S, (P["U"].shape[1], P["U"].shape[0]), interpolation=cv2.INTER_AREA) if f0 > 1 else S
    U, idx, m1 = (rangefit.warp_work(P[k], F) for k in ("U", "idx", "m1"))
    lab = rangefit.warp_work(P["lab"].astype(np.float32), F, nearest=True).astype(np.int16)
    Ut, qt = rangefit.rangefit_reeval(Sd, U, idx, lab, m1)
    return rangefit.rangefit_apply(S, Ut, qt, m1, cfg.rf_qmax, cfg.rf_iters)


def rep_delta(slot, band, shape):
    """the delta in the form that is CARRIED (zero flow): anchors output exactly this (F1)."""
    h, w = shape
    if band == "b0":
        return cv2.resize(slot["b0q"], (w, h), interpolation=cv2.INTER_LINEAR)
    if band == "b01":
        return cv2.resize(slot["b0q"], (w, h), interpolation=cv2.INTER_LINEAR) + slot["b1"]
    return slot["d"]


# ---------------------------------------------------------------- bands
def split_bands(d, s0=6.0, s1=3.0):
    """B0 = G(d, s0) stored at 1/4 res; B1 = G(d, s1) - G(d, s0) at full res (mid band); full = d."""
    h, w = d.shape
    g0 = G(d, s0)
    b0q = cv2.resize(g0, (w // 4, h // 4), interpolation=cv2.INTER_AREA)
    b1 = G(d, s1) - g0
    return b0q, b1.astype(np.float32)


def _flow_q(F, w, h):
    return cv2.resize(F, (w // 4, h // 4), interpolation=cv2.INTER_AREA) * 0.25


def warp_q(bq, F, w, h):
    """1/4-res band bq sampled along the full-res flow F (reduced to 1/4 res), upsampled to full res."""
    Fq = _flow_q(F, w, h)
    xx, yy = np.meshgrid(np.arange(w // 4, dtype=np.float32), np.arange(h // 4, dtype=np.float32))
    r = cv2.remap(bq, xx + Fq[..., 0], yy + Fq[..., 1], cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
    return cv2.resize(r, (w, h), interpolation=cv2.INTER_LINEAR)


def carried_delta(slot, F, band):
    h, w = F.shape[:2]
    if band == "b0":
        return warp_q(slot["b0q"], F, w, h)
    if band == "b01":
        return warp_q(slot["b0q"], F, w, h) + warp(slot["b1"], F)
    return warp(slot["d"], F)


# ---------------------------------------------------------------- parameter carry (guided-filter coefficients)
def fit_params(S, T, r=8, eps=16.0):
    """guided filter T ~ a S + b (guide = low band, 10-bit codes, eps = (4 codes)^2); returns (a-1, b) at 1/4 res.
    Carrying (a-1) keeps the identity at zero."""
    k = (2 * r + 1, 2 * r + 1)
    bx = lambda x: cv2.boxFilter(x, -1, k, borderType=cv2.BORDER_REPLICATE)
    mS, mT = bx(S), bx(T)
    cov = bx(S * T) - mS * mT
    var = bx(S * S) - mS * mS
    a = cov / (var + eps)
    b = mT - a * mS
    a, b = bx(a), bx(b)
    h, w = S.shape
    sh = (w // 4, h // 4)
    return (cv2.resize((a - 1.0).astype(np.float32), sh, interpolation=cv2.INTER_AREA),
            cv2.resize(b.astype(np.float32), sh, interpolation=cv2.INTER_AREA))


# ---------------------------------------------------------------- lighting layer
def fit_light(R, Cc, V, win=12):
    """gain/offset maps at 1/4 res of Cc ~ g R + o over valid pixels V (windows win x win at 1/4 res = 48 px).
    Returns (g, o, support) at 1/4 res. Two-parameter smooth field: cannot carry detail (P2/P7)."""
    h, w = R.shape
    sh = (w // 4, h // 4)
    a = cv2.resize(G(R, 2.0), sh, interpolation=cv2.INTER_AREA)
    b = cv2.resize(G(Cc, 2.0), sh, interpolation=cv2.INTER_AREA)
    vq = cv2.resize(V.astype(np.float32), sh, interpolation=cv2.INTER_AREA)
    k = (win, win)
    bx = lambda x: cv2.boxFilter(x, -1, k, borderType=cv2.BORDER_REPLICATE)
    sw = bx(vq)
    ok = sw > 1e-3
    swd = np.maximum(sw, 1e-3)
    ma, mb = bx(vq * a) / swd, bx(vq * b) / swd
    var = bx(vq * a * a) / swd - ma * ma
    cov = bx(vq * a * b) / swd - ma * mb
    g = np.where(var > 25.0, cov / np.maximum(var, 1e-3), 1.0)
    g = np.clip(g, 0.8, 1.25)
    o = mb - g * ma
    sup = sw / (win * win)
    g = np.where(sup < 0.05, 1.0, g)
    o = np.where(sup < 0.05, 0.0, o)
    return g.astype(np.float32), o.astype(np.float32), sup.astype(np.float32)


def smoothstep(x, lo=0.5, hi=0.95):
    t = np.clip((x - lo) / (hi - lo), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def frames_of(sec, fps):
    return max(1, int(round(sec * fps)))


class Cfg:
    """tunables (provisional kit values; S-17 sweeps them)."""
    thr = THR_SDR10
    fb_thr = 1.0                  # fwd-bwd consistency, px
    resid_floor = 6.0             # residual validity |G2(C_t) - G2(lit ref)| < clip(k sigma, floor, cap)
    resid_cap = 12.0
    resid_k = 2.5
    agree_hi, agree_lo, change = 0.85, 0.70, 0.25
    rise_s, suspect_s, light_s = 0.15, 0.25, 0.25
    bound = BOUND
    cut_hop_floor = 0.15          # one-hop residual share below this = cut (checked BEFORE the anchor branch)
    cut_fb_floor = 0.12           # valid share below this on a frame = cut/flash guard (all EMPTY)
    # ---- S-17b: law strength, validity method, still floor
    rad_mul = 1.0                 # anchor-law ring radius multiplier
    iters = 1                     # anchor-law iterations
    val_mode = "base"             # base: fwd-bwd + pixel residual | bandres: grain-free G4 residual scaled by measured sigma
    bandres_k, bandres_floor, bandres_cap, fb_loose = 3.0, 1.5, 6.0, 3.0
    still = False                 # still-floor: near-copy static pixels carried with ZERO flow, no vector gate
    still_k, still_floor, still_cap = 2.5, 1.0, 4.0
    # ---- S-17c: law selection ('deband' = fixed ring, 'rangefit' = range-constrained reconstruction)
    law = "deband"
    rf_kappa, rf_qmax, rf_iters = 0.5, 4.0, 2
    rf_curv = True                # S-17d: Richardson curvature correction of the ladder levels


def cfg_from_spec(flags):
    """flags: list like ['still', 'thr20', 'rad2', 'it2', 'bandres'] -> Cfg (instance attributes)."""
    c = Cfg()
    for f in flags:
        if f == "rangefit":
            c.law = "rangefit"
        elif f.startswith("rfk"):
            c.rf_kappa = float(f[3:])
        elif f.startswith("rfq"):
            c.rf_qmax = float(f[3:])
            if c.rf_qmax <= 0:
                raise ValueError("rfq must be > 0")
        elif f.startswith("rfi"):
            c.rf_iters = int(f[3:])
        elif f in ("rfc0", "rfc1"):
            c.rf_curv = f == "rfc1"
        elif f == "still":
            c.still = True
        elif f == "bandres":
            c.val_mode = "bandres"
        elif f.startswith("thr"):
            c.thr = float(f[3:])
        elif f.startswith("rad"):
            c.rad_mul = float(f[3:])
        elif f.startswith("it"):
            c.iters = int(f[2:])
        elif f:
            raise ValueError("unknown kit flag " + f)
    return c


def run_stage0(C, flows, atype, fps, qp=None, mode="carry", band="b01", cfg=None, telemetry=True):
    """C (T,H,W) float32 received luma; flows FlowSet of the RECEIVED frames; atype string over {I,P,B} per frame
    (truth or detector output); qp list per frame (bounds). Returns (O float32 (T,H,W), telemetry dict)."""
    cfg = cfg or Cfg()
    if mode == "carry_fit" and cfg.law != "rangefit":
        raise ValueError("carry_fit needs the rangefit law")
    T, H, W = C.shape
    O = np.empty_like(C)
    gh, gw = H // BLK, W // BLK
    n_rise = frames_of(cfg.rise_s, fps)
    n_susp = frames_of(cfg.suspect_s, fps)
    alpha_l = 1.0 / frames_of(cfg.light_s, fps)
    state = np.full((gh, gw), EMPTY, np.int8)
    origin = np.zeros((gh, gw), np.int8)          # 0 none, 1 LT (I), 2 ST (latest P)
    wgt = np.zeros((gh, gw), np.float32)
    timer = np.zeros((gh, gw), np.int16)
    slots = {1: None, 2: None}
    tel = dict(frames=[], mode=mode, band=band, cuts=[], t_fit=0.0, n_fit=0, t_eval=0.0, n_eval=0)
    Lstate = {"lt": None}
    cnt_trans = {}

    def trans(a, b, why):
        k = "%s->%s:%s" % (STATE_NAMES[a], STATE_NAMES[b], why)
        cnt_trans[k] = cnt_trans.get(k, 0) + 1

    for t in range(T):
        Ct = C[t]
        ty = atype[t] if t < len(atype) else "B"
        rec = dict(t=t, type=ty)
        if mode == "off":
            O[t] = Ct
            continue
        bound_lohi = cfg.bound.limits(qp[t] if qp else None, Ct)
        if mode == "perframe":
            tf0 = time.perf_counter()
            O[t] = Ct + anchor_repair(Ct, bound_lohi, cfg.thr, cfg.rad_mul, cfg.iters, cfg)
            tel["t_fit"] += time.perf_counter() - tf0; tel["n_fit"] += 1
            continue
        # ---- advance chains of live slots
        pb = pf = None
        flows.trim(t - 3)
        if t > 0:
            pb, pf = flows.pair(t, t - 1), flows.pair(t - 1, t)
            Lstate["upd"] = False
            if Lstate["lt"] is not None:      # advance the lighting layer one hop on EVERY frame (anchors included)
                Fq = _flow_q(pb, W, H)
                xx, yy = np.meshgrid(np.arange(W // 4, dtype=np.float32), np.arange(H // 4, dtype=np.float32))
                Lstate["lt"] = tuple(cv2.remap(m_, xx + Fq[..., 0], yy + Fq[..., 1], cv2.INTER_LINEAR,
                                               borderMode=cv2.BORDER_REPLICATE) for m_ in Lstate["lt"])
            # F4: cut test BEFORE the anchor branch (one hop: share of pixels explained by the previous frame)
            hop = np.abs(G(Ct, 2.0) - G(warp(C[t - 1], pb), 2.0)) < 24.0
            if float(hop.mean()) < cfg.cut_hop_floor:
                state[:] = EMPTY; origin[:] = 0; wgt[:] = 0; timer[:] = 0
                slots = {1: None, 2: None}
                Lstate["lt"] = None
                tel["cuts"].append(t)
                cnt_trans["*->EMPTY:cut"] = cnt_trans.get("*->EMPTY:cut", 0) + 1
        for s in (1, 2):
            sl = slots[s]
            if sl is None or t <= sl["idx"]:
                continue
            if t == sl["idx"] + 1:
                sl["F"], sl["Gc"] = pb.copy(), pf.copy()
            else:
                sl["F"] = pb + bilinear(sl["F"], pb)
                sl["Gc"] = sl["Gc"] + bilinear(pf, sl["Gc"])
        # ---- cut guard (valid share of the I/last slot chain too low)
        if ty in ("I", "P"):
            # ---- anchor: own repair, state updates (REFRESH at I, re-fill at P)
            tf0 = time.perf_counter()
            fitp = {}
            D = anchor_repair(Ct, bound_lohi, cfg.thr, cfg.rad_mul, cfg.iters, cfg, fitp if mode == "carry_fit" else None)
            tel["t_fit"] += time.perf_counter() - tf0; tel["n_fit"] += 1
            S = G(Ct, S_DENOISE)
            slot = dict(idx=t, d=D, C=Ct, bound=bound_lohi)
            if mode == "carry_fit":
                slot["P"] = fitp
                Drep = D                      # the anchor outputs exactly its own law result (already inside bound and range)
            elif mode == "carry":
                slot["b0q"], slot["b1"] = split_bands(D)
                Drep = np.clip(rep_delta(slot, band, (H, W)), -bound_lohi[0], bound_lohi[1])
            else:
                slot["pa"], slot["pb"] = fit_params(S, S + D)
                Drep = cv2.resize(slot["pa"], (W, H)) * S + cv2.resize(slot["pb"], (W, H))
                Drep = np.clip(Drep, -bound_lohi[0], bound_lohi[1])
            O[t] = np.clip(Ct + Drep, 0.0, 1023.0)
            D = Drep
            if ty == "I":
                Lstate["lt"] = None      # new reference: the old GOP's gain must not leak
                slots = {1: slot, 2: None}
                for a in (EMPTY, INVALID):
                    m = state == a
                    if m.any():
                        trans(a, FILLED, "I-fill"); state[m] = FILLED
                m = state == SUSPECT          # still UNSURE at the anchor -> INVALID -> re-filled
                if m.any():
                    trans(SUSPECT, FILLED, "I-refill"); state[m] = FILLED; wgt[m] = 0
                # VALID stays VALID (instant refresh, origin replaced, weight continues)
                origin[:] = 1
                timer[:] = 0
            else:
                slots[2] = slot
                m = (state == EMPTY) | (state == INVALID) | (state == SUSPECT)
                if slots[1] is None:
                    cnt_trans["*->FILLED:re-origin-no-LT"] = cnt_trans.get("*->FILLED:re-origin-no-LT", 0) + 1
                    m = np.ones_like(m)
                if m.any():
                    cnt_trans["*->FILLED:P-refill"] = cnt_trans.get("*->FILLED:P-refill", 0) + int(m.sum())
                    state[m] = FILLED; origin[m] = 2; wgt[m] = 0; timer[m] = 0
            if telemetry:
                rec.update(states=np.bincount(state.ravel(), minlength=5).tolist(), applied=1.0, mean_abs_delta=float(np.abs(D).mean()))
                tel["frames"].append(rec)
            continue
        # ---- non-anchor frame
        if slots[1] is None and slots[2] is None:
            O[t] = Ct
            if telemetry:
                rec.update(states=np.bincount(state.ravel(), minlength=5).tolist(), applied=0.0, mean_abs_delta=0.0)
                tel["frames"].append(rec)
            continue
        Vpx = {}
        vF = np.zeros((gh, gw), np.float32)
        Fs = {}
        for s in (1, 2):
            sl = slots[s]
            if sl is None or "F" not in sl:
                continue
            F = sl["F"]
            R = warp(sl["C"], F)
            back = bilinear(sl["Gc"], F)
            fbv = np.sqrt(((F + back) ** 2).sum(-1)) < cfg.fb_thr
            still = None
            if cfg.still:
                dt = G(Ct, 2.0) - G(sl["C"], 2.0)
                sg_t = 1.4826 * float(np.median(np.abs(dt[::4, ::4] - np.median(dt[::4, ::4]))))
                tol_s = float(np.clip(cfg.still_k * sg_t, cfg.still_floor, cfg.still_cap))
                still = np.abs(dt) < tol_s
                rec["still_share"] = float(still.mean())
                F = np.where(still[..., None], 0.0, F).astype(np.float32)
                R = warp(sl["C"], F)
                fbv = fbv | still
            d0 = G(Ct, 2.0) - G(R, 2.0)
            sig = 1.4826 * float(np.median(np.abs(d0[::4, ::4] - np.median(d0[::4, ::4]))))
            ok0 = fbv & (np.abs(d0) < max(40.0, 6 * sig))
            g, o, sup = fit_light(R, Ct, ok0)
            lt = Lstate["lt"]      # one causal layer (already warped to this frame at the top of the loop), one update per frame
            if lt is None:
                lt = (np.ones_like(g), np.zeros_like(o))
            if not Lstate.get("upd"):
                wa = alpha_l * np.clip(sup * 4.0, 0.0, 1.0)   # no support -> keep the previous layer
                lt = ((1 - wa) * lt[0] + wa * g, (1 - wa) * lt[1] + wa * o)
                Lstate["lt"] = lt; Lstate["upd"] = True
            gF = cv2.resize(lt[0], (W, H), interpolation=cv2.INTER_LINEAR)
            oF = cv2.resize(lt[1], (W, H), interpolation=cv2.INTER_LINEAR)
            if cfg.val_mode == "bandres":
                # (a) grain-free validity: G4 residual against the lit reference, threshold scaled by the measured sigma of
                # that residual; the vector gate is only the loose backstop fb_loose
                lb = G(Ct, 4.0) - G(gF * R + oF, 4.0)
                sb = 1.4826 * float(np.median(np.abs(lb[::4, ::4] - np.median(lb[::4, ::4]))))
                tb = float(np.clip(cfg.bandres_k * sb, cfg.bandres_floor, cfg.bandres_cap))
                fbl = np.sqrt(((F + back) ** 2).sum(-1)) < cfg.fb_loose
                if still is not None:
                    fbl = fbl | still
                Vpx[s] = fbl & (np.abs(lb) < tb)
                rec["bandres_tol"] = tb
            else:
                d1 = G(Ct, 2.0) - G(gF * R + oF, 2.0)
                tn = float(np.clip(cfg.resid_k * sig, cfg.resid_floor, cfg.resid_cap))
                Vpx[s] = fbv & (np.abs(d1) < tn)
            rec["fb_share"] = float(fbv.mean())
            Fs[s] = F
            rec["light_g"] = float(np.mean(lt[0])); rec["light_o"] = float(np.mean(lt[1]))
        # cut / flash guard on the best chain
        best = max(float(v.mean()) for v in Vpx.values())
        if best < cfg.cut_fb_floor:
            state[:] = EMPTY; origin[:] = 0; wgt[:] = 0
            slots = {1: None, 2: None}
            O[t] = Ct
            trans(0, EMPTY, "cut")
            if telemetry:
                rec.update(states=np.bincount(state.ravel(), minlength=5).tolist(), applied=0.0, mean_abs_delta=0.0)
                tel["frames"].append(rec)
            continue
        # per-block validity share against the block's own origin slot
        for s, v in Vpx.items():
            vs = bmean(v.astype(np.float32))
            vF = np.where(origin == s, vs, vF)
        has_origin = (origin > 0)
        agree = (vF >= cfg.agree_hi) | ((state == VALID) & (vF >= cfg.agree_lo))
        change = vF < cfg.change
        unsure = ~agree & ~change
        st = state
        new = st.copy()
        m = ((st == FILLED) & agree) & has_origin
        if m.any(): trans(FILLED, VALID, "agree"); new[m] = VALID
        m = (st == VALID) & unsure
        if m.any(): trans(VALID, SUSPECT, "unsure"); new[m] = SUSPECT; timer[m] = 0
        m = (st == SUSPECT) & agree & (timer <= n_susp)
        if m.any(): trans(SUSPECT, VALID, "agree-again"); new[m] = VALID
        m = ((st == FILLED) | (st == VALID) | (st == SUSPECT)) & change
        if m.any():
            for a_ in (FILLED, VALID, SUSPECT):
                k = int((m & (st == a_)).sum())
                if k:
                    cnt_trans["%s->INVALID:change" % STATE_NAMES[a_]] = cnt_trans.get("%s->INVALID:change" % STATE_NAMES[a_], 0) + k
            new[m] = INVALID
        timer = np.where(st == SUSPECT, timer + 1, timer).astype(np.int16)
        state = new
        # weights: VALID rises rate-limited; anything else falls to 0 within the frame
        target = smoothstep(vF)
        wgt = np.where(state == VALID, np.minimum(wgt + 1.0 / n_rise, target), 0.0).astype(np.float32)
        # ---- carried delta per pixel
        St = G(Ct, S_DENOISE)
        delta = np.zeros((H, W), np.float32)
        for s, F in Fs.items():
            sl = slots[s]
            if mode == "carry_fit":
                te0 = time.perf_counter()
                d_ = carried_fit_delta(sl["P"], F, Ct, cfg)
                tel["t_eval"] += time.perf_counter() - te0; tel["n_eval"] += 1
            elif mode == "carry":
                d_ = carried_delta(sl, F, band)
            else:
                Fq = _flow_q(F, W, H)
                xx, yy = np.meshgrid(np.arange(W // 4, dtype=np.float32), np.arange(H // 4, dtype=np.float32))
                mp = [cv2.resize(cv2.remap(x_, xx + Fq[..., 0], yy + Fq[..., 1], cv2.INTER_LINEAR,
                                           borderMode=cv2.BORDER_REPLICATE), (W, H), interpolation=cv2.INTER_LINEAR)
                      for x_ in (sl["pa"], sl["pb"])]
                d_ = mp[0] * St + mp[1]
            msk = px_mask((origin == s), H, W)
            delta += np.clip(d_, -sl["bound"][0], sl["bound"][1]) * msk
        wpx = cv2.resize(wgt, (gw * BLK, gh * BLK), interpolation=cv2.INTER_LINEAR)
        wpx = np.pad(wpx, ((0, H - wpx.shape[0]), (0, W - wpx.shape[1])), mode="edge")
        vpx = np.zeros((H, W), np.float32)
        for s, v in Vpx.items():
            vpx += px_mask((origin == s), H, W) * v.astype(np.float32)
        vpx = G(vpx, 2.0)
        applied = wpx * vpx
        # exact grain re-add: out = (S + applied*delta) + (C - S) == C + applied*delta
        O[t] = Ct + applied * delta
        if mode == "carry_fit":
            O[t] = np.clip(O[t], 0.0, 1023.0)      # anchors and per-frame stay in the 10-bit range; so does the carried frame
        if telemetry:
            rec.update(states=np.bincount(state.ravel(), minlength=5).tolist(), applied=float((applied > 0.5).mean()),
                       mean_abs_delta=float(np.abs(applied * delta).mean()), valid=float(vF.mean()))
            tel["frames"].append(rec)
    tel["transitions"] = cnt_trans
    return O, tel
