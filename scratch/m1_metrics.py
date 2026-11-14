# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""M1 metrics: V2 two-sided grain bands, V3 BTB/WTW regional scorer, chroma metrics (scratch, no product code).
Planes are float arrays in code units (10-bit unless a function says otherwise); refs are the 4K truth."""
import numpy as np


def box(a, k):
    """k x k box mean (edge-replicated), separable cumulative sums."""
    p = k // 2
    a = np.pad(np.asarray(a, dtype=np.float64), p, mode="edge")
    c = np.cumsum(a, axis=0)
    c = np.vstack([np.zeros((1, c.shape[1])), c])
    a = (c[k:] - c[:-k]) / k
    c = np.cumsum(a, axis=1)
    c = np.hstack([np.zeros((c.shape[0], 1)), c])
    return (c[:, k:] - c[:, :-k]) / k


# ---- V2: grain keep, two-sided, owner bands (tile selection ALWAYS from the reference) ----
BANDS = {"flat": 0.95, "dark_flat": 0.95, "texture": 0.90}  # keep must lie in [b, 2 - b]; excess grain fails too


def grain_hp(x, k=5):
    return x - box(x, k)


def classify_tiles(ref, tile=32, dark=0.12, white=1023.0):
    """(y, x), class per tile from the REFERENCE: dark_flat / flat / texture; clipped or grainless tiles skipped."""
    out = []
    for y in range(0, ref.shape[0] - tile + 1, tile):
        for x in range(0, ref.shape[1] - tile + 1, tile):
            t = ref[y:y + tile, x:x + tile]
            lp = box(t, 9)
            grad = np.abs(np.diff(lp, axis=1)).mean() + np.abs(np.diff(lp, axis=0)).mean()
            hp = grain_hp(t)[4:-4, 4:-4].std()
            if hp < 0.3 or t.max() >= white or t.min() <= 0:
                continue
            if grad < 0.5:
                out.append(((y, x), "dark_flat" if t.mean() / white < dark else "flat"))
            elif grad < 3.0:
                out.append(((y, x), "texture"))
    return out


def grain_keep(ref, out, tile=32, classes=None):
    """Per class: median of std(hp(out))/std(hp(ref)) over reference-selected tiles, and the two-sided band verdict."""
    classes = classes if classes is not None else classify_tiles(ref, tile)
    keeps = {}
    for (y, x), c in classes:
        r = grain_hp(ref[y:y + tile, x:x + tile])[4:-4, 4:-4].std()
        o = grain_hp(out[y:y + tile, x:x + tile])[4:-4, 4:-4].std()
        keeps.setdefault(c, []).append(o / r)
    res = {}
    for c, v in keeps.items():
        m = float(np.median(v))
        b = BANDS[c]
        res[c] = dict(keep=m, n=len(v), band=(b, 2 - b), ok=bool(b <= m <= 2 - b),
                      side="low" if m < b else "high" if m > 2 - b else "in")
    return res


# ---- V3: BTB/WTW. A per-pixel "kept" share is NOT a resampler test (isolated excursions spread under ANY
# resampler); score REGIONAL excursion energy and gate relative to the control arm. ----
def excursion(x, lo=64.0, hi=940.0):
    return np.maximum(lo - x, 0.0) + np.maximum(x - hi, 0.0)


def btb_wtw_regional(ref, out, k=7, lo=64.0, hi=940.0):
    """Regional excursion preserved: box-filtered excursion of out over ref on pixels whose region in the reference
    has excursion; 1.0 = preserved, < 1 = clipped or lost (capped at 1 per region)."""
    er = box(excursion(ref, lo, hi), k)
    eo = box(excursion(out, lo, hi), k)
    m = er > 0.5
    if not m.any():
        return dict(n=0, kept=None)
    return dict(n=int(m.sum()), kept=float(np.minimum(eo[m] / er[m], 1.0).mean()))


def btb_wtw_gate(arm, control, tol=0.02):
    """V3 decision: an arm passes when its regional kept share is within tol of the control arm (or better).
    No absolute threshold: a lossy master is itself lossy at the limits."""
    if arm["kept"] is None or control["kept"] is None:
        return dict(ok=None, reason="no excursion regions in the reference")
    return dict(ok=bool(arm["kept"] >= control["kept"] - tol), delta=arm["kept"] - control["kept"])


# ---- chroma: truth = the master's own 4:2:0 chroma (1920x1080); NOT true 4:4:4 (stated limitation) ----
def decimate2(c):
    h, w = c.shape[0] // 2 * 2, c.shape[1] // 2 * 2
    c = np.asarray(c, np.float64)[:h, :w]
    return 0.25 * (c[0::2, 0::2] + c[1::2, 0::2] + c[0::2, 1::2] + c[1::2, 1::2])


def psnr(a, b, peak=1023.0):
    mse = float(np.mean((np.asarray(a, np.float64) - np.asarray(b, np.float64)) ** 2))
    return 99.0 if mse <= 1e-12 else float(10 * np.log10(peak * peak / mse))


def chroma_metrics(cb_out, cr_out, cb_truth, cr_truth):
    """PSNR on Cb/Cr plus the gradient ratio out/truth (> 1 bleeds colour energy, < 1 smears)."""
    def g(c):
        return np.abs(np.diff(c, axis=1)).mean() + np.abs(np.diff(c, axis=0)).mean()
    return dict(psnr_cb=psnr(cb_out, cb_truth), psnr_cr=psnr(cr_out, cr_truth),
                grad_ratio_cb=g(cb_out) / max(g(cb_truth), 1e-9), grad_ratio_cr=g(cr_out) / max(g(cr_truth), 1e-9))


# ---- V4: f32 precision + 12-bit ramp ----
def ramp12(w=1024, h=4):
    return np.tile(np.linspace(0, 4095, w), (h, 1))


def ramp_precision(resample_fn, name="lanczos3", out_w=2048):
    """Max abs error in 12-bit codes of f32 (and f16) resample vs f64 on a 12-bit ramp, interior only.
    Pass = f32 <= 1 LSB at 12-bit; f16 is expected to FAIL (the test must be able to fail)."""
    r = ramp12()
    a64 = resample_fn(r, name, (r.shape[0], out_w), np.float64)
    a32 = resample_fn(r, name, (r.shape[0], out_w), np.float32)
    a16 = resample_fn(r, name, (r.shape[0], out_w), np.float16)
    sl = np.s_[:, 16:-16]
    return dict(f32_err=float(np.abs(a32.astype(np.float64) - a64)[sl].max()),
                f16_err=float(np.abs(a16.astype(np.float64) - a64)[sl].max()))
