# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD2 study kit: shared helpers (luma IO, blur/block utilities, flow composition, region classes).

Luma only, 10-bit codes as float32. Flows follow the td_vectors contract (<dir>/flow_<a>_<b>.npy on a 4 px grid,
frame_b(p + F(p)) ~ frame_a(p)); composition reuses td_vectors.available_detail.Flows/bilinear unchanged.
"""
import json
import os
import sys

import numpy as np

import cv2

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "td_vectors"))
sys.path.insert(0, os.path.dirname(HERE))
import available_detail as ad  # noqa: E402
import vecgen as vg  # noqa: E402

cv2.setNumThreads(2)
BLK = 16
STUDY = os.environ.get("TD2_STUDY", r"D:\codex\td2-study")


def load_case(case_id, data_json=None):
    p = data_json or os.path.join(STUDY, "data", "data.json")
    with open(p, encoding="utf8") as f:
        for c in json.load(f)["cases"]:
            if c["id"] == case_id:
                return c
    raise KeyError(case_id)


def read_luma(path, w, h, a=0, b=None, dtype=np.float32):
    """frames [a, b) of a yuv420p10le raw file, luma only."""
    fb = w * h * 3
    n = os.path.getsize(path) // fb
    b = n if b is None else min(b, n)
    out = np.empty((b - a, h, w), dtype)
    with open(path, "rb") as f:
        f.seek(a * fb)
        for i in range(b - a):
            out[i] = np.frombuffer(f.read(fb)[:w * h * 2], np.uint16).reshape(h, w)
    return out


def G(x, s):
    return cv2.GaussianBlur(x, (0, 0), s, borderType=cv2.BORDER_REPLICATE)


def hb(x, sigma=1.0):
    """fine band (the f045d945 / available_detail definition: x - Gaussian(1 px))."""
    return x - G(x, sigma)


def bsum(x):
    return ad.bsum(x)


def bmean(x):
    h, w = x.shape
    gh, gw = h // BLK, w // BLK
    return x[:gh * BLK, :gw * BLK].reshape(gh, BLK, gw, BLK).mean(axis=(1, 3))


def px_mask(bm, h, w):
    """block mask (gh, gw) -> pixel mask (h, w) float32 (edge pixels beyond the grid repeat the last block)."""
    up = np.kron(bm.astype(np.float32), np.ones((BLK, BLK), np.float32))
    pad_h, pad_w = max(0, h - up.shape[0]), max(0, w - up.shape[1])
    if pad_h or pad_w:
        up = np.pad(up, ((0, pad_h), (0, pad_w)), mode="edge")
    return up[:h, :w]


def bilinear(F, Gf):
    return ad.bilinear(F, Gf)


def warp(b, F):
    return vg.warp(b, F)


def psnr(sse, n, peak=1023.0):
    return 10 * np.log10(peak ** 2 / max(sse / max(n, 1), 1e-9))


class _RawFlows(ad.Flows):
    """Flows whose raw 4 px-grid files can be preloaded (disk reads outside any timed region); the dense grid-up stays lazy."""

    def __init__(self, d, h, w):
        ad.Flows.__init__(self, d, h, w)
        self.raw = {}

    def pair(self, a, b):
        k = (a, b)
        if k not in self.cache:
            arr = self.raw.get(k)
            if arr is None:
                arr = np.load(os.path.join(self.d, "flow_%06d_%06d.npy" % (a, b)))
            self.cache[k] = vg.grid_up(arr, self.h, self.w)
        return self.cache[k]


class FlowSet:
    """dense flows for one clip from a vector directory; thin wrapper on available_detail.Flows."""

    def __init__(self, d, h, w, off=0):
        """off: absolute index of array frame 0 (flow files are named by absolute frame index)."""
        self.f = _RawFlows(d, h, w); self.off = off
        self.h, self.w = h, w

    def preload(self, T):
        """read every raw flow file the carry modes use (pairs (t, t-1) and (t-1, t), t < T) into memory, so no mode's timed
        region contains a disk read (perframe reads none: the cost comparison must not charge carry for I/O)."""
        for t in range(1, T):
            for a, b in ((t, t - 1), (t - 1, t)):
                k = (a + self.off, b + self.off)
                if k not in self.f.raw and os.path.isfile(os.path.join(self.f.d, "flow_%06d_%06d.npy" % k)):
                    self.f.raw[k] = np.load(os.path.join(self.f.d, "flow_%06d_%06d.npy" % k))

    def pair(self, a, b):
        return self.f.pair(a + self.off, b + self.off)

    def trim(self, keep):
        self.f.trim(keep + self.off)

    def has(self, a, b):
        return os.path.isfile(os.path.join(self.f.d, "flow_%06d_%06d.npy" % (a, b)))


def classes(m, mot, tdiff=None, static_tdiff=2.5):
    """per-16 px block class masks from a MASTER (or reference) frame and block motion magnitude (px/frame).
    The f045d945 definitions (region4k.classes) plus sky and camera-moving classes. Returns dict name -> bool (gh,gw)."""
    H_, W_ = m.shape
    hm = hb(m)
    ym = bmean(G(m, 1.0))
    L2 = G(m, 2.0)
    gx = cv2.Sobel(L2, cv2.CV_32F, 1, 0, ksize=3) / 8.0
    gy = cv2.Sobel(L2, cv2.CV_32F, 0, 1, ksize=3) / 8.0
    grad = bmean(np.sqrt(gx * gx + gy * gy))
    em = bmean(hm * hm)
    v = np.clip((ym - 64) / 876.0, 0, 1)
    # f045d945: static = master-derived flow < 0.25 px. Kit runs pass tdiff (block mean |G2(M_t) - G2(M_t-1)|, codes,
    # from the MASTER): coded-stream flows are noisy at low rungs and call nearly every block "moving".
    static = (mot < 0.25) if tdiff is None else (tdiff < static_tdiff)
    d1 = v < 0.287
    d2 = (v >= 0.287) & (v < 0.749)
    smooth = (em < 6) & (grad < 1.0)
    edge = grad > 10
    tex = (em > 15) & ~edge
    gh = ym.shape[0]
    top = (np.arange(gh)[:, None] < 0.45 * gh) & np.ones_like(static)
    cl = {"all": np.ones_like(static), "static": static, "dark<5nit": d1, "dark5-50nit": d2,
          "static&dark<50nit": static & (d1 | d2), "smooth": smooth, "static_smooth": static & smooth,
          "sky": smooth & top & (v > 0.35), "texture": tex, "edge": edge,
          "camera": (mot >= 1.5) & ~edge & ~static, "fast>2px": mot > 2.0}
    return cl


def block_motion(F):
    """mean |flow| per 16 px block (px/frame) from a dense flow field (H, W, 2)."""
    return bmean(np.sqrt((F ** 2).sum(-1)))
