# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD2 metrics library (plan A.3), luma, 10-bit codes. All functions take float arrays and optional pixel masks.

  band_err        banding index: RMS of the (sigma 2 - sigma 10) band of (output - master)   [f045d945 definition]
  flicker_energy  0.5-4 Hz energy of block-mean time series per region (Hann window, mean removed)
  istep_ratio     I-step ratio |Y(I-1) - Y(I)| / |X(I-1) - X(I)| on block means per region (p50/p95/aggregate)
  grain_stats     grain RMS and lag-1 temporal correlation of the (x - Gauss 2 px) residual on flat tiles
  ghost_share     share of valid pixels where |G2(out) - G2(master)| > 12 codes, by distance from the last anchor
  detail_slope    fine-band energy retention vs frame-in-GOP position: regression slope in % per frame
  psnr_by_type    PSNR per frame type
"""
import numpy as np

import cv2

from kitlib import BLK, G, bmean, hb, px_mask, psnr


def band_err(m, o, mask_px=None):
    """RMS of G(d,2) - G(G(d,2),10) with d = o - m, over mask_px (float/bool (H,W)); the f045d945 definition."""
    d = G(o - m, 2.0)
    d = d - G(d, 10.0)
    if mask_px is None:
        return float(np.sqrt((d * d).mean()))
    n = float(np.asarray(mask_px).sum())
    return float(np.sqrt((d * d * mask_px).sum() / max(n, 1.0)))


def flicker_energy(frames_o, fps, mask_b, band=(0.5, 4.0), block_means=None):
    """energy of block-mean series in [band] Hz summed over blocks in mask_b (gh, gw), per block average (codes^2).
    frames_o: (T,H,W) or precomputed block_means (T,gh,gw)."""
    bm = block_means if block_means is not None else np.stack([bmean(f) for f in frames_o])
    T = bm.shape[0]
    x = bm[:, mask_b].astype(np.float64)
    if x.shape[1] == 0 or T < 8:
        return float("nan")
    x = x - x.mean(0, keepdims=True)
    w = np.hanning(T)[:, None]
    X = np.fft.rfft(x * w, axis=0)
    f = np.fft.rfftfreq(T, 1.0 / fps)
    sel = (f >= band[0]) & (f <= band[1])
    p = (np.abs(X) ** 2) / (w ** 2).sum()
    return float(p[sel].sum(0).mean())


def istep_ratio(X, Y, anchors_I, mask_b, floor=2.0):
    """F6: per detected I, per-region aggregate ratio sum|dY|/sum|dX| over blocks of mask_b whose |dX| > floor codes
    (dX, dY = block-mean step between frames I-1 and I); p50/p95 over events (>= 4 I's wanted)."""
    ev = []
    for i in anchors_I:
        if i < 1:
            continue
        dx = np.abs(bmean(X[i - 1]) - bmean(X[i]))[mask_b]
        dy = np.abs(bmean(Y[i - 1]) - bmean(Y[i]))[mask_b]
        ok = dx > floor
        if ok.sum() >= 4:
            ev.append(float(dy[ok].sum() / dx[ok].sum()))
    if not ev:
        return dict(p50=float("nan"), p95=float("nan"), agg=float("nan"), n=0)
    r = np.asarray(ev)
    return dict(p50=float(np.percentile(r, 50)), p95=float(np.percentile(r, 95)), agg=float(r.mean()), n=len(r))


def istep_bands(X, Y, anchors_I, mask_b, sigmas=(6.0, 2.0)):
    """per-BAND I-step ratio (Fable A4): bands = low (G6), mid (G2 - G6), fine (x - G2); per block RMS of the band
    difference across the I boundary, ratio output/received per event, p95 over events."""
    def bands(x):
        l, m_ = G(x, sigmas[0]), G(x, sigmas[1])
        return dict(low=l, mid=m_ - l, fine=x - m_)
    out = {}
    for name in ("low", "mid", "fine"):
        ev = []
        for i in anchors_I:
            if i < 1:
                continue
            bx0, bx1, by0, by1 = bands(X[i - 1])[name], bands(X[i])[name], bands(Y[i - 1])[name], bands(Y[i])[name]
            dx = np.sqrt(bmean((bx0 - bx1) ** 2))[mask_b]
            dy = np.sqrt(bmean((by0 - by1) ** 2))[mask_b]
            ok = dx > 0.5
            if ok.sum() >= 4:
                ev.append(float(dy[ok].sum() / dx[ok].sum()))
        out[name] = dict(p95=float(np.percentile(ev, 95)) if ev else float("nan"), n=len(ev))
    return out


def flat_tiles(ref_frames, tile=32, max_tiles=24, lo=0.0, hi=0.85, grad_max=1.0, step=4, min_tiles=12):
    """F9: tiles flat in EVERY (sampled) frame of the reference, dark range included (mean luma 64..., no lower
    bound beyond 0). Returns ([(y, x)], tile) or ([], tile) = UNTESTABLE when fewer than min_tiles qualify."""
    idx = list(range(0, len(ref_frames), step))
    h, w = ref_frames[0].shape
    gmax = None
    mean = None
    for i in idx:
        L = G(ref_frames[i], 2.0)
        gy, gx = np.gradient(L)
        g = np.hypot(gy, gx)
        gmax = g if gmax is None else np.maximum(gmax, g)
        mean = L if mean is None else mean + L
    mean = mean / len(idx)
    cand = []
    for y in range(0, h - tile + 1, tile):
        for x in range(0, w - tile + 1, tile):
            v = (mean[y:y + tile, x:x + tile].mean() - 64) / 876.0
            g = gmax[y:y + tile, x:x + tile].mean()
            if lo <= v <= hi and g <= grad_max:
                cand.append((g, y, x))
    cand.sort()
    if len(cand) < min_tiles:
        return [], tile
    return [(y, x) for _, y, x in cand[:max_tiles]], tile


def grain_stats(frames, tiles):
    """RMS and lag-1 temporal correlation of the (x - G2(x)) residual on the tiles; frames (T,H,W). rms_n / lag1_n: the same
    after removing the per-pixel temporal mean (static staircase leakage excluded; the temporal-noise = grain measure)."""
    tl, t = tiles
    if not tl or len(frames) < 3:
        return dict(rms=float("nan"), lag1=float("nan"), tiles=0, untestable=True)
    res = np.stack([f - G(f, 2.0) for f in frames])
    rms, lag, rms_n, lag_n = [], [], [], []
    for (y, x) in tl:
        r = res[:, y:y + t, x:x + t].reshape(len(frames), -1).astype(np.float64)
        rms.append(np.sqrt((r ** 2).mean()))
        a, b = r[:-1], r[1:]
        den = np.sqrt((a * a).sum() * (b * b).sum())
        lag.append(float((a * b).sum() / max(den, 1e-9)))
        # S-17d: the same on the residual with its temporal mean removed per pixel. A STATIC pattern (a quantisation staircase
        # whose high-pass leaks into the G2 residual of a still tile) drops out; what is left is temporal noise = grain.
        n = r - r.mean(0, keepdims=True)
        rms_n.append(np.sqrt((n ** 2).mean()))
        a, b = n[:-1], n[1:]
        lag_n.append(float((a * b).sum() / max(np.sqrt((a * a).sum() * (b * b).sum()), 1e-9)))
    return dict(rms=float(np.mean(rms)), lag1=float(np.mean(lag)), tiles=len(tl), rms_n=float(np.mean(rms_n)), lag1_n=float(np.mean(lag_n)))


def ghost_share(m, o, valid_px, thr=12.0, c=None):
    """(valid-but-wrong pixels, valid pixels): |G2(o) - G2(m)| > thr among valid_px (bool (H,W)). With the received
    frame c given, only NEWLY wrong pixels count (|G2(c) - G2(m)| <= thr), so pre-existing coding error is not
    charged to the repair."""
    d = np.abs(G(o, 2.0) - G(m, 2.0))
    v = np.asarray(valid_px, bool)
    wrong = d > thr
    if c is not None:
        wrong = wrong & (np.abs(G(c, 2.0) - G(m, 2.0)) <= thr)
    return int((v & wrong).sum()), int(v.sum())


def ghost_report(M, O, C, valid_px, thr=12.0):
    """F7: wrong share (>thr codes after G2) over VALID pixels for the received frame (off) and for the output, plus
    the share of |delta| > 1 pixels whose delta sign disagrees with sign(M - C)."""
    v = np.asarray(valid_px, bool)
    if not v.any():
        return dict(valid=0, wrong_off=0, wrong_out=0, sign_bad=0, sign_n=0)
    wo = int((v & (np.abs(G(C, 2.0) - G(M, 2.0)) > thr)).sum())
    wm = int((v & (np.abs(G(O, 2.0) - G(M, 2.0)) > thr)).sum())
    d = (O - C)
    sel = v & (np.abs(d) > 1.0)
    dm = G(M, 2.0) - G(C, 2.0)
    sel = v & (np.abs(d) > 1.0) & (np.abs(dm) > 1.0)
    bad = int((sel & (np.sign(d) != np.sign(dm))).sum())
    return dict(valid=int(v.sum()), wrong_off=wo, wrong_out=wm, sign_bad=bad, sign_n=int(sel.sum()))


def contour_count(o, mask_px, step=1.0):
    """F8: visibility-weighted contour density on flat blocks: share of pixels in mask where the (sigma 1.5)-smoothed
    output changes its integer level (a quantisation contour), weighted by 1/(1 + local gradient / 2 codes)."""
    q = np.round(G(o, 1.5) / step)
    cx = (np.diff(q, axis=1, prepend=q[:, :1]) != 0)
    cy = (np.diff(q, axis=0, prepend=q[:1]) != 0)
    gx = np.abs(G(o, 2.0) - G(o, 6.0))
    wv = 1.0 / (1.0 + gx / 2.0)
    c = (cx | cy).astype(np.float32) * wv
    mk = np.asarray(mask_px, np.float32)
    return float((c * mk).sum() / max(mk.sum(), 1.0))


def retention(m, o, mask_px):
    """fine-band energy ratio E[H(o)^2]/E[H(m)^2] over mask_px (1.0 = detail kept; the TD target is no decay)."""
    mk = np.asarray(mask_px, bool)
    if not mk.any():
        return float("nan")
    ho, hm = hb(o)[mk], hb(m)[mk]
    return float((ho ** 2).mean() / max((hm ** 2).mean(), 1e-9))


def retention_corr(m, o, mask_px):
    """correlation of the fine bands of output and master over mask_px."""
    mk = np.asarray(mask_px, bool)
    if not mk.any():
        return float("nan")
    ho, hm = hb(o)[mk].astype(np.float64), hb(m)[mk].astype(np.float64)
    return float((ho * hm).sum() / max(np.sqrt((ho * ho).sum() * (hm * hm).sum()), 1e-9))


def detail_slope(ratios_by_pos):
    """ratios_by_pos: dict frame-in-GOP position -> mean retention ratio. Returns % of the level per frame."""
    if len(ratios_by_pos) < 3:
        return float("nan")
    p = np.array(sorted(ratios_by_pos))
    r = np.array([ratios_by_pos[k] for k in p], dtype=np.float64)
    ok = np.isfinite(r)
    if ok.sum() < 3:
        return float("nan")
    s = np.polyfit(p[ok], r[ok], 1)[0]
    return float(100.0 * s / max(np.mean(r[ok]), 1e-9))


def psnr_by_type(M, O, types):
    acc = {}
    for t, ty in enumerate(types[:len(M)]):
        e = float(((M[t] - O[t]) ** 2).sum())
        a = acc.setdefault(ty, [0.0, 0])
        a[0] += e; a[1] += M[t].size
    return {k: float(psnr(a[0], a[1])) for k, a in acc.items()}


# ------------------------------------------------------------------ S-17b banding measures (grain-aware)
def _fill_state(st, axis):
    """forward-fill zeros of a {-1,0,1} state array along axis with the last nonzero value."""
    a = np.moveaxis(st, axis, -1)
    n = a.shape[-1]
    idx = np.where(a != 0, np.arange(n), 0)
    idx = np.maximum.accumulate(idx, axis=-1)
    return np.moveaxis(np.take_along_axis(a, idx, axis=-1), -1, axis)


def contour_density(o, mask_px, sig=1.5, trend=12.0, thr=0.3):
    """H2 primary contour measure, visibility-weighted. e = G(o, sig) - G(o, trend) is the staircase deviation from the
    local trend (a ramp, however steep, has e ~ 0; a quantisation staircase of step h is a sawtooth of amplitude h/2).
    A contour = a sign change of e that clears +-thr codes (hysteresis). Grain leaves a floor (correlated grain sigma 3
    gives ~40 per 1000 px, as much as a 3-code staircase): ALWAYS read it as excess over the master's own value, counted along rows and columns, each weighted by the visibility min(1, amplitude / 1 code)
    of the segment it ends. Returns (contours per 1000 masked pixels, mask pixel count). A flat ramp with no banding
    gives ~0; the same measure on the received frame is the 'off-state banding' of a variant."""
    o = o.astype(np.float32)
    mk = np.asarray(mask_px, bool)
    L = G(o, sig)
    e = L - G(L, trend)
    st = np.where(e > thr, 1, np.where(e < -thr, -1, 0)).astype(np.int8)
    amp = np.minimum(cv2.dilate(np.abs(e), np.ones((1, int(4 * sig) + 1), np.uint8)) if False else cv2.dilate(np.abs(e), cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (int(4 * sig) + 1, int(4 * sig) + 1))), 1.0)
    tot = 0.0
    for ax in (1, 0):
        f = _fill_state(st, ax)
        ch = np.diff(f, axis=ax) != 0
        a1 = np.moveaxis(f, ax, -1)
        ok = (a1[..., 1:] != 0) & (a1[..., :-1] != 0)
        chm = np.moveaxis(np.moveaxis(ch, ax, -1) & ok, -1, ax)
        w = np.take(amp, np.arange(1, amp.shape[ax]), axis=ax)
        mm = np.take(mk, np.arange(1, mk.shape[ax]), axis=ax)
        tot += float((chm * w * mm).sum())
    n = float(mk.sum())
    return 1000.0 * tot / max(n, 1.0), int(n)


def band_gf(m, o, mask_px, s_lo=4.0, s_hi=12.0):
    """grain-reduced banding index: RMS of G(d, 4) - G(d, 12), d = o - m (m = master, or the clean float truth)."""
    d = (o - m).astype(np.float32)
    b = G(d, s_lo) - G(d, s_hi)
    mk = np.asarray(mask_px, np.float32)
    return float(np.sqrt((b * b * mk).sum() / max(float(mk.sum()), 1.0)))
