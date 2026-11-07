# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD2 stage-0 law 'rangefit': range-constrained (consistent) reconstruction of flat / gradient regions.

The received frame is a RANGE: every sample of the grain-free layer S may sit anywhere inside its quantisation interval
[S - h, S + h] (h = half the effective step). The law returns the SMOOTHEST field inside that interval and the delta
U - S; the caller adds it to the received frame, so the grain (C - S) is re-added exactly.

  1. grain split: S = G(C, 3) (the kit's split). The law never reads the grain layer.
  2. region detector: step-edge map from the jump |S1(x+r) - S1(x-r)| along BOTH axes (a quantisation step is a jump of
     1..qmax codes; anything larger is a real edge). Invalid pixels (edges, then texture, see 5) get identity: weight 0,
     and are excluded from the smoothing by normalised convolution (no smoothing across an edge).
  3. support from the MEASURED step width: w = q / |grad U| (step height over slope, both measured), support sigma =
     kappa * w, chosen per pixel as the smallest scale of a geometric ladder at which the slope measured at that scale
     agrees with the support (self-consistent). No pixel radius is fixed: the ladder only spans [2, 0.12 H] and is
     scaled by H / 1080 for resolution.
  4. effective step q per region: the staircase amplitude measured as sqrt(12) * rms(S - U0) (uniform error model, so a
     1-code staircase gives q = 1, a coded step of 2.5 codes gives 2.5), q >= qmin (coded depth step).
  5. projection: U = clip(U, S - q/2, S + q/2); a few (<= iters) smooth+clip rounds. Regions whose q exceeds qmax are
     texture / structure: identity.
Nothing is added that is not inside the received range: |U - S| <= q/2 <= qmax/2 by construction.

S-17d additions:
  curvature (C): the local-linear level at scale sigma is biased by (sigma^2 / 2) x Laplacian(z) on a curved gradient. The
     bias is removed from the ladder by Richardson extrapolation between adjacent scales (U_s = z + beta s^2), capped at
     CURV_CAP x qmax codes; no extra blur is computed.
  carried fit (A): rangefit_fit returns the fit PARAMETERS (smooth surface U, step q, support index, region mask on the
     work grid). rangefit_reeval re-evaluates a warped copy against the CURRENT frame (level correction at the carried
     support scale, step q re-measured), rangefit_apply projects into that frame's own interval. rangefit_delta is
     fit + apply, so anchors, per-frame and carried frames share one projection.
"""
import numpy as np

import cv2

from kitlib import G

QMIN, QMAX, KAPPA = 1.0, 4.0, 0.5
JUMP_R = 3            # jump measure half-distance (px at 1080 rows, scaled)
JUMP_EDGE = 1.5       # x QMAX: a jump above this is a real edge, not a quantisation step
MAX_COMP, MIN_COMP = 12, 1500   # largest regions fitted; minimum seed area (px at 1080 rows)
SAT_EPS = 0.08        # deviation growth per x1.5 ladder step below which the support has saturated
DIL = 6               # edge influence radius (px at 1080 rows, scaled)
CURV_RATIO = 8.0      # scale ratio of the Richardson pair
CURV_CAP = 2.0        # x qmax: largest curvature bias correction applied to a ladder level (codes)


def _blur_ds(x, sigma):
    """Gaussian blur, computed on a reduced grid for large sigma."""
    if sigma <= 6.0:
        return G(x, sigma)
    f = int(2 ** np.floor(np.log2(sigma / 4.0)))
    h, w = x.shape
    sm = cv2.resize(x, (max(w // f, 2), max(h // f, 2)), interpolation=cv2.INTER_AREA)
    sm = G(sm, sigma / f)
    return cv2.resize(sm, (w, h), interpolation=cv2.INTER_LINEAR)


def local_linear(S, m, sigma):
    """Gaussian-weighted local-linear regression of S over the valid mask m at scale sigma (normalised convolution of the
    moments, 3x3 solve per pixel). Returns (U = fitted value at the pixel, slope magnitude in codes/px, support share).
    A ramp is reproduced exactly even where the support is truncated by the frame border or an excluded edge."""
    H, W = S.shape
    f = 1 if sigma <= 6.0 else int(2 ** np.floor(np.log2(sigma / 4.0)))
    hh, ww = max(H // f, 2), max(W // f, 2)
    m64 = m.astype(np.float64)
    sm = (S.astype(np.float64) * m64)                 # masked samples: invalid pixels must not leak into reduced ones
    if f > 1:
        sm = cv2.resize(sm, (ww, hh), interpolation=cv2.INTER_AREA)
        md = cv2.resize(m64, (ww, hh), interpolation=cv2.INTER_AREA)
    else:
        md = m64
    ys, xs = np.mgrid[0:hh, 0:ww].astype(np.float64)
    sg = sigma / f
    xs, ys = xs / sg, ys / sg                     # coordinates in units of sigma (keeps the moments well conditioned)
    mean = float(sm.sum() / max(md.sum(), 1e-9))
    sm = sm - mean * md
    pad = int(np.ceil(4.0 * sg)) + 1

    def K(a):    # zero weight outside the frame (the moments carry the coordinates; replicating them would bias the border)
        b = cv2.GaussianBlur(np.pad(a, pad), (0, 0), sg, borderType=cv2.BORDER_CONSTANT)
        return b[pad:-pad, pad:-pad]
    m0, mx, my = K(md), K(md * xs), K(md * ys)
    mxx, mxy, myy = K(md * xs * xs), K(md * xs * ys), K(md * ys * ys)
    s0, sx, sy = K(sm), K(sm * xs), K(sm * ys)
    mx, my = mx - xs * m0, my - ys * m0
    mxx, mxy, myy = mxx - 2 * xs * K(md * xs) + xs * xs * m0, mxy - xs * K(md * ys) - ys * K(md * xs) + xs * ys * m0,         myy - 2 * ys * K(md * ys) + ys * ys * m0
    sx, sy = sx - xs * s0, sy - ys * s0
    # solve [m0 mx my; mx mxx mxy; my mxy myy] [a b c] = [s0 sx sy]
    ridge = 1e-3 * np.maximum(m0, 1e-6)           # degenerate support falls back to the weighted mean
    a11, a22, a33 = m0 + ridge, mxx + ridge, myy + ridge
    c0 = a22 * a33 - mxy * mxy
    c1 = mxy * my - mx * a33
    c2 = mx * mxy - a22 * my
    det = a11 * c0 + mx * c1 + my * c2
    det = np.where(np.abs(det) < 1e-12, 1e-12, det)
    sol0 = (s0 * c0 + mx * (mxy * sy - sx * a33) + my * (sx * mxy - a22 * sy)) / det
    sol1 = (a11 * (sx * a33 - mxy * sy) + s0 * c1 + my * (mx * sy - sx * my)) / det
    sol2 = (a11 * (a22 * sy - mxy * sx) + mx * (sx * my - mx * sy) + s0 * c2) / det
    a = sol0 + mean
    slope = np.sqrt(sol1 ** 2 + sol2 ** 2) / sigma     # codes per ORIGINAL px
    sup = m0
    if f > 1:
        a = cv2.resize(a, (W, H), interpolation=cv2.INTER_LINEAR)
        slope = cv2.resize(slope, (W, H), interpolation=cv2.INTER_LINEAR)
        sup = cv2.resize(sup, (W, H), interpolation=cv2.INTER_LINEAR)
    return a.astype(np.float32), slope.astype(np.float32), sup.astype(np.float32)


def region_mask(Y, S, rs):
    """float validity (1 = flat/gradient region the law may touch) from the step-edge map along both axes."""
    S1 = G(Y, 1.5)
    r = max(1, int(round(JUMP_R * rs)))
    jx = np.zeros_like(S1)
    jy = np.zeros_like(S1)
    jx[:, r:-r] = np.abs(S1[:, 2 * r:] - S1[:, :-2 * r])
    jy[r:-r, :] = np.abs(S1[2 * r:, :] - S1[:-2 * r, :])
    j = np.maximum(jx, jy)
    edge = (j > JUMP_EDGE * QMAX).astype(np.uint8)
    k = 2 * int(round(DIL * rs)) + 1
    return 1.0 - cv2.dilate(edge, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (k, k))).astype(np.float32)


def ladder(H):
    rs = H / 1080.0
    s, out = 2.0 * rs, []
    smax = max(0.12 * H, 8.0)
    while s < smax:
        out.append(s)
        s *= 1.5
    out.append(smax)
    return out


def _floor_idx(slopes, sigmas, q, kappa, shape):
    """step-width floor: smallest ladder index whose support kappa * w (w = q / measured slope) is already covered."""
    n = len(slopes)
    idx = np.full(shape, n - 1, np.float32)
    done = np.zeros(shape, bool)
    for j in range(n):
        ok = (sigmas[j] >= kappa * q / np.maximum(slopes[j], 1e-4)) & ~done
        idx[ok] = j
        done |= ok
    return idx


def _lerp_levels(levels, idx, rs):
    n = len(levels)
    idx = np.clip(G(idx.astype(np.float32), 4.0 * rs), 0, n - 1)
    out = np.zeros(idx.shape, np.float32)
    for j in range(n):
        out += np.maximum(0.0, 1.0 - np.abs(idx - j)) * levels[j]
    return out, idx


WORK_ROWS = 360       # the smooth fit is computed on a grid of about this many rows (U is smooth by construction)


def components(mb, rs, max_n=MAX_COMP):
    """connected flat/gradient regions (a fit never mixes two regions: edges between them are not crossed by the support).
    Thin bridges are cut by an erosion; every valid pixel takes the label of its nearest seed. Returns [(label_mask_bbox)]."""
    k = 2 * int(round(2.5 * rs)) + 1
    seed = cv2.erode(mb.astype(np.uint8), cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (k, k)))
    n, lab, stats, _ = cv2.connectedComponentsWithStats(seed, connectivity=4)
    order = [i for i in np.argsort(-stats[1:, cv2.CC_STAT_AREA]) + 1 if stats[i, cv2.CC_STAT_AREA] >= MIN_COMP * rs * rs][:max_n]
    if not order:
        return []
    _, near = cv2.distanceTransformWithLabels((seed == 0).astype(np.uint8), cv2.DIST_L2, 3, labelType=cv2.DIST_LABEL_PIXEL)
    # map distance-transform labels (one per zero pixel of the inverted seed = seed pixel) back to component ids
    lut = np.zeros(int(near.max()) + 1, np.int32)
    ys, xs = np.nonzero(seed)
    lut[near[ys, xs]] = lab[ys, xs]
    comp = lut[near]
    out = []
    for i in order:
        m = (comp == i) & mb
        yy, xx = np.nonzero(m)
        if len(yy):
            out.append((m, int(yy.min()), int(yy.max()) + 1, int(xx.min()), int(xx.max()) + 1))
    return out


def local_linear_regions(S, comps, sigma):
    """local_linear per component (bbox crop + margin); pixels of no component return (S, 0 slope, 0 support)."""
    H, W = S.shape
    u, g, sup = S.copy(), np.zeros_like(S), np.zeros_like(S)
    mar = int(3 * sigma) + 2
    for m, y0, y1, x0, x1 in comps:
        a0, a1, b0, b1 = max(0, y0 - mar), min(H, y1 + mar), max(0, x0 - mar), min(W, x1 + mar)
        uu, gg, ss = local_linear(S[a0:a1, b0:b1], m[a0:a1, b0:b1], sigma)
        sl = (slice(y0, y1), slice(x0, x1))
        inner = (slice(y0 - a0, y1 - a0), slice(x0 - b0, x1 - b0))
        mm = m[sl]
        u[sl] = np.where(mm, uu[inner], u[sl]); g[sl] = np.where(mm, gg[inner], g[sl]); sup[sl] = np.where(mm, ss[inner], sup[sl])
    return u, g, sup


def _curv_correct(levels, sig, cap):
    """Richardson extrapolation of the ladder levels: U_s = z + beta s^2 (Gaussian local-linear bias on curved z). beta comes
    from the pair (j, b) with the smallest b whose scale is >= CURV_RATIO x sigma_j (a wide pair keeps the difference well
    above the staircase noise; a ratio of 1.5 amplified it), the top levels use the widest pair that still fits. The
    correction is capped at +-cap codes."""
    n = len(levels)
    if n < 3:
        return levels
    s2 = [s * s for s in sig]
    a_top = max([i for i in range(n - 1) if sig[i] * CURV_RATIO <= sig[-1]] or [0])
    out = []
    for j in range(n):
        b = next((i for i in range(j + 1, n) if sig[i] >= CURV_RATIO * sig[j]), None)
        a, b = (j, b) if b is not None else (a_top, n - 1)
        beta = (levels[b] - levels[a]) / max(s2[b] - s2[a], 1e-6)
        out.append((levels[j] - np.clip(beta * s2[j], -cap, cap)).astype(np.float32))
    return out


def _fit_core(Sd, m1d, kappa, qmin, curv_cap=None):
    """scale ladder, pass-1 effective step, pass-2 fit; everything in the work grid's own pixels."""
    Hd = Sd.shape[0]
    rs = Hd / 1080.0
    mb = m1d > 0.5
    sig = ladder(Hd)
    levels, slopes = [], []
    comps = components(mb, rs)
    for sg_ in sig:
        u, g, sup = local_linear_regions(Sd, comps, sg_)
        levels.append(np.where(sup > 0.05, u, Sd).astype(np.float32))
        slopes.append(np.where(sup > 0.05, g, 0.0).astype(np.float32))
    if curv_cap:
        levels = _curv_correct(levels, sig, curv_cap)
    # support and effective step from SATURATION of the deviation: rms(S - U_j) grows with the support while the fit still
    # removes structure and stalls once what is left is the received error itself (quantisation / coding error, white inside
    # the region). The first scale where the growth per ladder step drops below SAT_EPS is the support; sqrt(12) x that rms
    # is the effective step (uniform error model: a 1-code staircase gives 1, a +-1.5-code coded block error gives ~3).
    n = len(levels)
    rms = []
    for j in range(n):
        wnd = max(2.0 * sig[j], 8.0 * rs)
        rms.append(np.sqrt(np.maximum(_blur_ds((Sd - levels[j]) ** 2 * m1d, wnd) / np.maximum(_blur_ds(m1d, wnd), 1e-3), 0)).astype(np.float32))
    jsat = np.full(Sd.shape, n - 1, np.float32)
    done = np.zeros(Sd.shape, bool)
    for j in range(1, n):
        hit = (rms[j] <= (1.0 + SAT_EPS) * rms[j - 1]) & (rms[j - 1] >= 0.5 * qmin / np.sqrt(12.0)) & ~done
        jsat[hit] = j - 1
        done |= hit
    jf = _floor_idx(slopes, sig, np.full(Sd.shape, qmin, np.float32), kappa, Sd.shape)
    jj = np.maximum(jsat, jf)
    U, idx = _lerp_levels(levels, jj, rs)
    rr = np.zeros(Sd.shape, np.float32)
    for j in range(n):
        rr += np.maximum(0.0, 1.0 - np.abs(idx - j)) * rms[j]
    q = np.clip(np.sqrt(12.0) * rr, qmin, None).astype(np.float32)
    jf2 = _floor_idx(slopes, sig, q, kappa, Sd.shape)      # step-width floor from the MEASURED q
    if (jf2 > jj).any():
        U, idx = _lerp_levels(levels, np.maximum(jj, jf2), rs)
    lab = np.zeros(Sd.shape, np.int16)
    for i, (m, *_box) in enumerate(comps):
        lab[m] = i + 1
    return U, q, idx, lab


def _up(a, H, W):
    return a if a.shape == (H, W) else cv2.resize(a, (W, H), interpolation=cv2.INTER_LINEAR)


def rangefit_fit(Y, kappa=KAPPA, qmin=QMIN, qmax=QMAX, curv=True):
    """the FIT of one frame: returns (S, P). S = G(Y, 3) (full res), P = the fit parameters on the work grid:
    U smooth surface, q effective step (the anchor's interval), idx support index (ladder), m1 region mask, lab region
    labels (0 = none), f0 work-grid factor, shape (H, W)."""
    Y = Y.astype(np.float32)
    H, W = Y.shape
    rs = H / 1080.0
    S = G(Y, 3.0)
    m1 = region_mask(Y, S, rs)
    f0 = max(1, int(round(H / WORK_ROWS)))
    cap = CURV_CAP * qmax if curv else None
    if f0 > 1:
        sh = (W // f0, H // f0)
        Sd = cv2.resize(S, sh, interpolation=cv2.INTER_AREA)
        m1d = cv2.resize(m1, sh, interpolation=cv2.INTER_AREA)
    else:
        Sd, m1d = S, m1
    Ud, qd, idd, lab = _fit_core(Sd, m1d, kappa, qmin, cap)
    return S, dict(U=Ud, q=qd, idx=idd, m1=m1d, lab=lab, f0=f0, shape=(H, W))


def rangefit_apply(S, U, q, m1, qmax=QMAX, iters=2, debug=None):
    """projection into THIS frame's interval: U, q, m1 (work grid or full res) -> delta (float32, codes) = w (V - S),
    V = U clipped to [S - h, S + h], h = min(q, qmax) / 2, S the frame's own G(Y, 3)."""
    H, W = S.shape
    rs = H / 1080.0
    U, q, m1 = _up(U, H, W), _up(q, H, W), _up(m1, H, W)
    h = np.minimum(0.5 * q, 0.5 * qmax)          # the range never exceeds qmax/2
    V = np.clip(U, S - h, S + h)
    for _ in range(max(0, int(iters) - 1)):
        V = np.clip(G(V, 3.0 * rs), S - h, S + h)
    cons = np.clip((2.5 * h - np.abs(U - S)) / (1.5 * h), 0.0, 1.0)       # range-consistency of the unclipped fit
    w = G(m1, 3.0 * rs) * np.clip((1.25 * qmax - q) / (0.5 * qmax), 0.0, 1.0) * G(cons.astype(np.float32), 3.0 * rs)
    w = G(w.astype(np.float32), 3.0 * rs)
    d = np.clip(w * (V - S), -0.5 * qmax, 0.5 * qmax).astype(np.float32)
    if debug is not None:
        debug.update(q=q, w=w, S=S, U=V, Uraw=U)
    return d


def warp_work(a, F, f0=None, nearest=False):
    """work-grid array `a` sampled along the full-res flow F (resized to the work grid; displacement in work px, scale per
    axis: the work grid is H // f0 rows, so its true factor is H / rows)."""
    hd, wd = a.shape
    Fw = cv2.resize(F, (wd, hd), interpolation=cv2.INTER_AREA)
    Fw = Fw * np.array([wd / float(F.shape[1]), hd / float(F.shape[0])], np.float32)
    xx, yy = np.meshgrid(np.arange(wd, dtype=np.float32), np.arange(hd, dtype=np.float32))
    return cv2.remap(a, xx + Fw[..., 0], yy + Fw[..., 1], cv2.INTER_NEAREST if nearest else cv2.INTER_LINEAR,
                     borderMode=cv2.BORDER_REPLICATE)


def _boxes(lab):
    out = []
    for i in np.unique(lab):
        if i == 0:
            continue
        yy, xx = np.nonzero(lab == i)
        out.append((int(i), int(yy.min()), int(yy.max()) + 1, int(xx.min()), int(xx.max()) + 1))
    return out


def rangefit_reeval(Sd, U, idx, lab, m1, qmin=QMIN):
    """re-evaluate a (warped) fit against the current frame's work-grid layer Sd. Per region (labels carried with the fit, so
    a level change in one region never leaks into its neighbour across an edge): U_t = U + L, L the validity-weighted
    smooth of (Sd - U) at the carried support scale (level / lighting correction above the step scale), and the step
    q_t re-measured from rms(Sd - U_t) at that scale. Returns (U_t, q_t); pixels of no region keep U and q = qmin."""
    H, W = Sd.shape
    rs = H / 1080.0
    sig = ladder(H)
    r = (Sd - U).astype(np.float32)
    boxes = _boxes(lab)
    wl = []
    for j in range(len(sig)):
        a = np.maximum(0.0, 1.0 - np.abs(idx - j)).astype(np.float32)
        if a.max() >= 1e-3:
            wl.append((j, a))

    def per_region(field, wnd_of):
        """sum_j a_j * (blur_j(field * wv) / blur_j(wv)) inside each region (crop + margin)."""
        out = np.zeros((H, W), np.float32)
        for i, y0, y1, x0, x1 in boxes:
            for j, a in wl:
                sg = wnd_of(j)
                mar = int(3 * sg) + 2
                c0, c1, d0, d1 = max(0, y0 - mar), min(H, y1 + mar), max(0, x0 - mar), min(W, x1 + mar)
                wv = ((lab[c0:c1, d0:d1] == i) & (m1[c0:c1, d0:d1] > 0.5)).astype(np.float32)
                v = _blur_ds(field[c0:c1, d0:d1] * wv, sg) / np.maximum(_blur_ds(wv, sg), 1e-3)
                sl = (slice(y0, y1), slice(x0, x1))
                inner = (slice(y0 - c0, y1 - c0), slice(x0 - d0, x1 - d0))
                out[sl] += a[sl] * v[inner] * wv[inner]
        return out

    L = per_region(r, lambda j: sig[j])
    Ut = (U + L).astype(np.float32)
    rr = np.sqrt(np.maximum(per_region(((Sd - Ut) ** 2).astype(np.float32), lambda j: max(2.0 * sig[j], 8.0 * rs)), 0))
    return Ut, np.clip(np.sqrt(12.0) * rr, qmin, None).astype(np.float32)


def rangefit_delta(Y, kappa=KAPPA, qmax=QMAX, iters=2, qmin=QMIN, curv=True, debug=None):
    """delta (float32, codes) = w * (V - S) with S = G(Y, 3). See the module docstring."""
    S, P = rangefit_fit(Y, kappa, qmin, qmax, curv)
    return rangefit_apply(S, P["U"], P["q"], P["m1"], qmax, iters, debug)
