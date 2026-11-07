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


def istep_ratio(X, Y, anchors_I, mask_b, floor=0.5):
    """per detected I (frame index i): per block |mean Y(i-1) - mean Y(i)| / |mean X(i-1) - mean X(i)| where the
    denominator exceeds floor codes; returns dict(p50, p95, agg, n). agg = sum|dY| / sum|dX| over blocks."""
    rat, sy, sx = [], 0.0, 0.0
    for i in anchors_I:
        if i < 1:
            continue
        dx = np.abs(bmean(X[i - 1]) - bmean(X[i]))[mask_b]
        dy = np.abs(bmean(Y[i - 1]) - bmean(Y[i]))[mask_b]
        ok = dx > floor
        rat.extend((dy[ok] / dx[ok]).tolist())
        sy += float(dy.sum()); sx += float(dx.sum())
    if not rat:
        return dict(p50=float("nan"), p95=float("nan"), agg=float("nan"), n=0)
    r = np.asarray(rat)
    return dict(p50=float(np.percentile(r, 50)), p95=float(np.percentile(r, 95)), agg=sy / max(sx, 1e-9), n=len(r))


def flat_tiles(ref_frames, tile=32, max_tiles=24, lo=0.15, hi=0.85, grad_max=1.0):
    """flat, mid-tone tiles chosen from the reference: [(y, x)] by lowest mean gradient (time-mean of the reference)."""
    m = np.mean(ref_frames[:min(len(ref_frames), 8)], axis=0)
    L = G(m, 2.0)
    gy, gx = np.gradient(L)
    gm = np.hypot(gy, gx)
    h, w = m.shape
    cand = []
    for y in range(0, h - tile + 1, tile):
        for x in range(0, w - tile + 1, tile):
            v = (L[y:y + tile, x:x + tile].mean() - 64) / 876.0
            g = gm[y:y + tile, x:x + tile].mean()
            if lo <= v <= hi and g <= grad_max:
                cand.append((g, y, x))
    cand.sort()
    return [(y, x) for _, y, x in cand[:max_tiles]], tile


def grain_stats(frames, tiles):
    """RMS and lag-1 temporal correlation of the (x - G2(x)) residual on the tiles; frames (T,H,W)."""
    tl, t = tiles
    if not tl or len(frames) < 3:
        return dict(rms=float("nan"), lag1=float("nan"), tiles=0)
    res = np.stack([f - G(f, 2.0) for f in frames])
    rms, lag = [], []
    for (y, x) in tl:
        r = res[:, y:y + t, x:x + t].reshape(len(frames), -1).astype(np.float64)
        rms.append(np.sqrt((r ** 2).mean()))
        a, b = r[:-1], r[1:]
        den = np.sqrt((a * a).sum() * (b * b).sum())
        lag.append(float((a * b).sum() / max(den, 1e-9)))
    return dict(rms=float(np.mean(rms)), lag1=float(np.mean(lag)), tiles=len(tl))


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


def retention(m, o, mask_px):
    """fine-band energy ratio E[H(o)^2]/E[H(m)^2] over mask_px (1.0 = detail kept; the TD target is no decay)."""
    mk = np.asarray(mask_px, bool)
    if not mk.any():
        return float("nan")
    return float((hb(o)[mk] ** 2).mean() / max((hb(m)[mk] ** 2).mean(), 1e-9))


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
