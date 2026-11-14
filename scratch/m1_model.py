# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""CPU model of the refs/123 v2 N1.2 hybrid (scratch, harness only; no product code).

Branches: a separable 1-D sampler with the KernelTable shapes (lanczos2/3/4, catmull_rom, mitchell,
hermite). The GPU arms (libplacebo PlScaleSweep) replace the branch renders in the GPU window; the BLEND
is always this numpy law, so static arms need no product build:
    out = sharp + (1 - w) * (alias_safe - sharp),  w = w_base * edge_term * grain_term * motion_term * bitrate_term
Every term is an array or scalar in [0,1]; inputs come from the shared products in the product (kEdgeMap,
P10g, P3/P3r); here they are supplied by the caller (never computed privately as a product feature).
"""
import numpy as np

KERNELS = {  # name -> (support radius, function)
    "lanczos2": (2.0, lambda x: np.sinc(x) * np.sinc(x / 2.0)),
    "lanczos3": (3.0, lambda x: np.sinc(x) * np.sinc(x / 3.0)),
    "lanczos4": (4.0, lambda x: np.sinc(x) * np.sinc(x / 4.0)),
}

def _cubic(b, c):
    def f(x):
        x = np.abs(x)
        k1 = ((12 - 9 * b - 6 * c) * x**3 + (-18 + 12 * b + 6 * c) * x**2 + (6 - 2 * b)) / 6.0
        k2 = ((-b - 6 * c) * x**3 + (6 * b + 30 * c) * x**2 + (-12 * b - 48 * c) * x + (8 * b + 24 * c)) / 6.0
        return np.where(x < 1, k1, np.where(x < 2, k2, 0.0))
    return (2.0, f)

KERNELS["catmull_rom"] = _cubic(0.0, 0.5)
KERNELS["mitchell"] = _cubic(1.0 / 3.0, 1.0 / 3.0)
KERNELS["hermite"] = (1.0, lambda x: np.where(np.abs(x) < 1, 2 * np.abs(x)**3 - 3 * np.abs(x)**2 + 1, 0.0))

def _weights(name, n_in, n_out, dtype=np.float64):
    rad, f = KERNELS[name]
    scale = n_in / n_out                       # < 1 for an upscale (no kernel widening)
    ctr = (np.arange(n_out) + 0.5) * scale - 0.5
    taps = int(np.ceil(rad)) * 2
    first = np.floor(ctr).astype(int) - taps // 2 + 1
    idx = first[:, None] + np.arange(taps)[None, :]
    w = f(idx - ctr[:, None]).astype(dtype)
    w /= w.sum(axis=1, keepdims=True)
    return np.clip(idx, 0, n_in - 1), w

def resample(img, name, out_hw, dtype=np.float64):
    """Separable resample of a 2-D plane (edge-clamped). Returns the unclipped result (like libplacebo before clamp)."""
    a = np.asarray(img, dtype=dtype)
    oh, ow = out_hw
    ix, wx = _weights(name, a.shape[1], ow, dtype)
    a = np.sum(a[:, ix] * wx[None, :, :], axis=2)
    iy, wy = _weights(name, a.shape[0], oh, dtype)
    return np.sum(a[iy] * wy[:, :, None], axis=1)

def blend(sharp, alias_safe, w_base=1.0, edge=1.0, grain=1.0, motion=1.0, bitrate=1.0):
    w = np.clip(w_base * np.asarray(edge) * np.asarray(grain) * np.asarray(motion) * np.asarray(bitrate), 0.0, 1.0)
    return sharp + (1.0 - w) * (alias_safe - sharp)

def hybrid(img, out_hw, sharp="lanczos3", safe="catmull_rom", **terms):
    return blend(resample(img, sharp, out_hw), resample(img, safe, out_hw), **terms)

def edge_term(edge_map, lo, hi):
    """Consumer ramp edge_lo..edge_hi on a shared kEdgeMap strength (the ramp lives in the scaler, N1.2)."""
    t = np.clip((np.asarray(edge_map, dtype=np.float64) - lo) / max(hi - lo, 1e-9), 0.0, 1.0)
    return t * t * (3 - 2 * t)
