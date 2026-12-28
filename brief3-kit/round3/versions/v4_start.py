"""picture_build.py: Half-Size Dual-Domain Structure-Guided Layer Warp (Round 2).

Implements:
- draw_ab(A, B, fwd, bwd, s, state=None): synthesis at phase s in [0, 1] using A and B.
- draw_a(A, B, fwd, bwd, s, state=None): synthesis at phase s drawing pixels from A alone.
- draw(A, B, fwd, bwd, s, state=None): primary entry point (calls draw_ab; supports 2D luma or 3D colour, 1080p, 4K, and any non-multiple-of-16 crop).
- draw_yuv420(YA, UVA, YB, UVB, fwd, bwd, s, state=None): 4:2:0 luma + half-res UV chroma synthesis.
- source(A, B, fwd, bwd, s, state=None): per-pixel provenance ('A', 'B', or 'mixed') for draw_ab.
- reset_state(): resets the default sequential pair-to-pair temporal state.

Only numpy is used. Fixed-pass, gather-only, zero sorting, zero unbounded loops.
"""
import numpy as np

class TemporalState:
    """Compact inter-pair state (~259 KB at 4K: 1 scalar + two 240x135 block grids)."""
    def __init__(self):
        self.reset()

    def reset(self):
        self.g_amb_prev = 1.0
        self.sigma_blk_prev = None
        self.pb_blk_prev = None
        self.u1_blk_prev = None
        self.prev_hb = None
        self.prev_ha = None
        self.prev_shape = None
        self.pair_key = None
        self.pair_cache = None

_DEFAULT_STATE = TemporalState()

def reset_state():
    """Clear default module-level inter-pair temporal state."""
    _DEFAULT_STATE.reset()

def fetch(I, x, y):
    h, w = I.shape[:2]
    return I[np.clip(y, 0, h - 1).astype(np.int32), np.clip(x, 0, w - 1).astype(np.int32)]

def lin(I, x, y):
    gx, gy = x - 0.5, y - 0.5
    x0, y0 = np.floor(gx), np.floor(gy)
    a, b = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)
    if I.ndim == 3:
        a, b = a[..., None], b[..., None]
    return (1.0 - b) * ((1.0 - a) * fetch(I, x0, y0) + a * fetch(I, x0 + 1, y0)) + \
           b * ((1.0 - a) * fetch(I, x0, y0 + 1) + a * fetch(I, x0 + 1, y0 + 1))

def lin_bt(I_self, lo_self, hi_self, I_other, qx, qy):
    """
    Birchfield & Tomasi (1998) sampling-insensitive dissimilarity from the 4 bilinear taps at (qx, qy).
    Eliminates half-pixel Nyquist aliasing on 6-px slanted masts, thin straps, and small high-contrast letters
    at zero extra texture reads beyond the 4 taps of lin(I_other, qx, qy).
    """
    gx, gy = qx - 0.5, qy - 0.5
    x0, y0 = np.floor(gx), np.floor(gy)
    a, b = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)
    f00 = fetch(I_other, x0, y0)
    f10 = fetch(I_other, x0 + 1, y0)
    f01 = fetch(I_other, x0, y0 + 1)
    f11 = fetch(I_other, x0 + 1, y0 + 1)
    val = (1.0 - b) * ((1.0 - a) * f00 + a * f10) + b * ((1.0 - a) * f01 + a * f11)
    fmin = np.minimum(np.minimum(f00, f10), np.minimum(f01, f11))
    fmax = np.maximum(np.maximum(f00, f10), np.maximum(f01, f11))
    o_lo = 0.5 * (val + fmin)
    o_hi = 0.5 * (val + fmax)
    d_ab = np.maximum(0.0, np.maximum(I_self - o_hi, o_lo - I_self))
    d_ba = np.maximum(0.0, np.maximum(val - hi_self, lo_self - val))
    return np.minimum(d_ab, d_ba), val

def _bt_bounds_half(hI):
    p = np.pad(hI, 1, mode="edge")
    nmin = np.minimum(np.minimum(p[:-2, 1:-1], p[2:, 1:-1]), np.minimum(p[1:-1, :-2], p[1:-1, 2:]))
    nmax = np.maximum(np.maximum(p[:-2, 1:-1], p[2:, 1:-1]), np.maximum(p[1:-1, :-2], p[1:-1, 2:]))
    return 0.5 * (hI + np.minimum(hI, nmin)), 0.5 * (hI + np.maximum(hI, nmax))

def cubic(I, x, y):
    gx, gy = x - 0.5, y - 0.5
    x0, y0 = np.floor(gx), np.floor(gy)
    t, u = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)
    wx = (
        t * (-0.5 + t * (1.0 - 0.5 * t)),
        1.0 + t * t * (-2.5 + 1.5 * t),
        t * (0.5 + t * (2.0 - 1.5 * t)),
        t * t * (-0.5 + 0.5 * t),
    )
    wy = (
        u * (-0.5 + u * (1.0 - 0.5 * u)),
        1.0 + u * u * (-2.5 + 1.5 * u),
        u * (0.5 + u * (2.0 - 1.5 * u)),
        u * u * (-0.5 + 0.5 * u),
    )
    if I.ndim == 3:
        wx = tuple(w[..., None] for w in wx)
        wy = tuple(w[..., None] for w in wy)
    out = np.zeros(t.shape + (() if I.ndim == 2 else (I.shape[2],)), dtype=np.float32)
    for j in range(4):
        row = np.zeros_like(out)
        yj = y0 + (j - 1)
        for i in range(4):
            row += wx[i] * fetch(I, x0 + (i - 1), yj)
        out += wy[j] * row
    return out

def _smoothstep(lo, hi, x):
    t = np.clip((x - lo) / np.maximum(hi - lo, 1e-6), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)

def _to_luma(I):
    if I.ndim == 2:
        return I
    if I.shape[2] >= 3:
        return (0.2126 * I[..., 0] + 0.7152 * I[..., 1] + 0.0722 * I[..., 2]).astype(np.float32)
    return I[..., 0].astype(np.float32)

def _pad_frame_and_vectors(A, B, fwd, bwd):
    """Pads arbitrary (H, W) (including 1080p = 67.5 blocks and odd crops) cleanly to 16-px grid."""
    H, W = A.shape[:2]
    Hp = ((H + 15) // 16) * 16
    Wp = ((W + 15) // 16) * 16
    ph, pw = Hp - H, Wp - W
    if ph or pw:
        pad_spec = ((0, ph), (0, pw)) if A.ndim == 2 else ((0, ph), (0, pw), (0, 0))
        Ap = np.pad(A, pad_spec, mode="edge")
        Bp = np.pad(B, pad_spec, mode="edge")
    else:
        Ap, Bp = A, B

    bh, bw = Hp // 16, Wp // 16

    def _fit_vec(F):
        F = np.asarray(F, dtype=np.float32)
        fh, fw = F.shape[:2]
        if fh < bh or fw < bw:
            F = np.pad(F, ((0, max(0, bh - fh)), (0, max(0, bw - fw)), (0, 0)), mode="edge")
        return F[:bh, :bw]

    return Ap, Bp, _fit_vec(fwd), _fit_vec(bwd), H, W

def _binom3x3(M):
    p = np.pad(M, ((0, 0), (1, 1)) + (() if M.ndim == 2 else ((0, 0),)), mode="edge")
    h = 0.25 * (p[:, :-2] + 2.0 * p[:, 1:-1] + p[:, 2:])
    p2 = np.pad(h, ((1, 1), (0, 0)) + (() if M.ndim == 2 else ((0, 0),)), mode="edge")
    return (0.25 * (p2[:-2, :] + 2.0 * p2[1:-1, :] + p2[2:, :])).astype(np.float32)

def _dilate_max(M, r=1):
    out = M.copy()
    for _ in range(r):
        q = out.copy()
        q[1:] = np.maximum(q[1:], out[:-1])
        q[:-1] = np.maximum(q[:-1], out[1:])
        q[:, 1:] = np.maximum(q[:, 1:], out[:, :-1])
        q[:, :-1] = np.maximum(q[:, :-1], out[:, 1:])
        out = q
    return out

def _half_and_structure(I):
    """Pass 1a: Fused half-res luma + gradients, 16x16 structure tensor, and local noise/contrast scale."""
    Hp, Wp = I.shape
    bh, bw = Hp // 16, Wp // 16
    hh, hw = Hp // 2, Wp // 2

    Ix = np.zeros_like(I)
    Iy = np.zeros_like(I)
    Ix[:, 1:-1] = 0.5 * (I[:, 2:] - I[:, :-2])
    Iy[1:-1, :] = 0.5 * (I[2:, :] - I[:-2, :])

    Jxx = (Ix * Ix).reshape(bh, 16, bw, 16).mean((1, 3))
    Jyy = (Iy * Iy).reshape(bh, 16, bw, 16).mean((1, 3))
    Jxy = (Ix * Iy).reshape(bh, 16, bw, 16).mean((1, 3))
    tr = Jxx + Jyy
    det = np.sqrt(np.maximum(0.0, (Jxx - Jyy) ** 2 + 4.0 * Jxy ** 2))
    lam1 = (0.5 * (tr + det)).astype(np.float32)
    lam2 = (0.5 * np.maximum(0.0, tr - det)).astype(np.float32)
    ang = 0.5 * np.arctan2(2.0 * Jxy, Jxx - Jyy)
    e1x, e1y = np.cos(ang).astype(np.float32), np.sin(ang).astype(np.float32)
    e2x, e2y = -e1y, e1x

    hI = I.reshape(hh, 2, hw, 2).mean((1, 3)).astype(np.float32)
    ghx = np.zeros_like(hI)
    ghy = np.zeros_like(hI)
    ghx[:, 1:-1] = 0.5 * (hI[:, 2:] - hI[:, :-2])
    ghy[1:-1, :] = 0.5 * (hI[2:, :] - hI[:-2, :])
    gh = np.hypot(ghx, ghy).astype(np.float32)

    p = np.pad(hI, 1, mode="edge")
    lap = np.abs(hI - 0.25 * (p[:-2, 1:-1] + p[2:, 1:-1] + p[1:-1, :-2] + p[1:-1, 2:]))
    lap_blk = lap.reshape(bh, 8, bw, 8).mean((1, 3))
    struct_e = np.sqrt(np.maximum(lam1, 0.0))
    w_calm = np.exp(-struct_e / np.maximum(1.5 * lap_blk + 4.0, 4.0)).astype(np.float32)
    sigma_grain_half = float((w_calm * lap_blk).sum() / (w_calm.sum() + 1e-5)) * 1.48
    sigma_grain_full = 2.0 * sigma_grain_half

    Ib = hI.reshape(bh, 8, bw, 8).mean((1, 3))
    h_blk = hI.reshape(bh, 8, bw, 8)
    blk_ptp = (h_blk.max((1, 3)) - h_blk.min((1, 3))).astype(np.float32)
    ib_max = _dilate_max(Ib, r=3)
    ib_min = -_dilate_max(-Ib, r=3)
    range_loc = _binom3x3(_binom3x3(np.maximum(ib_max - ib_min, 16.0)))
    glob_range = float(np.maximum(Ib.max() - Ib.min(), 16.0))
    eff_range = np.maximum(range_loc, 0.18 * glob_range)
    sigma_loc_blk = np.sqrt((0.045 * eff_range) ** 2 + (1.15 * sigma_grain_full) ** 2 + 5.5 ** 2).astype(np.float32)

    grad_floor_blk = np.maximum(3.0 + 0.55 * (sigma_grain_full ** 2), (0.015 * eff_range) ** 2).astype(np.float32)
    min_ptp = max(10.0, 2.4 * sigma_grain_full)
    grad_floor_blk = np.where(blk_ptp < min_ptp, 1e9, grad_floor_blk).astype(np.float32)

    return hI, ghx, ghy, gh, lam1, lam2, e1x, e1y, e2x, e2y, sigma_loc_blk, grad_floor_blk, eff_range, glob_range

def _best_fb_2x2(v, F_other):
    bh, bw = v.shape[:2]
    by_g, bx_g = np.mgrid[0:bh, 0:bw]
    lx0 = np.floor(bx_g + v[..., 0] / 16.0).astype(np.int32)
    ly0 = np.floor(by_g + v[..., 1] / 16.0).astype(np.int32)
    best_fb = np.full((bh, bw), 1e9, dtype=np.float32)
    best_vo = np.zeros((bh, bw, 2), dtype=np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            vo_c = fetch(F_other[..., :2], lx0 + dx, ly0 + dy)
            fb_c = np.hypot(v[..., 0] + vo_c[..., 0], v[..., 1] + vo_c[..., 1])
            upd = fb_c < best_fb
            best_fb = np.where(upd, fb_c, best_fb)
            best_vo = np.where(upd[..., None], vo_c, best_vo)
    return best_fb, best_vo

def _jfa_nearest_distinct_4(seed_v, seed_mask, seed_w):
    """Rong & Tan (2006) 4-slot Jump Flooding on 16x16 block grid (6 fixed steps: 32,16,8,4,2,1)."""
    bh, bw = seed_mask.shape
    by_g, bx_g = np.mgrid[0:bh, 0:bw]
    sv = np.zeros((bh, bw, 4, 2), dtype=np.float32)
    sw = np.zeros((bh, bw, 4), dtype=np.float32)
    sox = np.full((bh, bw, 4), 1e4, dtype=np.float32)
    soy = np.full((bh, bw, 4), 1e4, dtype=np.float32)
    sd2 = np.full((bh, bw, 4), 1e9, dtype=np.float32)

    sv[..., 0, :] = np.where(seed_mask[..., None], seed_v, 0.0)
    sw[..., 0] = np.where(seed_mask, seed_w, 0.0)
    sox[..., 0] = np.where(seed_mask, bx_g.astype(np.float32), 1e4)
    soy[..., 0] = np.where(seed_mask, by_g.astype(np.float32), 1e4)
    sd2[..., 0] = np.where(seed_mask, 0.0, 1e9)

    for st in (32, 16, 8, 4, 2, 1):
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dx == 0 and dy == 0:
                    continue
                nx, ny = bx_g + dx * st, by_g + dy * st
                in_b = (nx >= 0) & (nx < bw) & (ny >= 0) & (ny < bh)
                nv = fetch(sv, nx, ny)
                nw = fetch(sw, nx, ny)
                nox = fetch(sox, nx, ny)
                noy = fetch(soy, nx, ny)
                for k in range(4):
                    act = in_b & (nw[..., k] > 0.0)
                    if not act.any():
                        continue
                    cv, cw = nv[..., k, :], nw[..., k]
                    cox, coy = nox[..., k], noy[..., k]
                    cd2 = (bx_g - cox) ** 2 + (by_g - coy) ** 2

                    matched = np.zeros((bh, bw), dtype=bool)
                    for s_idx in range(4):
                        same = act & (sw[..., s_idx] > 0.0) & (
                            np.hypot(cv[..., 0] - sv[..., s_idx, 0], cv[..., 1] - sv[..., s_idx, 1]) <= 3.5
                        )
                        closer = same & (cd2 < sd2[..., s_idx])
                        sv[..., s_idx, :] = np.where(closer[..., None], cv, sv[..., s_idx, :])
                        sw[..., s_idx] = np.where(closer, cw, sw[..., s_idx])
                        sox[..., s_idx] = np.where(closer, cox, sox[..., s_idx])
                        soy[..., s_idx] = np.where(closer, coy, soy[..., s_idx])
                        sd2[..., s_idx] = np.where(closer, cd2, sd2[..., s_idx])
                        matched |= same

                    rem = act & (~matched)
                    if not rem.any():
                        continue
                    worst_idx = np.argmax(sd2, axis=-1)
                    for s_idx in range(4):
                        rep = rem & (worst_idx == s_idx) & (cd2 < sd2[..., s_idx])
                        sv[..., s_idx, :] = np.where(rep[..., None], cv, sv[..., s_idx, :])
                        sw[..., s_idx] = np.where(rep, cw, sw[..., s_idx])
                        sox[..., s_idx] = np.where(rep, cox, sox[..., s_idx])
                        soy[..., s_idx] = np.where(rep, coy, soy[..., s_idx])
                        sd2[..., s_idx] = np.where(rep, cd2, sd2[..., s_idx])
    return sv, sw, sd2

def _clean_single_block_field(F_self, F_other, lam1, lam2, e1x, e1y, e2x, e2y, grad_floor_blk):
    """Pass 1b: Project out unverified 1D-aperture tangential drift while preserving verified 2D flow."""
    v = F_self[..., :2].astype(np.float32).copy()
    trust = F_self[..., 2] > 0.5
    vmag = np.hypot(v[..., 0], v[..., 1])

    best_fb, best_vo = _best_fb_2x2(v, F_other)
    vo_mag = np.hypot(best_vo[..., 0], best_vo[..., 1])
    rt = np.abs((v[..., 0] + best_vo[..., 0]) * e2x + (v[..., 1] + best_vo[..., 1]) * e2y)

    ver2d = trust & (lam1 > grad_floor_blk) & (lam2 >= 0.02 * lam1) & (best_fb <= 1.5)
    is_1d = (lam1 > grad_floor_blk) & (lam2 < 0.035 * lam1)
    bad_tan = is_1d & (vmag > 0.5) & (((vo_mag > 0.5) & (rt > 0.75)) | (~trust))

    vn = v[..., 0] * e1x + v[..., 1] * e1y
    vt_new = np.zeros_like(vn)
    if ver2d.any():
        sv2, sw2, sd2 = _jfa_nearest_distinct_4(v, ver2d, lam2)
        vn_proj = sv2[..., 0] * e1x[..., None] + sv2[..., 1] * e1y[..., None]
        match_w = (sw2 / (1.0 + 0.05 * sd2)) * ((sw2 > 0.0) & (np.abs(vn_proj - vn[..., None]) <= 4.0))
        w_sum = match_w.sum(-1)
        vt_cand = (match_w * (sv2[..., 0] * e2x[..., None] + sv2[..., 1] * e2y[..., None])).sum(-1)
        vt_new = np.where(w_sum > 0.0, vt_cand / np.maximum(w_sum, 1e-6), 0.0)

    vx_c = np.where(bad_tan, vn * e1x + vt_new * e2x, v[..., 0])
    vy_c = np.where(bad_tan, vn * e1y + vt_new * e2y, v[..., 1])

    edge_has = lam1 > grad_floor_blk
    edge_ok = edge_has & (trust | (best_fb <= 2.5))
    if edge_ok.any():
        sve, swe, _ = _jfa_nearest_distinct_4(np.stack([vx_c, vy_c], axis=-1), edge_ok, lam1)
        dist_slots = np.where(
            swe > 0.0,
            np.hypot(vx_c[..., None] - sve[..., 0], vy_c[..., None] - sve[..., 1]),
            1e9,
        )
        has_edge_support = dist_slots.min(-1) <= np.maximum(4.5, 0.16 * vmag)
    else:
        has_edge_support = np.zeros_like(trust)

    flat_halluc = (~edge_has) & ((~trust) | ((vmag > 0.5) & (~has_edge_support)))
    vx_c = np.where(flat_halluc, 0.0, vx_c)
    vy_c = np.where(flat_halluc, 0.0, vy_c)
    valid = (~flat_halluc) & (trust | edge_has)
    return np.stack([vx_c, vy_c], axis=-1), valid

def _fit_ambient_field(V_self, val_self, V_opp_fwd, val_opp, grad_w, w_amb):
    """6-parameter affine + smooth local camera/background motion model L0 (handles pan, zoom, depth slant)."""
    bh, bw = val_self.shape
    by_g, bx_g = np.mgrid[0:bh, 0:bw]
    nx = ((bx_g + 0.5) / max(bw, 1) - 0.5).astype(np.float32)
    ny = ((by_g + 0.5) / max(bh, 1) - 0.5).astype(np.float32)

    probes = [np.array([0.0, 0.0], dtype=np.float32)]
    for iy in range(5):
        py = min(bh - 1, 1 + (iy * bh) // 5)
        for ix in range(8):
            px = min(bw - 1, 1 + (ix * bw) // 8)
            if val_self[py, px]:
                probes.append(V_self[py, px])
            if val_opp[py, px]:
                probes.append(V_opp_fwd[py, px])
    probes = np.stack(probes, axis=0)
    best_sc_t = -1.0
    v_trans = np.zeros(2, dtype=np.float32)
    for k in range(probes.shape[0]):
        pk = probes[k]
        tol = max(4.5, 0.16 * float(np.hypot(pk[0], pk[1])))
        inl = np.hypot(V_self[..., 0] - pk[0], V_self[..., 1] - pk[1]) <= tol
        sc = float((w_amb * inl).sum())
        if sc > best_sc_t:
            best_sc_t = sc
            ws = float((w_amb * inl).sum())
            v_trans = ((V_self * (w_amb * inl)[..., None]).sum((0, 1)) / ws) if ws > 1e-5 else pk

    V_trans_grid = np.broadcast_to(v_trans[None, None, :], (bh, bw, 2)).copy()

    is_border = (bx_g < max(2, bw // 8)) | (bx_g >= bw - max(2, bw // 8)) | \
                (by_g < max(2, bh // 8)) | (by_g >= bh - max(2, bh // 8))
    tol_t0 = np.maximum(4.2, 0.16 * np.hypot(V_trans_grid[..., 0], V_trans_grid[..., 1]))
    inl_t0 = val_self & (np.hypot(V_self[..., 0] - V_trans_grid[..., 0], V_self[..., 1] - V_trans_grid[..., 1]) <= tol_t0)
    border_w_tot = float((w_amb * is_border).sum())
    border_t_frac = float((w_amb * is_border * inl_t0).sum()) / max(border_w_tot, 1e-5)

    V_aff_grid = V_trans_grid.copy()
    w_aff_blend = 0.0
    if (border_w_tot > 1e-3) and (border_t_frac < 0.78):
        v_avg_nbr = _binom3x3(V_self)
        smooth_blk = val_self & (np.hypot(V_self[..., 0] - v_avg_nbr[..., 0], V_self[..., 1] - v_avg_nbr[..., 1]) <= 2.8)
        w_irl = (w_amb * smooth_blk.astype(np.float32) * (0.35 + 1.65 * is_border.astype(np.float32))).astype(np.float64)
        if (smooth_blk.sum() >= 12) and (w_irl.sum() > 1e-3):
            ones = np.ones_like(nx, dtype=np.float64)
            Phi = np.stack([ones, nx.astype(np.float64), ny.astype(np.float64)], axis=-1)
            Vx64, Vy64 = V_self[..., 0].astype(np.float64), V_self[..., 1].astype(np.float64)
            w_cur = w_irl.copy()
            valid_aff = True
            px_coef = np.array([v_trans[0], 0.0, 0.0], dtype=np.float64)
            py_coef = np.array([v_trans[1], 0.0, 0.0], dtype=np.float64)
            for _ in range(4):
                P_w = Phi * w_cur[..., None]
                ATA = np.einsum("ijk,ijl->kl", P_w, Phi) + 1e-4 * np.eye(3)
                rhs_x = np.einsum("ijk,ij->k", P_w, Vx64)
                rhs_y = np.einsum("ijk,ij->k", P_w, Vy64)
                try:
                    px_coef = np.linalg.solve(ATA, rhs_x)
                    py_coef = np.linalg.solve(ATA, rhs_y)
                except np.linalg.LinAlgError:
                    valid_aff = False
                    break
                res = np.hypot(Vx64 - (Phi @ px_coef), Vy64 - (Phi @ py_coef))
                w_cur = w_irl / np.maximum(1.0, (res / 2.8) ** 2)

            max_rate_x, max_rate_y = 0.25 * (bw * 16.0), 0.25 * (bh * 16.0)
            if valid_aff and max(abs(px_coef[1]), abs(px_coef[2])) <= max_rate_x and max(abs(py_coef[1]), abs(py_coef[2])) <= max_rate_y:
                cand_aff = np.stack([(Phi @ px_coef).astype(np.float32), (Phi @ py_coef).astype(np.float32)], axis=-1)
                tol_a = np.maximum(4.0, 0.15 * np.hypot(cand_aff[..., 0], cand_aff[..., 1]))
                inl_a = val_self & (np.hypot(V_self[..., 0] - cand_aff[..., 0], V_self[..., 1] - cand_aff[..., 1]) <= tol_a)
                border_a_frac = float((w_amb * is_border * inl_a).sum()) / max(border_w_tot, 1e-5)
                q0 = (inl_a & is_border & (nx <= 0) & (ny <= 0)).any()
                q1 = (inl_a & is_border & (nx > 0) & (ny <= 0)).any()
                q2 = (inl_a & is_border & (nx <= 0) & (ny > 0)).any()
                q3 = (inl_a & is_border & (nx > 0) & (ny > 0)).any()
                if (int(q0) + int(q1) + int(q2) + int(q3)) >= 3:
                    w_aff_blend = float(_smoothstep(0.15, 0.30, border_a_frac - border_t_frac))
                    V_aff_grid = cand_aff

    V_base = (1.0 - w_aff_blend) * V_trans_grid + w_aff_blend * V_aff_grid
    amb_tol = np.maximum(4.5, 0.16 * np.hypot(V_base[..., 0], V_base[..., 1]))

    is_amb_self = val_self & (np.hypot(V_self[..., 0] - V_base[..., 0], V_self[..., 1] - V_base[..., 1]) <= amb_tol)
    is_amb_opp = (~is_amb_self) & val_opp & (np.hypot(V_opp_fwd[..., 0] - V_base[..., 0], V_opp_fwd[..., 1] - V_base[..., 1]) <= amb_tol)
    res_raw = np.where(
        is_amb_self[..., None],
        V_self - V_base,
        np.where(is_amb_opp[..., None], V_opp_fwd - V_base, 0.0),
    )
    w_bg_blk = np.where(is_amb_self, grad_w + 2e-3, np.where(is_amb_opp, 0.5 * grad_w + 1e-3, 0.0)).astype(np.float32)

    num_bg = res_raw * w_bg_blk[..., None]
    den_bg = w_bg_blk.copy()
    for _ in range(4):
        num_bg = _binom3x3(num_bg)
        den_bg = _binom3x3(den_bg)
    V_bg_blk = V_base + np.where((den_bg > 1e-6)[..., None], num_bg / np.maximum(den_bg, 1e-6)[..., None], 0.0)
    V_bg_blk = np.where((np.hypot(V_bg_blk[..., 0], V_bg_blk[..., 1]) < 0.0625)[..., None], 0.0, V_bg_blk)
    return V_bg_blk.astype(np.float32)

def _extract_subblock_fg_field(
    ha, ghx_a, ghy_a, gh_a, hb, ghx_b, ghy_b,
    sign_to_other, V_self, val_self, V_opp_fwd, val_opp, F_other_raw,
    lam1_self, eff_range, sigma_loc_blk, u1_prev_blk=None
):
    """
    Pass 1c: Decouples Ambient Background L0 (16x16 blocks) and Foreground Object L1 on an
    8x8 sub-block grid (4x4 half-res tiles) with 3-block JFA halo + 2D-gated damped Lucas-Kanade.
    """
    hh, hw = ha.shape
    bh, bw = hh // 8, hw // 8
    sh, sw = hh // 4, hw // 4
    by_g, bx_g = np.mgrid[0:bh, 0:bw]

    grad_w = np.minimum(1.0, np.sqrt(np.maximum(lam1_self, 0.0)) / np.maximum(0.04 * eff_range, 1.0))
    fb_agree = (np.hypot(V_self[..., 0] - V_opp_fwd[..., 0], V_self[..., 1] - V_opp_fwd[..., 1]) <= 2.5).astype(np.float32)
    w_amb = val_self.astype(np.float32) * (0.25 * fb_agree + grad_w)

    V_bg_blk = _fit_ambient_field(V_self, val_self, V_opp_fwd, val_opp, grad_w, w_amb)
    fg_split_thresh = np.maximum(4.2, 0.16 * np.hypot(V_bg_blk[..., 0], V_bg_blk[..., 1]))

    sigma_h = np.repeat(np.repeat(sigma_loc_blk, 8, axis=0), 8, axis=1)
    gh_strong = np.maximum(0.0, gh_a - 0.30 * sigma_h)
    gh_blk = gh_strong.reshape(bh, 8, bw, 8).sum((1, 3))
    has_edge_blk = gh_blk > (3.2 * sigma_loc_blk)

    non_still_zero_self = val_self & (has_edge_blk | (np.hypot(V_self[..., 0], V_self[..., 1]) >= 0.5))
    non_still_zero_opp = val_opp & ((np.hypot(V_opp_fwd[..., 0], V_opp_fwd[..., 1]) >= 0.5) | (np.hypot(V_bg_blk[..., 0], V_bg_blk[..., 1]) < 0.5))

    fg_cands = []
    u0 = V_opp_fwd
    p1x = np.clip(np.round(bx_g + sign_to_other * u0[..., 0] / 16.0).astype(int), 0, bw - 1)
    p1y = np.clip(np.round(by_g + sign_to_other * u0[..., 1] / 16.0).astype(int), 0, bh - 1)
    u1 = V_opp_fwd[p1y, p1x]
    p2x = np.clip(np.round(bx_g + sign_to_other * u1[..., 0] / 16.0).astype(int), 0, bw - 1)
    p2y = np.clip(np.round(by_g + sign_to_other * u1[..., 1] / 16.0).astype(int), 0, bh - 1)

    offsets = [(0, 0), (-1, 0), (1, 0), (0, -1), (0, 1), (-2, 0), (2, 0), (0, -2), (0, 2)]
    for base_x, base_y in [(p2x, p2y), (bx_g, by_g)]:
        for dy, dx in offsets:
            px = np.clip(base_x + dx, 0, bw - 1)
            py = np.clip(base_y + dy, 0, bh - 1)
            uo = V_opp_fwd[py, px]
            oko = non_still_zero_opp[py, px]
            land_x = px - sign_to_other * uo[..., 0] / 16.0
            land_y = py - sign_to_other * uo[..., 1] / 16.0
            ldist = np.hypot(land_x - bx_g, land_y - by_g)
            hit = oko & (np.abs(land_x - bx_g) <= 1.38) & (np.abs(land_y - by_g) <= 1.38)
            is_fg = hit & (np.hypot(uo[..., 0] - V_bg_blk[..., 0], uo[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh)
            if is_fg.any():
                fg_cands.append((uo, is_fg, (1.2 * ldist).astype(np.float32)))

    direct_fg_self = non_still_zero_self & (
        np.hypot(V_self[..., 0] - V_bg_blk[..., 0], V_self[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh
    )
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            c = fetch(V_self, bx_g + dx, by_g + dy)
            ok = fetch(non_still_zero_self, bx_g + dx, by_g + dy)
            is_fg = ok & (np.hypot(c[..., 0] - V_bg_blk[..., 0], c[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh)
            if is_fg.any():
                d_pen = np.where(direct_fg_self, 0.35 * float(np.hypot(dx, dy)), 0.05 * float(np.hypot(dx, dy))).astype(np.float32)
                fg_cands.append((c, is_fg, d_pen))

    if direct_fg_self.any():
        sv_jfa, sw_jfa, sd2_jfa = _jfa_nearest_distinct_4(V_self, direct_fg_self, grad_w + 0.1)
        for k in range(3):
            # Only offer JFA halo candidates beyond immediate 1-block neighborhood where direct_fg_self is absent
            in_halo = (~direct_fg_self) & (sw_jfa[..., k] > 0.0) & (sd2_jfa[..., k] <= 10.0)
            vc_k = sv_jfa[..., k, :]
            is_fg = in_halo & (np.hypot(vc_k[..., 0] - V_bg_blk[..., 0], vc_k[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh)
            if is_fg.any():
                d_pen = (3.0 * np.sqrt(np.maximum(sd2_jfa[..., k], 0.0))).astype(np.float32)
                fg_cands.append((vc_k, is_fg, d_pen))

    if u1_prev_blk is not None:
        is_fg_p = np.hypot(u1_prev_blk[..., 0] - V_bg_blk[..., 0], u1_prev_blk[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh
        if is_fg_p.any():
            fg_cands.append((u1_prev_blk, is_fg_p, np.full((bh, bw), 2.0, dtype=np.float32)))

    V_bg_sub = np.repeat(np.repeat(V_bg_blk, 2, axis=0), 2, axis=1)
    if not fg_cands:
        return V_bg_blk, V_bg_sub, np.zeros((sh, sw), dtype=bool)

    hy, hx = np.mgrid[0:hh, 0:hw] + 0.5
    ha_lo, ha_hi = _bt_bounds_half(ha)
    sigma_sub = np.repeat(np.repeat(sigma_loc_blk, 2, axis=0), 2, axis=1)
    gh_sub_raw = gh_strong.reshape(sh, 4, sw, 4).sum((1, 3))
    has_edge_sub = gh_sub_raw > (0.95 * sigma_sub)
    gh_sub_w = np.where(np.repeat(np.repeat(has_edge_sub, 4, axis=0), 4, axis=1), gh_strong + 0.15 * sigma_h, 1.0).astype(np.float32)
    gh_sub_den = np.maximum(gh_sub_w.reshape(sh, 4, sw, 4).sum((1, 3)), 1e-4)

    best_sub_score = np.full((sh, sw), 1e9, dtype=np.float32)
    best_sub_err = np.full((sh, sw), 1e9, dtype=np.float32)
    best_sub_v = V_bg_sub.copy()
    any_fg_sub = np.zeros((sh, sw), dtype=bool)

    for vc_blk, mask_blk, dpen_blk in fg_cands:
        fb_err_blk, _ = _best_fb_2x2(sign_to_other * vc_blk, F_other_raw)
        fb_sub = np.repeat(np.repeat(fb_err_blk, 2, axis=0), 2, axis=1)
        dpen_sub = np.repeat(np.repeat(dpen_blk, 2, axis=0), 2, axis=1)
        mask_sub = np.repeat(np.repeat(mask_blk, 2, axis=0), 2, axis=1)

        vx_h = np.repeat(np.repeat(vc_blk[..., 0] * 0.5, 8, axis=0), 8, axis=1)
        vy_h = np.repeat(np.repeat(vc_blk[..., 1] * 0.5, 8, axis=0), 8, axis=1)
        qx = np.clip(hx + sign_to_other * vx_h, 0.5, hw - 0.5)
        qy = np.clip(hy + sign_to_other * vy_h, 0.5, hh - 0.5)

        dbt, _ = lin_bt(ha, ha_lo, ha_hi, hb, qx, qy)
        e_sub = np.where(has_edge_sub, (gh_sub_w * dbt).reshape(sh, 4, sw, 4).sum((1, 3)) / gh_sub_den, 0.0)
        score_c = e_sub + 1.15 * np.minimum(fb_sub, 12.0) + dpen_sub
        upd = mask_sub & (score_c < best_sub_score)
        best_sub_score = np.where(upd, score_c, best_sub_score)
        best_sub_err = np.where(upd, e_sub, best_sub_err)
        vc_sub = np.repeat(np.repeat(vc_blk, 2, axis=0), 2, axis=1)
        best_sub_v = np.where(upd[..., None], vc_sub, best_sub_v)
        any_fg_sub |= mask_sub

    if not any_fg_sub.any():
        return V_bg_blk, V_bg_sub, np.zeros((sh, sw), dtype=bool)

    vx0_h = np.repeat(np.repeat(V_bg_blk[..., 0] * 0.5, 8, axis=0), 8, axis=1)
    vy0_h = np.repeat(np.repeat(V_bg_blk[..., 1] * 0.5, 8, axis=0), 8, axis=1)
    qx0 = np.clip(hx + sign_to_other * vx0_h, 0.5, hw - 0.5)
    qy0 = np.clip(hy + sign_to_other * vy0_h, 0.5, hh - 0.5)
    dbt0, _ = lin_bt(ha, ha_lo, ha_hi, hb, qx0, qy0)
    e0_sub = np.where(has_edge_sub, (gh_sub_w * dbt0).reshape(sh, 4, sw, 4).sum((1, 3)) / gh_sub_den, 0.0)

    # 2D-Structure-Gated Damped Lucas-Kanade Sub-Block Refinement:
    # Only activates when initial Birchfield-Tomasi error > 0.90 * sigma_sub (genuine >1 px vector error or fold deformation),
    # preventing half-res phase jitter on already-accurate sharp letters and grain!
    sxx_a = (ghx_a * ghx_a).reshape(sh, 4, sw, 4).mean((1, 3))
    syy_a = (ghy_a * ghy_a).reshape(sh, 4, sw, 4).mean((1, 3))
    sxy_a = (ghx_a * ghy_a).reshape(sh, 4, sw, 4).mean((1, 3))
    tr_s = sxx_a + syy_a
    det_s = np.sqrt(np.maximum(0.0, (sxx_a - syy_a) ** 2 + 4.0 * sxy_a ** 2))
    lam1_s = 0.5 * (tr_s + det_s)
    lam2_s = 0.5 * np.maximum(0.0, tr_s - det_s)
    need_lk = any_fg_sub & has_edge_sub & (lam2_s >= 0.10 * lam1_s) & (best_sub_err > 0.90 * sigma_sub)

    if need_lk.any():
        vx_cur_h = np.repeat(np.repeat(best_sub_v[..., 0] * 0.5, 4, axis=0), 4, axis=1)
        vy_cur_h = np.repeat(np.repeat(best_sub_v[..., 1] * 0.5, 4, axis=0), 4, axis=1)
        q1x = np.clip(hx + sign_to_other * vx_cur_h, 0.5, hw - 0.5)
        q1y = np.clip(hy + sign_to_other * vy_cur_h, 0.5, hh - 0.5)
        in_lk = (hx + sign_to_other * vx_cur_h >= 1.0) & (hx + sign_to_other * vx_cur_h <= hw - 1.0) & \
                (hy + sign_to_other * vy_cur_h >= 1.0) & (hy + sign_to_other * vy_cur_h <= hh - 1.0)
        It = (lin(hb, q1x, q1y) - ha) * in_lk.astype(np.float32)
        Ix_m = 0.5 * (ghx_a + lin(ghx_b, q1x, q1y)) * sign_to_other
        Iy_m = 0.5 * (ghy_a + lin(ghy_b, q1x, q1y)) * sign_to_other

        s_xx = (Ix_m * Ix_m).reshape(sh, 4, sw, 4).sum((1, 3))
        s_yy = (Iy_m * Iy_m).reshape(sh, 4, sw, 4).sum((1, 3))
        s_xy = (Ix_m * Iy_m).reshape(sh, 4, sw, 4).sum((1, 3))
        s_xt = (Ix_m * It).reshape(sh, 4, sw, 4).sum((1, 3))
        s_yt = (Iy_m * It).reshape(sh, 4, sw, 4).sum((1, 3))

        damp = 2.5 * (sigma_sub ** 2) + 16.0
        a11, a22 = s_xx + damp, s_yy + damp
        det_lk = np.maximum(a11 * a22 - s_xy * s_xy, 1e-4)
        du_h = -(a22 * s_xt - s_xy * s_yt) / det_lk
        dv_h = -(-s_xy * s_xt + a11 * s_yt) / det_lk
        step_mag = np.hypot(du_h, dv_h)
        scale_lk = np.where(step_mag > 2.25, 2.25 / np.maximum(step_mag, 1e-5), 1.0)
        cand_lk_v = best_sub_v + 2.0 * np.stack([du_h * scale_lk, dv_h * scale_lk], axis=-1)

        vxl_h = np.repeat(np.repeat(cand_lk_v[..., 0] * 0.5, 4, axis=0), 4, axis=1)
        vyl_h = np.repeat(np.repeat(cand_lk_v[..., 1] * 0.5, 4, axis=0), 4, axis=1)
        qlx = np.clip(hx + sign_to_other * vxl_h, 0.5, hw - 0.5)
        qly = np.clip(hy + sign_to_other * vyl_h, 0.5, hh - 0.5)
        dbtl, _ = lin_bt(ha, ha_lo, ha_hi, hb, qlx, qly)
        el_sub = (gh_sub_w * dbtl).reshape(sh, 4, sw, 4).sum((1, 3)) / gh_sub_den
        fg_split_sub = np.repeat(np.repeat(fg_split_thresh, 2, axis=0), 2, axis=1)
        still_fg_lk = np.hypot(cand_lk_v[..., 0] - V_bg_sub[..., 0], cand_lk_v[..., 1] - V_bg_sub[..., 1]) > 0.85 * fg_split_sub
        take_lk = need_lk & still_fg_lk & (el_sub < 0.72 * best_sub_err)
        best_sub_v = np.where(take_lk[..., None], cand_lk_v, best_sub_v)
        best_sub_err = np.where(take_lk, el_sub, best_sub_err)

    sy_g, sx_g = np.mgrid[0:sh, 0:sw]
    fb_best_sub, _ = _best_fb_2x2(
        sign_to_other * best_sub_v.reshape(bh, 2, bw, 2, 2).mean((1, 3)), F_other_raw
    )
    fb_w = np.exp(-np.repeat(np.repeat(fb_best_sub, 2, axis=0), 2, axis=1) / 3.5)
    grad_w_sub = np.minimum(1.0, gh_sub_raw / np.maximum(3.5 * sigma_sub, 4.0))
    fit_gate = 1.0 - _smoothstep(1.8 * sigma_sub, 3.2 * sigma_sub, best_sub_err)
    w_fg_sub = np.where(
        any_fg_sub,
        np.where(
            has_edge_sub,
            fit_gate * (grad_w_sub + 0.12) * np.exp(-best_sub_err / np.maximum(0.75 * sigma_sub, 1.5)) * (0.30 + 0.70 * fb_w),
            1e-3 * fb_w + 1e-4,
        ),
        0.0,
    ).astype(np.float32)

    if float((w_fg_sub * has_edge_sub).max()) < 1e-3:
        return V_bg_blk, V_bg_sub, np.zeros((sh, sw), dtype=bool)

    self_locked = any_fg_sub & has_edge_sub & (best_sub_err < np.minimum(0.85 * e0_sub, 1.15 * sigma_sub))

    cur_v = best_sub_v.copy()
    cur_w = w_fg_sub.copy()
    for _ in range(4):
        best_nw = cur_w.copy()
        anchor_v = cur_v.copy()
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                nw = fetch(cur_w, sx_g + dx, sy_g + dy)
                nv = fetch(cur_v, sx_g + dx, sy_g + dy)
                take_a = (~self_locked) & (nw > best_nw * 1.55)
                best_nw = np.where(take_a, nw, best_nw)
                anchor_v = np.where(take_a[..., None], nv, anchor_v)

        n_acc = np.zeros_like(cur_v)
        d_acc = np.zeros_like(cur_w)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                ks = 0.25 if (dx == 0 and dy == 0) else (0.125 if (dx == 0 or dy == 0) else 0.0625)
                nw = fetch(cur_w, sx_g + dx, sy_g + dy)
                nv = fetch(cur_v, sx_g + dx, sy_g + dy)
                dv_bg = np.hypot(anchor_v[..., 0] - V_bg_sub[..., 0], anchor_v[..., 1] - V_bg_sub[..., 1])
                ctol = np.maximum(2.0, np.minimum(4.6, 0.55 * dv_bg))
                compat = (np.hypot(nv[..., 0] - anchor_v[..., 0], nv[..., 1] - anchor_v[..., 1]) <= ctol).astype(np.float32)
                w_use = ks * nw * compat
                n_acc += w_use[..., None] * nv
                d_acc += w_use
        cur_v = np.where((d_acc > 1e-8)[..., None], n_acc / np.maximum(d_acc, 1e-8)[..., None], anchor_v)
        cur_w = np.where(self_locked, np.maximum(d_acc, w_fg_sub), d_acc)

    has_fg_sub = cur_w > 1e-5
    V_fg_sub = np.where(has_fg_sub[..., None], cur_v, V_bg_sub)
    return V_bg_blk, V_fg_sub.astype(np.float32), has_fg_sub

def _sample_fg_subgrid_gated(V_fg_sub, has_fg_sub, X_h, Y_h):
    """Velocity-gated bilinear interpolation from 8x8 sub-block grid (4x4 half-res tiles) to half-res pixels."""
    sh, sw = V_fg_sub.shape[:2]
    gx, gy = X_h / 4.0 - 0.5, Y_h / 4.0 - 0.5
    x0, y0 = np.floor(gx).astype(np.int32), np.floor(gy).astype(np.int32)
    ax, ay = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)

    xc = np.clip((X_h // 4).astype(np.int32), 0, sw - 1)
    yc = np.clip((Y_h // 4).astype(np.int32), 0, sh - 1)
    v_ref = V_fg_sub[yc, xc]

    num = np.zeros((X_h.shape[0], X_h.shape[1], 2), dtype=np.float32)
    den = np.zeros(X_h.shape, dtype=np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            ws = (ax if dx else 1.0 - ax) * (ay if dy else 1.0 - ay)
            hv = fetch(has_fg_sub, x0 + dx, y0 + dy)
            vv = fetch(V_fg_sub, x0 + dx, y0 + dy)
            compat = hv & (np.hypot(vv[..., 0] - v_ref[..., 0], vv[..., 1] - v_ref[..., 1]) <= 4.6)
            w = ws * compat.astype(np.float32)
            num += w[..., None] * vv
            den += w
    return np.where((den > 1e-6)[..., None], num / np.maximum(den, 1e-6)[..., None], v_ref)

def _edge_stopped_pyramid_half(val, weight, guide, sigma_h, levels=4, coh_guide_other=None, coh_mask=None):
    """
    Half-size 5-level edge-stopped pull-push pyramid (spans 2 * 2^5 = 64..128+ full-res px)
    with foreground-preserving coarse guide and 3x1 + 1x3 half-res joint-bilateral polish.
    """
    pyr_v = [val]
    pyr_w = [weight]
    pyr_g = [guide]
    pyr_s = [sigma_h]

    for _ in range(levels):
        v_cur, w_cur, g_cur, s_cur = pyr_v[-1], pyr_w[-1], pyr_g[-1], pyr_s[-1]
        h, w = g_cur.shape
        if h < 4 or w < 4:
            break
        ph, pw = h % 2, w % 2
        if ph or pw:
            v_cur = np.pad(v_cur, ((0, ph), (0, pw), (0, 0)), mode="edge")
            w_cur = np.pad(w_cur, ((0, ph), (0, pw)), mode="edge")
            g_cur = np.pad(g_cur, ((0, ph), (0, pw)), mode="edge")
            s_cur = np.pad(s_cur, ((0, ph), (0, pw)), mode="edge")
        h2, w2 = g_cur.shape[0] // 2, g_cur.shape[1] // 2
        g_blk = g_cur.reshape(h2, 2, w2, 2)
        w_blk = w_cur.reshape(h2, 2, w2, 2)
        v_blk = v_cur.reshape(h2, 2, w2, 2, -1)
        s_coarse = s_cur.reshape(h2, 2, w2, 2).mean((1, 3))

        fg_bias = w_blk + 3.0 * np.maximum(v_blk[..., 0], 0.0)
        fb_sum = fg_bias.sum((1, 3))
        g_coarse = np.where(fb_sum > 1e-6, (fg_bias * g_blk).sum((1, 3)) / np.maximum(fb_sum, 1e-6), g_blk.mean((1, 3)))
        inv_2s2_c = 1.0 / (2.0 * (s_coarse[:, None, :, None] ** 2))
        aff = np.exp(-((g_blk - g_coarse[:, None, :, None]) ** 2) * inv_2s2_c).astype(np.float32)
        wc = (aff * w_blk).sum((1, 3))
        vc = (aff[..., None] * v_blk).sum((1, 3))

        yc, xc = np.mgrid[0:h2, 0:w2]
        vc_s = np.zeros_like(vc)
        wc_s = np.zeros_like(wc)
        inv_2s2_lvl = 1.0 / (2.0 * (s_coarse ** 2))
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                ks = 0.25 if (dx == 0 and dy == 0) else (0.125 if (dx == 0 or dy == 0) else 0.0625)
                gn = fetch(g_coarse, xc + dx, yc + dy)
                wn = fetch(wc, xc + dx, yc + dy)
                vn = fetch(vc, xc + dx, yc + dy)
                wb = (ks * np.exp(-((gn - g_coarse) ** 2) * inv_2s2_lvl)).astype(np.float32)
                wc_s += wb * wn
                vc_s += wb[..., None] * vn
        pyr_v.append(vc_s)
        pyr_w.append(wc_s)
        pyr_g.append(g_coarse)
        pyr_s.append(s_coarse)

    for lvl in range(len(pyr_g) - 2, -1, -1):
        vf, wf, gf, sf = pyr_v[lvl], pyr_w[lvl], pyr_g[lvl], pyr_s[lvl]
        vc, wc, gc = pyr_v[lvl + 1], pyr_w[lvl + 1], pyr_g[lvl + 1]
        hf, wf_sz = gf.shape
        yf, xf = np.mgrid[0:hf, 0:wf_sz]
        gx = (xf + 0.5) * 0.5 - 0.5
        gy = (yf + 0.5) * 0.5 - 0.5
        x0, y0 = np.floor(gx).astype(np.int32), np.floor(gy).astype(np.int32)
        ax, ay = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)
        inv_2s2_f = 1.0 / (2.0 * (sf ** 2))

        v_up = np.zeros_like(vf)
        w_up = np.zeros_like(wf)
        for dy in (0, 1):
            for dx in (0, 1):
                ws = (ax if dx else 1.0 - ax) * (ay if dy else 1.0 - ay)
                gp = fetch(gc, x0 + dx, y0 + dy)
                wp = fetch(wc, x0 + dx, y0 + dy)
                vp = fetch(vc, x0 + dx, y0 + dy)
                wb = (ws * np.exp(-((gp - gf) ** 2) * inv_2s2_f)).astype(np.float32)
                w_up += wb * wp
                v_up += wb[..., None] * vp

        scale_up = 0.25 / np.maximum(w_up, 0.25)
        pyr_v[lvl] = vf + v_up * scale_up[..., None]
        pyr_w[lvl] = wf + w_up * scale_up

    vf, wf, gf, sf = pyr_v[0], pyr_w[0], pyr_g[0], pyr_s[0]
    hf, wf_sz = gf.shape
    # Quarter-size fast path away from edges: flat 4x4 half-res tiles skip 3x1+1x3 fine polish!
    th4, tw4 = hf // 4, wf_sz // 4
    if th4 > 0 and tw4 > 0:
        g4 = gf[:th4 * 4, :tw4 * 4].reshape(th4, 4, tw4, 4)
        s4 = sf[:th4 * 4, :tw4 * 4].reshape(th4, 4, tw4, 4).mean((1, 3))
        edge_tile = (g4.max((1, 3)) - g4.min((1, 3))) > (0.35 * s4)
        need_polish = np.ones((hf, wf_sz), dtype=bool)
        need_polish[:th4 * 4, :tw4 * 4] = np.repeat(np.repeat(edge_tile, 4, axis=0), 4, axis=1)
    else:
        need_polish = np.ones((hf, wf_sz), dtype=bool)

    base_out = vf / np.maximum(wf, 1e-8)[..., None]
    if not need_polish.any():
        return base_out, wf

    yf, xf = np.mgrid[0:hf, 0:wf_sz]
    inv_2s2 = 1.0 / (2.0 * (sf ** 2))
    use_coh = (coh_guide_other is not None) and (coh_mask is not None)

    mid_v = np.zeros_like(vf)
    mid_w = np.zeros_like(wf)
    for dx, ks in ((-1, 0.6065), (0, 1.0), (1, 0.6065)):
        gn = fetch(gf, xf + dx, yf)
        wn = fetch(wf, xf + dx, yf)
        vn = fetch(vf, xf + dx, yf)
        d_g = np.abs(gn - gf)
        if use_coh and dx != 0:
            bn = fetch(coh_guide_other, xf + dx, yf)
            cm = coh_mask & fetch(coh_mask, xf + dx, yf)
            d_coh = np.abs((gn - gf) - (bn - coh_guide_other))
            d_g = np.where(cm, np.minimum(d_g, 0.25 * d_g + d_coh), d_g)
        wb = (ks * np.exp(-(d_g ** 2) * inv_2s2)).astype(np.float32)
        mid_w += wb * wn
        mid_v += wb[..., None] * vn

    out_v = np.zeros_like(vf)
    out_w = np.zeros_like(wf)
    for dy, ks in ((-1, 0.6065), (0, 1.0), (1, 0.6065)):
        gn = fetch(gf, xf, yf + dy)
        wn = fetch(mid_w, xf, yf + dy)
        vn = fetch(mid_v, xf, yf + dy)
        d_g = np.abs(gn - gf)
        if use_coh and dy != 0:
            bn = fetch(coh_guide_other, xf, yf + dy)
            cm = coh_mask & fetch(coh_mask, xf, yf + dy)
            d_coh = np.abs((gn - gf) - (bn - coh_guide_other))
            d_g = np.where(cm, np.minimum(d_g, 0.25 * d_g + d_coh), d_g)
        wb = (ks * np.exp(-(d_g ** 2) * inv_2s2)).astype(np.float32)
        out_w += wb * wn
        out_v += wb[..., None] * vn

    pol_out = out_v / np.maximum(out_w, 1e-8)[..., None]
    return np.where(need_polish[..., None], pol_out, base_out), np.where(need_polish, out_w, wf)

def _compute_one_way_half(
    ha, ha_hp, hb, hb_hp,
    sign_to_other, V0_h, V1_h, has_fg_h, sigma_h, H_orig, W_orig, pb_prior_h=None
):
    """
    Pass 2a (Half-Res): Birchfield-Tomasi (1998) sampling-insensitive Luma + High-Pass Texture
    cost diffused through the Edge-Stopped Pyramid.
    """
    hh, hw = ha.shape
    Yh, Xh = np.mgrid[0:hh, 0:hw] + 0.5
    h_lim, w_lim = H_orig * 0.5, W_orig * 0.5

    raw1x = Xh + sign_to_other * V1_h[..., 0] * 0.5
    raw1y = Yh + sign_to_other * V1_h[..., 1] * 0.5
    in_1 = (raw1x >= 0.0) & (raw1x <= w_lim) & (raw1y >= 0.0) & (raw1y <= h_lim)

    q0x = np.clip(Xh + sign_to_other * V0_h[..., 0] * 0.5, 0.5, w_lim - 0.5)
    q0y = np.clip(Yh + sign_to_other * V0_h[..., 1] * 0.5, 0.5, h_lim - 0.5)
    q1x = np.clip(raw1x, 0.5, w_lim - 0.5)
    q1y = np.clip(raw1y, 0.5, h_lim - 0.5)

    ha_lo, ha_hi = _bt_bounds_half(ha)
    hp_lo, hp_hi = _bt_bounds_half(ha_hp)

    e0_bt, _ = lin_bt(ha, ha_lo, ha_hi, hb, q0x, q0y)
    e1_bt, hb_1 = lin_bt(ha, ha_lo, ha_hi, hb, q1x, q1y)
    e0_tex, _ = lin_bt(ha_hp, hp_lo, hp_hi, hb_hp, q0x, q0y)
    e1_tex, _ = lin_bt(ha_hp, hp_lo, hp_hi, hb_hp, q1x, q1y)

    E0 = 0.70 * e0_bt + 0.30 * np.abs(ha - lin(hb, q0x, q0y)) + 0.50 * e0_tex
    E1 = 0.70 * e1_bt + 0.30 * np.abs(ha - hb_1) + 0.50 * e1_tex

    adv1 = np.maximum(0.0, E0 - E1)
    adv0 = np.maximum(0.0, E1 - E0)
    fit1 = np.exp(-E1 / np.maximum(1.85 * sigma_h, 4.0))
    fit0 = np.exp(-E0 / np.maximum(1.85 * sigma_h, 4.0))

    w1 = np.where(has_fg_h & in_1, (adv1 / (0.45 * sigma_h + adv1)) * fit1, 0.0).astype(np.float32)
    w0 = np.where(has_fg_h, np.where(in_1, (adv0 / (0.45 * sigma_h + adv0)) * fit0, 0.0), 1.0).astype(np.float32)

    if pb_prior_h is not None:
        w1 = np.where(has_fg_h & in_1, w1 + 0.10 * pb_prior_h * fit1, w1).astype(np.float32)

    P_out, _ = _edge_stopped_pyramid_half(w1[..., None], w1 + w0, ha, sigma_h, levels=4)
    return np.clip(P_out[..., 0], 0.0, 1.0), w1, w0, E0, E1, hb_1

def _guided_cleanup_half(Q, E0, E1, occ_other, sigma_h):
    """Photometric-guarded half-res hole closing & speck removal (preserves 2-half-px masts and arm-body openings)."""
    def _box_h(M, r):
        P = np.pad(M, r + 1, mode="edge").cumsum(0).cumsum(1)
        k = 2 * r + 1
        return ((P[k:, k:] - P[:-k, k:] - P[k:, :-k] + P[:-k, :-k])[:M.shape[0], :M.shape[1]] / (k * k)).astype(np.float32)

    bg_clearly_wins = (~occ_other) & (E0 < 0.65 * E1) & (E1 > 0.75 * sigma_h)
    fg_plausible = (E1 <= 2.2 * sigma_h) & (~bg_clearly_wins)

    m6 = _box_h((Q > 0.5).astype(np.float64), 6)
    m2 = _box_h((Q > 0.5).astype(np.float64), 2)
    Q = np.where((m6 > 0.70) & (Q <= 0.5) & fg_plausible, 0.90, np.where((m6 < 0.035) & (m2 < 0.10) & (Q > 0.5), 0.0, Q))
    m2b = _box_h((Q > 0.5).astype(np.float64), 2)
    Q = np.where((m2b > 0.74) & (Q <= 0.5) & fg_plausible, 0.90, Q)
    return Q.astype(np.float32)

def _jbu_prob_2x2_at_full(P_h, h_guide, full_val, qx, qy, sigma_loc_full, H_orig, W_orig):
    """
    4-tap Kopf et al. (2007) Joint Bilateral Upsampling directly at full-res (qx, qy).
    Interpolates strictly within the 2x2 enclosing half-res cell (zero 3-px rim dilation into same-tone background!)
    while snapping edges sharply to full-res intensity full_val.
    """
    hx_lim = max(1, (W_orig + 1) // 2)
    hy_lim = max(1, (H_orig + 1) // 2)
    gx = np.clip(qx * 0.5, 0.5, hx_lim - 0.5) - 0.5
    gy = np.clip(qy * 0.5, 0.5, hy_lim - 0.5) - 0.5
    x0 = np.floor(gx).astype(np.int32)
    y0 = np.floor(gy).astype(np.int32)
    ax = (gx - x0).astype(np.float32)
    ay = (gy - y0).astype(np.float32)
    inv_2s2 = 1.0 / (2.0 * (sigma_loc_full ** 2))

    num = np.zeros_like(full_val, dtype=np.float32)
    den = np.zeros_like(full_val, dtype=np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            cx = np.clip(x0 + dx, 0, hx_lim - 1)
            cy = np.clip(y0 + dy, 0, hy_lim - 1)
            ws = (ax if dx else 1.0 - ax) * (ay if dy else 1.0 - ay)
            gh_tap = h_guide[cy, cx]
            ph_tap = P_h[cy, cx]
            wb = ws * (np.exp(-((full_val - gh_tap) ** 2) * inv_2s2).astype(np.float32) + 1e-4)
            num += wb * ph_tap
            den += wb
    return num / np.maximum(den, 1e-8)

def solve_layers(A, B, fwd, bwd, state=None):
    """Solves decoupled half-res motion layers once per (A, B) pair."""
    if state is None:
        state = _DEFAULT_STATE

    A_luma = _to_luma(np.asarray(A, dtype=np.float32))
    B_luma = _to_luma(np.asarray(B, dtype=np.float32))
    Ap, Bp, fwd_p, bwd_p, H_orig, W_orig = _pad_frame_and_vectors(A_luma, B_luma, fwd, bwd)
    Hp, Wp = Ap.shape
    bh, bw = Hp // 16, Wp // 16
    hh, hw = Hp // 2, Wp // 2
    sh, sw = Hp // 8, Wp // 8

    pkey = (
        H_orig, W_orig,
        float(A_luma[0, 0]), float(A_luma[H_orig // 2, W_orig // 2]), float(A_luma[-1, -1]),
        float(B_luma[0, 0]), float(B_luma[H_orig // 2, W_orig // 2]), float(B_luma[-1, -1]),
        float(fwd_p[0, 0, 0]), float(fwd_p[bh // 2, bw // 2, 0]), float(fwd_p[bh // 2, bw // 2, 2]),
        float(bwd_p[0, 0, 0]), float(bwd_p[bh // 2, bw // 2, 0]), float(bwd_p[bh // 2, bw // 2, 2]),
    )
    if state.pair_key == pkey and state.pair_cache is not None:
        ca, cb = state.pair_cache["A_ref"], state.pair_cache["B_ref"]
        cf, cbw = state.pair_cache["fwd_ref"], state.pair_cache["bwd_ref"]
        if (
            ca.shape == A_luma.shape
            and np.array_equal(ca[::16, ::16], A_luma[::16, ::16])
            and np.array_equal(cb[::16, ::16], B_luma[::16, ::16])
            and np.array_equal(cf, fwd_p)
            and np.array_equal(cbw, bwd_p)
        ):
            return state.pair_cache

    ha_raw, ghx_a, ghy_a, gh_a, lam1_a, lam2_a, e1xa, e1ya, e2xa, e2ya, sigma_blk_a, gfloor_a, erange_a, grange_a = _half_and_structure(Ap)
    hb_raw, ghx_b, ghy_b, gh_b, lam1_b, lam2_b, e1xb, e1yb, e2xb, e2yb, sigma_blk_b, gfloor_b, erange_b, _ = _half_and_structure(Bp)
    # Robust exposure-flash estimator: Cauchy-weighted block difference ignores localized bright lamps entering frame
    ab_blk = ha_raw.reshape(bh, 8, bw, 8).mean((1, 3))
    bb_blk = hb_raw.reshape(bh, 8, bw, 8).mean((1, 3))
    d_blk = bb_blk - ab_blk
    w_dc = 1.0 / (1.0 + (d_blk / 130.0) ** 4)
    # Require majority of blocks to shift in the same direction (true global exposure flash/fade, not local motion)
    same_sign_frac = float(((np.abs(d_blk) > 12.0) & (d_blk * float((w_dc * d_blk).sum()) > 0)).mean())
    dc_est = float((w_dc * d_blk).sum() / (w_dc.sum() + 1e-5)) if same_sign_frac > 0.55 else 0.0
    dc_shift = float(np.clip(dc_est, -120.0, 120.0))
    ha = ha_raw
    hb = (hb_raw - dc_shift).astype(np.float32) if abs(dc_shift) > 12.0 else hb_raw

    # Exact sequential continuation test: A of pair t must match B of pair t-1 (F_t == F_t), NOT A of pair t-1!
    is_seq = (
        state.prev_hb is not None
        and state.prev_shape == (H_orig, W_orig)
        and state.prev_hb.shape == ha.shape
        and float(np.abs(ha_raw - state.prev_hb).max()) <= 1.5
        and (state.prev_ha is None or float(np.abs(ha - state.prev_ha).max()) > 1.5 or float(np.abs(hb - state.prev_hb).max()) > 1.5)
    )
    if not is_seq:
        state.g_amb_prev = 1.0
        state.sigma_blk_prev = None
        state.pb_blk_prev = None
        state.u1_blk_prev = None

    if is_seq and state.sigma_blk_prev is not None:
        sigma_blk_a = (0.70 * sigma_blk_a + 0.30 * state.sigma_blk_prev).astype(np.float32)

    fwd_c, val_a = _clean_single_block_field(fwd_p, bwd_p, lam1_a, lam2_a, e1xa, e1ya, e2xa, e2ya, gfloor_a)
    bwd_c, val_b = _clean_single_block_field(bwd_p, fwd_p, lam1_b, lam2_b, e1xb, e1yb, e2xb, e2yb, gfloor_b)
    uB_c = -bwd_c

    if (np.hypot(fwd_c[..., 0], fwd_c[..., 1]).max() < 0.0625) and (np.hypot(uB_c[..., 0], uB_c[..., 1]).max() < 0.0625):
        z_blk = np.zeros((bh, bw, 2), dtype=np.float32)
        z_sub = np.zeros((sh, sw, 2), dtype=np.float32)
        p0_h = np.zeros((hh, hw), dtype=np.float32)
        res = dict(
            A_ref=A_luma, B_ref=B_luma, fwd_ref=fwd_p, bwd_ref=bwd_p,
            H_orig=H_orig, W_orig=W_orig, Hp=Hp, Wp=Wp,
            ha=ha_raw, hb=hb_raw, V0_A_blk=z_blk, U0_B_blk=z_blk,
            V1_A_sub=z_sub, U1_B_sub=z_sub, has_fg_A_sub=np.zeros((sh, sw), bool), has_fg_B_sub=np.zeros((sh, sw), bool),
            PA_h=p0_h, PB_h=p0_h, PA_guard_h=p0_h, PB_guard_h=p0_h, sigma_blk_a=sigma_blk_a,
            g_amb=1.0, hold_reason="no motion vectors present in fwd/bwd",
        )
        state.prev_ha = ha_raw
        state.prev_hb = hb_raw
        state.prev_shape = (H_orig, W_orig)
        state.sigma_blk_prev = sigma_blk_a
        state.pb_blk_prev = np.zeros((bh, bw), dtype=np.float32)
        state.u1_blk_prev = z_blk
        state.pair_key = pkey
        state.pair_cache = res
        return res

    V0_A_blk, V1_A_sub, has_fg_A_sub = _extract_subblock_fg_field(
        ha, ghx_a, ghy_a, gh_a, hb, ghx_b, ghy_b,
        +1.0, fwd_c, val_a, uB_c, val_b, bwd_p, lam1_a, erange_a, sigma_blk_a,
        u1_prev_blk=state.u1_blk_prev if is_seq else None,
    )
    U0_B_blk, U1_B_sub, has_fg_B_sub = _extract_subblock_fg_field(
        hb, ghx_b, ghy_b, gh_b, ha, ghx_a, ghy_a,
        -1.0, uB_c, val_b, fwd_c, val_a, fwd_p, lam1_b, erange_b, sigma_blk_b,
    )

    Yh, Xh = np.mgrid[0:hh, 0:hw] + 0.5
    V0_h = lin(V0_A_blk, Xh / 8.0, Yh / 8.0)
    U0_h = lin(U0_B_blk, Xh / 8.0, Yh / 8.0)
    V0_h = np.where((np.hypot(V0_h[..., 0], V0_h[..., 1]) < 0.0625)[..., None], 0.0, V0_h)
    U0_h = np.where((np.hypot(U0_h[..., 0], U0_h[..., 1]) < 0.0625)[..., None], 0.0, U0_h)

    sigma_h_a = lin(sigma_blk_a, Xh / 8.0, Yh / 8.0)
    sigma_h_b = lin(sigma_blk_b, Xh / 8.0, Yh / 8.0)

    h_lim, w_lim = max(1, int(H_orig // 2)), max(1, int(W_orig // 2))
    amb_mag = float(np.hypot(V0_h[:h_lim, :w_lim, 0], V0_h[:h_lim, :w_lim, 1]).mean())
    w_move = float(_smoothstep(0.15, 1.25, amb_mag))
    qax = np.clip(Xh + V0_h[..., 0] * 0.5, 0.5, max(0.5, W_orig * 0.5 - 0.5))
    qay = np.clip(Yh + V0_h[..., 1] * 0.5, 0.5, max(0.5, H_orig * 0.5 - 0.5))
    ha_lo_0, ha_hi_0 = _bt_bounds_half(ha)
    e_amb, _ = lin_bt(ha, ha_lo_0, ha_hi_0, hb, qax, qay)
    e_amb = e_amb[:h_lim, :w_lim]
    bt_amb = (1.65 * sigma_h_a + 1.5 * gh_a)[:h_lim, :w_lim]
    soft_inl = 1.0 - _smoothstep(0.85, 1.45, e_amb / np.maximum(bt_amb, 1.0))
    gw_amb = gh_a[:h_lim, :w_lim] + 0.5
    amb_ok = float((soft_inl * gw_amb).sum() / (gw_amb.sum() + 1e-5))
    g_raw = 1.0 - w_move * (1.0 - float(_smoothstep(0.12, 0.36, amb_ok)))

    mean_luma_jump = float(np.abs(ha_raw[:h_lim, :w_lim].mean() - hb_raw[:h_lim, :w_lim].mean()))
    is_hard_cut = (amb_ok < 0.08) and (mean_luma_jump > 0.35 * grange_a)
    if is_seq and not is_hard_cut:
        g_amb = float(np.clip(0.65 * g_raw + 0.35 * state.g_amb_prev, state.g_amb_prev - 0.22, state.g_amb_prev + 0.25))
    else:
        g_amb = float(g_raw)

    hold_reason = "all layers moved" if g_amb > 0.98 else f"smooth ambient damping (g={g_amb:.2f}, amb_ok={amb_ok:.2f})"
    if (not has_fg_A_sub.any()) and (not has_fg_B_sub.any()):
        p0_h = np.zeros((hh, hw), dtype=np.float32)
        res = dict(
            A_ref=A_luma, B_ref=B_luma, fwd_ref=fwd_p, bwd_ref=bwd_p,
            H_orig=H_orig, W_orig=W_orig, Hp=Hp, Wp=Wp,
            ha=ha_raw, hb=hb_raw, V0_A_blk=V0_A_blk, U0_B_blk=U0_B_blk,
            V1_A_sub=V1_A_sub, U1_B_sub=U1_B_sub, has_fg_A_sub=has_fg_A_sub, has_fg_B_sub=has_fg_B_sub,
            PA_h=p0_h, PB_h=p0_h, PA_guard_h=p0_h, PB_guard_h=p0_h, sigma_blk_a=sigma_blk_a,
            g_amb=g_amb, hold_reason=hold_reason,
        )
        state.g_amb_prev = g_amb
        state.prev_ha = ha_raw
        state.prev_hb = hb_raw
        state.prev_shape = (H_orig, W_orig)
        state.sigma_blk_prev = sigma_blk_a
        state.pb_blk_prev = np.zeros((bh, bw), dtype=np.float32)
        state.u1_blk_prev = U0_B_blk
        state.pair_key = pkey
        state.pair_cache = res
        return res

    sx_idx = np.clip((Xh // 4).astype(np.int32), 0, sw - 1)
    sy_idx = np.clip((Yh // 4).astype(np.int32), 0, sh - 1)
    V1_h = _sample_fg_subgrid_gated(V1_A_sub, has_fg_A_sub, Xh, Yh)
    U1_h = _sample_fg_subgrid_gated(U1_B_sub, has_fg_B_sub, Xh, Yh)
    has_fg_A_h = has_fg_A_sub[sy_idx, sx_idx]
    has_fg_B_h = has_fg_B_sub[sy_idx, sx_idx]

    pb_prior_h = lin(state.pb_blk_prev, Xh / 8.0, Yh / 8.0) if (is_seq and state.pb_blk_prev is not None) else None

    # Active foreground-halo ROI gating: blocks without two motions (outside 32-px padded active ROI) are skipped!
    act_any_h = has_fg_A_h | has_fg_B_h
    ay_idx, ax_idx = np.where(act_any_h)
    pad_h = 24
    ry0 = max(0, (int(ay_idx.min()) // 8) * 8 - pad_h)
    ry1 = min(hh, ((int(ay_idx.max()) // 8) + 1) * 8 + pad_h)
    rx0 = max(0, (int(ax_idx.min()) // 8) * 8 - pad_h)
    rx1 = min(hw, ((int(ax_idx.max()) // 8) + 1) * 8 + pad_h)
    use_roi = ((ry1 - ry0) * (rx1 - rx0)) < (0.82 * hh * hw)

    ha_hp = ha - _binom3x3(_binom3x3(ha))
    hb_hp = hb - _binom3x3(_binom3x3(hb))

    PA1_h, w1A, w0A, E0A, E1A, hb_1A = _compute_one_way_half(
        ha, ha_hp, hb, hb_hp, +1.0, V0_h, V1_h, has_fg_A_h, sigma_h_a, H_orig, W_orig, pb_prior_h=pb_prior_h
    )
    PB1_h, w1B, w0B, E0B, E1B, ha_1B = _compute_one_way_half(
        hb, hb_hp, ha, ha_hp, -1.0, U0_h, U1_h, has_fg_B_h, sigma_h_b, H_orig, W_orig
    )

    w_lim_f, h_lim_f = W_orig * 0.5, H_orig * 0.5
    qAx = np.clip(Xh + V1_h[..., 0] * 0.5, 0.5, w_lim_f - 0.5)
    qAy = np.clip(Yh + V1_h[..., 1] * 0.5, 0.5, h_lim_f - 0.5)
    in_A_dst = (Xh + V1_h[..., 0] * 0.5 >= 0.0) & (Xh + V1_h[..., 0] * 0.5 <= w_lim_f) & \
               (Yh + V1_h[..., 1] * 0.5 >= 0.0) & (Yh + V1_h[..., 1] * 0.5 <= h_lim_f)
    pb_at_a = lin(PB1_h, qAx, qAy)
    u1_at_a = lin(U1_h, qAx, qAy)
    dv_rel_A = np.hypot(V1_h[..., 0] - V0_h[..., 0], V1_h[..., 1] - V0_h[..., 1])
    bij_tol_A = np.maximum(4.5, 0.22 * dv_rel_A)
    fg_bij_A = (~in_A_dst) | ((pb_at_a > 0.32) & (np.hypot(u1_at_a[..., 0] - V1_h[..., 0], u1_at_a[..., 1] - V1_h[..., 1]) <= bij_tol_A))

    q0Ax = np.clip(Xh + V0_h[..., 0] * 0.5, 0.5, w_lim_f - 0.5)
    q0Ay = np.clip(Yh + V0_h[..., 1] * 0.5, 0.5, h_lim_f - 0.5)
    in_0A = (Xh + V0_h[..., 0] * 0.5 >= 0.0) & (Xh + V0_h[..., 0] * 0.5 <= w_lim_f) & \
            (Yh + V0_h[..., 1] * 0.5 >= 0.0) & (Yh + V0_h[..., 1] * 0.5 <= h_lim_f)
    occ_in_B = in_0A & (lin(PB1_h, q0Ax, q0Ay) > 0.45) & (lin(E1B, q0Ax, q0Ay) < lin(E0B, q0Ax, q0Ay))
    false_occ_halo_A = occ_in_B & (E1A > 1.10 * sigma_h_a)

    self_occ_limb_A = (pb_at_a > 0.55) & (np.hypot(u1_at_a[..., 0] - V1_h[..., 0], u1_at_a[..., 1] - V1_h[..., 1]) > bij_tol_A) & (~occ_in_B) & (E0A > 1.25 * sigma_h_a)
    w1_occ_A = (E0A / (sigma_h_a + E0A)) * 0.75
    w1A_2 = np.where(fg_bij_A & (~false_occ_halo_A), w1A, np.where(self_occ_limb_A & has_fg_A_h, np.maximum(w1A, w1_occ_A), 0.0)).astype(np.float32)
    ghost_A = ((PA1_h > 0.42) & (~fg_bij_A) & (~self_occ_limb_A) & (pb_at_a < 0.15)) | (occ_in_B & (E1A > 1.40 * sigma_h_a))
    w0A_2 = np.where(ghost_A, np.maximum(w0A, 0.55), w0A).astype(np.float32)
    coh_A = fg_bij_A & (~false_occ_halo_A) & (E1A <= 1.25 * sigma_h_a) & (PA1_h > 0.15) & (w0A_2 < 0.25)
    PA_raw, _ = _edge_stopped_pyramid_half(
        w1A_2[..., None], w1A_2 + w0A_2, ha, sigma_h_a, levels=4, coh_guide_other=hb_1A, coh_mask=coh_A
    )
    PA_h = _guided_cleanup_half(np.clip(PA_raw[..., 0], 0.0, 1.0), E0A, E1A, occ_in_B, sigma_h_a)

    qBx = np.clip(Xh - U1_h[..., 0] * 0.5, 0.5, w_lim_f - 0.5)
    qBy = np.clip(Yh - U1_h[..., 1] * 0.5, 0.5, h_lim_f - 0.5)
    in_B_dst = (Xh - U1_h[..., 0] * 0.5 >= 0.0) & (Xh - U1_h[..., 0] * 0.5 <= w_lim_f) & \
               (Yh - U1_h[..., 1] * 0.5 >= 0.0) & (Yh - U1_h[..., 1] * 0.5 <= h_lim_f)
    pa_at_b = lin(PA1_h, qBx, qBy)
    v1_at_b = lin(V1_h, qBx, qBy)
    dv_rel_B = np.hypot(U1_h[..., 0] - U0_h[..., 0], U1_h[..., 1] - U0_h[..., 1])
    bij_tol_B = np.maximum(4.5, 0.22 * dv_rel_B)
    fg_bij_B = (~in_B_dst) | ((pa_at_b > 0.32) & (np.hypot(v1_at_b[..., 0] - U1_h[..., 0], v1_at_b[..., 1] - U1_h[..., 1]) <= bij_tol_B))

    q0Bx = np.clip(Xh - U0_h[..., 0] * 0.5, 0.5, w_lim_f - 0.5)
    q0By = np.clip(Yh - U0_h[..., 1] * 0.5, 0.5, h_lim_f - 0.5)
    in_0B = (Xh - U0_h[..., 0] * 0.5 >= 0.0) & (Xh - U0_h[..., 0] * 0.5 <= w_lim_f) & \
            (Yh - U0_h[..., 1] * 0.5 >= 0.0) & (Yh - U0_h[..., 1] * 0.5 <= h_lim_f)
    occ_in_A = in_0B & (lin(PA1_h, q0Bx, q0By) > 0.45) & (lin(E1A, q0Bx, q0By) < lin(E0A, q0Bx, q0By))
    false_occ_halo_B = occ_in_A & (E1B > 1.10 * sigma_h_b)

    self_occ_limb_B = (pa_at_b > 0.55) & (np.hypot(v1_at_b[..., 0] - U1_h[..., 0], v1_at_b[..., 1] - U1_h[..., 1]) > bij_tol_B) & (~occ_in_A) & (E0B > 1.25 * sigma_h_b)
    w1_occ_B = (E0B / (sigma_h_b + E0B)) * 0.75
    w1B_2 = np.where(fg_bij_B & (~false_occ_halo_B), w1B, np.where(self_occ_limb_B & has_fg_B_h, np.maximum(w1B, w1_occ_B), 0.0)).astype(np.float32)
    ghost_B = ((PB1_h > 0.42) & (~fg_bij_B) & (~self_occ_limb_B) & (pa_at_b < 0.15)) | (occ_in_A & (E1B > 1.40 * sigma_h_b))
    w0B_2 = np.where(ghost_B, np.maximum(w0B, 0.55), w0B).astype(np.float32)
    coh_B = fg_bij_B & (~false_occ_halo_B) & (E1B <= 1.25 * sigma_h_b) & (PB1_h > 0.15) & (w0B_2 < 0.25)
    PB_raw, _ = _edge_stopped_pyramid_half(
        w1B_2[..., None], w1B_2 + w0B_2, hb, sigma_h_b, levels=4, coh_guide_other=ha_1B, coh_mask=coh_B
    )
    PB_h = _guided_cleanup_half(np.clip(PB_raw[..., 0], 0.0, 1.0), E0B, E1B, occ_in_A, sigma_h_b)

    act8 = act_any_h.reshape(hh // 8, 8, hw // 8, 8).any((1, 3))
    halo8 = act8.copy()
    for _ in range(3):
        q = halo8.copy(); q[1:] |= halo8[:-1]; q[:-1] |= halo8[1:]; q[:, 1:] |= halo8[:, :-1]; q[:, :-1] |= halo8[:, 1:]; halo8 = q
    roi_mask_h = np.repeat(np.repeat(halo8, 8, axis=0), 8, axis=1)
    PA_h = np.where(roi_mask_h, PA_h, 0.0).astype(np.float32)
    PB_h = np.where(roi_mask_h, PB_h, 0.0).astype(np.float32)
    PA_guard_h = _dilate_max(PA_h, r=1)
    PB_guard_h = _dilate_max(PB_h, r=1)

    state.g_amb_prev = g_amb
    state.prev_ha = ha_raw
    state.prev_hb = hb_raw
    state.prev_shape = (H_orig, W_orig)
    state.sigma_blk_prev = sigma_blk_a
    state.pb_blk_prev = PB_h.reshape(bh, 8, bw, 8).mean((1, 3)).astype(np.float32)
    state.u1_blk_prev = U1_B_sub.reshape(bh, 2, bw, 2, 2).mean((1, 3)).astype(np.float32)

    res = dict(
        A_ref=A_luma, B_ref=B_luma, fwd_ref=fwd_p, bwd_ref=bwd_p,
        H_orig=H_orig, W_orig=W_orig, Hp=Hp, Wp=Wp,
        ha=ha_raw, hb=hb_raw, V0_A_blk=V0_A_blk, U0_B_blk=U0_B_blk,
        V1_A_sub=V1_A_sub, U1_B_sub=U1_B_sub, has_fg_A_sub=has_fg_A_sub, has_fg_B_sub=has_fg_B_sub,
        PA_h=PA_h, PB_h=PB_h, PA_guard_h=PA_guard_h, PB_guard_h=PB_guard_h,
        sigma_blk_a=sigma_blk_a, g_amb=g_amb, hold_reason=hold_reason, halo=float(halo8.mean()),
    )
    state.pair_key = pkey
    state.pair_cache = res
    return res

def _project_fg_candidates_3slot(V1_A_sub, PA_h, s, Hp, Wp):
    """Pass 3a: Gather-only 4-level block mipmap keeping top-3 ranked distinct foreground velocities."""
    bh, bw = Hp // 16, Wp // 16
    sh, sw = Hp // 8, Wp // 8

    PA_sub = PA_h.reshape(sh, 4, sw, 4)
    w_sub = np.maximum(0.0, PA_sub - 0.25).sum((1, 3)).astype(np.float32)
    has_sub = (PA_sub > 0.30).any((1, 3))

    w_blk_2x2 = w_sub.reshape(bh, 2, bw, 2)
    v_blk_2x2 = V1_A_sub.reshape(bh, 2, bw, 2, 2)
    has_src_fg = has_sub.reshape(bh, 2, bw, 2).any((1, 3))

    z_v = np.zeros((bh, bw, 3, 2), dtype=np.float32)
    z_w = np.zeros((bh, bw, 3), dtype=np.float32)
    if not has_src_fg.any():
        return z_v, z_w

    w_tot = w_blk_2x2.sum((1, 3))
    flat_w = w_blk_2x2.transpose(0, 2, 1, 3).reshape(bh, bw, 4)
    flat_v = v_blk_2x2.transpose(0, 2, 1, 3, 4).reshape(bh, bw, 4, 2)
    dom_idx = np.argmax(flat_w, axis=-1)
    by_g, bx_g = np.mgrid[0:bh, 0:bw]
    v_src = flat_v[by_g, bx_g, dom_idx]
    w_src = np.where(has_src_fg, np.maximum(w_tot, 0.1), 0.0).astype(np.float32)

    out_v = np.zeros((bh, bw, 3, 2), dtype=np.float32)
    out_w = np.zeros((bh, bw, 3), dtype=np.float32)

    pyr_v = [v_src]
    pyr_w = [w_src]
    for _ in range(3):
        vc, wc = pyr_v[-1], pyr_w[-1]
        hp, wp = wc.shape
        ph, pw = hp % 2, wp % 2
        if ph or pw:
            vc = np.pad(vc, ((0, ph), (0, pw), (0, 0)), mode="edge")
            wc = np.pad(wc, ((0, ph), (0, pw)), mode="constant")
        h2, w2 = wc.shape[0] // 2, wc.shape[1] // 2
        wb = wc.reshape(h2, 2, w2, 2).transpose(0, 2, 1, 3).reshape(h2, w2, 4)
        vb = vc.reshape(h2, 2, w2, 2, 2).transpose(0, 2, 1, 3, 4).reshape(h2, w2, 4, 2)
        best_c = np.argmax(wb, axis=-1)
        yy, xx = np.mgrid[0:h2, 0:w2]
        pyr_v.append(vb[yy, xx, best_c])
        pyr_w.append(wb.max(-1))

    for lvl, (vp, wp_m) in enumerate(zip(pyr_v, pyr_w)):
        if not (wp_m > 0.0).any():
            continue
        scale = 1 << lvl
        gy, gx = by_g // scale, bx_g // scale
        for dy_p in (-1, 0, 1):
            for dx_p in (-1, 0, 1):
                v_cand = fetch(vp, gx + dx_p, gy + dy_p)
                w_cand = fetch(wp_m, gx + dx_p, gy + dy_p)
                if not (w_cand > 0.0).any():
                    continue
                sx0 = np.round(bx_g - s * v_cand[..., 0] / 16.0).astype(np.int32)
                sy0 = np.round(by_g - s * v_cand[..., 1] / 16.0).astype(np.int32)
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        sbx0, sby0 = 2 * (sx0 + dx), 2 * (sy0 + dy)
                        for sdy in (0, 1):
                            for sdx in (0, 1):
                                hs = fetch(has_sub, sbx0 + sdx, sby0 + sdy)
                                if not hs.any():
                                    continue
                                vs = fetch(V1_A_sub, sbx0 + sdx, sby0 + sdy)
                                ws = fetch(w_sub, sbx0 + sdx, sby0 + sdy) + 0.05
                                src_bx = (sbx0 + sdx + 0.5) * 0.5 - 0.5
                                src_by = (sby0 + sdy + 0.5) * 0.5 - 0.5
                                lands = hs & (np.abs(src_bx + s * vs[..., 0] / 16.0 - bx_g) <= 1.35) & \
                                             (np.abs(src_by + s * vs[..., 1] / 16.0 - by_g) <= 1.35)
                                if not lands.any():
                                    continue
                                matched = np.zeros((bh, bw), dtype=bool)
                                for k in range(3):
                                    same = lands & (out_w[..., k] > 0.0) & (
                                        np.hypot(vs[..., 0] - out_v[..., k, 0], vs[..., 1] - out_v[..., k, 1]) <= 3.5
                                    )
                                    better = same & (ws > out_w[..., k])
                                    out_v[..., k, :] = np.where(better[..., None], vs, out_v[..., k, :])
                                    out_w[..., k] = np.where(better, ws, out_w[..., k])
                                    matched |= same
                                rem = lands & (~matched)
                                if not rem.any():
                                    continue
                                min_slot = np.argmin(out_w, axis=-1)
                                for k in range(3):
                                    rep = rem & (min_slot == k) & (ws > out_w[..., k])
                                    out_v[..., k, :] = np.where(rep[..., None], vs, out_v[..., k, :])
                                    out_w[..., k] = np.where(rep, ws, out_w[..., k])
    return out_v, out_w

def _synthesize_core(A, B, fwd, bwd, s, use_b=True, state=None, UV_A=None, UV_B=None):
    A_arr = np.asarray(A, dtype=np.float32)
    B_arr = np.asarray(B, dtype=np.float32)
    H_orig, W_orig = A_arr.shape[:2]

    if s <= 0.0:
        prov = np.zeros((H_orig, W_orig), dtype=np.uint8)
        return (A_arr.copy(), UV_A.copy() if UV_A is not None else None, prov)
    if s >= 1.0 and use_b:
        prov = np.ones((H_orig, W_orig), dtype=np.uint8)
        return (B_arr.copy(), UV_B.copy() if UV_B is not None else None, prov)

    L = solve_layers(A_arr, B_arr, fwd, bwd, state=state)
    s = float(s) * float(L["g_amb"])   # unsure: the whole picture is shown at an earlier moment, vectors stay true
    if s < 0.02:
        return (A_arr.copy(), UV_A.copy() if UV_A is not None else None, np.zeros((H_orig, W_orig), dtype=np.uint8))
    Hp, Wp = L["Hp"], L["Wp"]
    bh, bw = Hp // 16, Wp // 16
    Ap, Bp, _, _, _, _ = _pad_frame_and_vectors(A_arr, B_arr, fwd, bwd)
    A_luma_p = _to_luma(Ap)
    B_luma_p = _to_luma(Bp)

    Y, X = np.mgrid[0:H_orig, 0:W_orig] + 0.5
    bx = np.clip((X // 16).astype(np.int32), 0, bw - 1)
    by = np.clip((Y // 16).astype(np.int32), 0, bh - 1)

    V0_A_blk, U0_B_blk = L["V0_A_blk"], L["U0_B_blk"]
    PA_h, PB_h = L["PA_h"], L["PB_h"]
    ha, hb = L["ha"], L["hb"]
    sigma_full = lin(L["sigma_blk_a"], X / 16.0, Y / 16.0)

    if PA_h.max() <= 0.5:
        vbg0 = lin(V0_A_blk, X / 16.0, Y / 16.0)
        vbg = lin(
            V0_A_blk,
            np.clip(X - s * vbg0[..., 0], 0.5, W_orig - 0.5) / 16.0,
            np.clip(Y - s * vbg0[..., 1], 0.5, H_orig - 0.5) / 16.0,
        )
        zero_v = np.hypot(vbg[..., 0], vbg[..., 1]) < 0.0625
        qbx = np.clip(X - s * vbg[..., 0], 0.5, W_orig - 0.5)
        qby = np.clip(Y - s * vbg[..., 1], 0.5, H_orig - 0.5)
        if Ap.ndim == 3:
            out = np.where(zero_v[..., None], A_arr, cubic(Ap[:H_orig, :W_orig], qbx, qby))
        else:
            out = np.where(zero_v, A_arr, cubic(Ap[:H_orig, :W_orig], qbx, qby))
        uv_out = None
        if UV_A is not None:
            uh, uw = UV_A.shape[:2]
            Yc, Xc = np.mgrid[0:uh, 0:uw] + 0.5
            vc_bg = vbg[:uh * 2, :uw * 2].reshape(uh, 2, uw, 2, 2).mean((1, 3)) * 0.5
            uv_out = lin(UV_A, np.clip(Xc - s * vc_bg[..., 0], 0.5, uw - 0.5), np.clip(Yc - s * vc_bg[..., 1], 0.5, uh - 0.5))
        return out, uv_out, np.zeros((H_orig, W_orig), dtype=np.uint8)

    # Pass 3a & 3b: 3-Slot Ranked Foreground Gather + Fused 4-Tap Joint Bilateral Upsampling
    V1_A_sub, U1_B_sub = L["V1_A_sub"], L["U1_B_sub"]
    has_fg_A_sub = L["has_fg_A_sub"]
    vfg_slots, wfg_slots = _project_fg_candidates_3slot(V1_A_sub, PA_h, s, Hp, Wp)

    open_map = None
    fg_hits = np.zeros((H_orig, W_orig), dtype=bool)
    vfg_use = np.zeros((H_orig, W_orig, 2), dtype=np.float32)
    best_fg_surv = np.full((H_orig, W_orig), -1e9, dtype=np.float32)
    pa_hit_val = np.zeros((H_orig, W_orig), dtype=np.float32)

    for k in range(3):
        hblk = wfg_slots[..., k] > 0.0
        if not hblk.any():
            continue
        act = hblk[by, bx]
        vpx = vfg_slots[by, bx, k]
        q0x = np.clip(X - s * vpx[..., 0], 0.5, W_orig - 0.5)
        q0y = np.clip(Y - s * vpx[..., 1], 0.5, H_orig - 0.5)
        vref = _sample_fg_subgrid_gated(V1_A_sub, has_fg_A_sub, q0x * 0.5, q0y * 0.5)
        same = np.hypot(vref[..., 0] - vpx[..., 0], vref[..., 1] - vpx[..., 1]) <= 3.5
        vc = np.where(same[..., None], vref, vpx)
        qx = X - s * vc[..., 0]
        qy = Y - s * vc[..., 1]
        in_b = (qx >= -0.5) & (qx <= W_orig + 0.5) & (qy >= -0.5) & (qy <= H_orig + 0.5)
        qx_c = np.clip(qx, 0.5, W_orig - 0.5)
        qy_c = np.clip(qy, 0.5, H_orig - 0.5)

        I_q = lin(A_luma_p[:H_orig, :W_orig], qx_c, qy_c)
        pa_l = _jbu_prob_2x2_at_full(PA_h, ha, I_q, qx_c, qy_c, sigma_full, H_orig, W_orig)
        hit = act & in_b & (pa_l > 0.5)
        if not hit.any():
            continue

        dst_bx = np.clip(qx_c + vc[..., 0], 0.5, W_orig - 0.5)
        dst_by = np.clip(qy_c + vc[..., 1], 0.5, H_orig - 0.5)
        ub_d = lin(U1_B_sub, dst_bx / 8.0, dst_by / 8.0)
        I_b_dst = lin(B_luma_p[:H_orig, :W_orig], dst_bx, dst_by)
        surv = -np.hypot(ub_d[..., 0] - vc[..., 0], ub_d[..., 1] - vc[..., 1]) - np.abs(I_q - I_b_dst) / np.maximum(sigma_full, 4.0)
        take = hit & ((~fg_hits) | (surv > best_fg_surv))
        vfg_use = np.where(take[..., None], vc, vfg_use)
        best_fg_surv = np.where(take, surv, best_fg_surv)
        pa_hit_val = np.where(take, pa_l, pa_hit_val)
        fg_hits |= hit

    qfx_c = np.clip(X - s * vfg_use[..., 0], 0.5, W_orig - 0.5)
    qfy_c = np.clip(Y - s * vfg_use[..., 1], 0.5, H_orig - 0.5)

    # Dual-frame B-foreground rescue (draw_ab): recovers emerging limbs occluded in A and deforming/grain edges near s->1
    fg_from_B_mask = np.zeros((H_orig, W_orig), dtype=bool)
    qfx_B_c = X.copy()
    qfy_B_c = Y.copy()
    if use_b and (PB_h.max() > 0.5):
        has_fg_B_sub = L["has_fg_B_sub"]
        ufg_slots, uw_slots = _project_fg_candidates_3slot(-U1_B_sub, PB_h, 1.0 - s, Hp, Wp)
        best_b_surv = np.full((H_orig, W_orig), -1e9, dtype=np.float32)
        ufg_use = np.zeros((H_orig, W_orig, 2), dtype=np.float32)
        for k in range(3):
            hblk_b = uw_slots[..., k] > 0.0
            if not hblk_b.any():
                continue
            act_b = (~fg_hits) & hblk_b[by, bx]
            if not act_b.any():
                continue
            upx = -ufg_slots[by, bx, k]
            qb0x = np.clip(X + (1.0 - s) * upx[..., 0], 0.5, W_orig - 0.5)
            qb0y = np.clip(Y + (1.0 - s) * upx[..., 1], 0.5, H_orig - 0.5)
            uref = _sample_fg_subgrid_gated(U1_B_sub, has_fg_B_sub, qb0x * 0.5, qb0y * 0.5)
            same_b = np.hypot(uref[..., 0] - upx[..., 0], uref[..., 1] - upx[..., 1]) <= 3.5
            uc = np.where(same_b[..., None], uref, upx)
            qbx_f = X + (1.0 - s) * uc[..., 0]
            qby_f = Y + (1.0 - s) * uc[..., 1]
            in_bb = (qbx_f >= -0.5) & (qbx_f <= W_orig + 0.5) & (qby_f >= -0.5) & (qby_f <= H_orig + 0.5)
            qbxc = np.clip(qbx_f, 0.5, W_orig - 0.5)
            qbyc = np.clip(qby_f, 0.5, H_orig - 0.5)
            Ib_q = lin(B_luma_p[:H_orig, :W_orig], qbxc, qbyc)
            pb_l = _jbu_prob_2x2_at_full(PB_h, hb, Ib_q, qbxc, qbyc, sigma_full, H_orig, W_orig)
            # Back-project to A along uc: valid if occluded by a DIFFERENT limb in A, or mutual soft support in A
            qa_back_x = np.clip(qbxc - uc[..., 0], 0.5, W_orig - 0.5)
            qa_back_y = np.clip(qbyc - uc[..., 1], 0.5, H_orig - 0.5)
            pa_back = lin(PA_h, qa_back_x * 0.5, qa_back_y * 0.5)
            va_back = lin(V1_A_sub, qa_back_x / 8.0, qa_back_y / 8.0)
            occ_by_other_limb = (pa_back > 0.55) & (np.hypot(va_back[..., 0] - uc[..., 0], va_back[..., 1] - uc[..., 1]) > 4.5)
            Ia_back = lin(A_luma_p[:H_orig, :W_orig], qa_back_x, qa_back_y)
            mutual_soft = (pa_back > 0.24) & (np.abs(Ib_q - Ia_back) <= 1.35 * sigma_full)
            hit_b = act_b & in_bb & (pb_l > 0.58) & (occ_by_other_limb | mutual_soft)
            if not hit_b.any():
                continue
            surv_b = pb_l
            take_b_fg = hit_b & (surv_b > best_b_surv)
            ufg_use = np.where(take_b_fg[..., None], uc, ufg_use)
            best_b_surv = np.where(take_b_fg, surv_b, best_b_surv)
            fg_from_B_mask |= hit_b
        if fg_from_B_mask.any():
            qfx_B_c = np.clip(X + (1.0 - s) * ufg_use[..., 0], 0.5, W_orig - 0.5)
            qfy_B_c = np.clip(Y + (1.0 - s) * ufg_use[..., 1], 0.5, H_orig - 0.5)

    # Pass 3c: Rim-Guarded Background Gather & Double-Occluded Small-Opening Fill
    vbg0 = lin(V0_A_blk, X / 16.0, Y / 16.0)
    vbg = lin(
        V0_A_blk,
        np.clip(X - s * vbg0[..., 0], 0.5, W_orig - 0.5) / 16.0,
        np.clip(Y - s * vbg0[..., 1], 0.5, H_orig - 0.5) / 16.0,
    )
    qbx_A = X - s * vbg[..., 0]
    qby_A = Y - s * vbg[..., 1]
    in_bg_A = (qbx_A >= -0.5) & (qbx_A <= W_orig + 0.5) & (qby_A >= -0.5) & (qby_A <= H_orig + 0.5)
    qbx_Ac = np.clip(qbx_A, 0.5, W_orig - 0.5)
    qby_Ac = np.clip(qby_A, 0.5, H_orig - 0.5)

    PA_guard_h, PB_guard_h = L["PA_guard_h"], L["PB_guard_h"]
    I_bgA_lin = lin(A_luma_p[:H_orig, :W_orig], qbx_Ac, qby_Ac)
    pa_at_bg = _jbu_prob_2x2_at_full(PA_h, ha, I_bgA_lin, qbx_Ac, qby_Ac, sigma_full, H_orig, W_orig)
    pa_guard_bg = lin(PA_guard_h, qbx_Ac * 0.5, qby_Ac * 0.5)

    zero_bg_A = np.hypot(vbg[..., 0], vbg[..., 1]) < 0.0625
    A_crop = Ap[:H_orig, :W_orig]
    B_crop = Bp[:H_orig, :W_orig]
    if A_crop.ndim == 3:
        bg_from_A_cub = np.where(zero_bg_A[..., None], A_crop, cubic(A_crop, qbx_Ac, qby_Ac))
        bg_from_A_lin = lin(A_crop, qbx_Ac, qby_Ac)
        bg_from_A = np.where((pa_guard_bg < 0.15)[..., None], bg_from_A_cub, bg_from_A_lin)
    else:
        bg_from_A_cub = np.where(zero_bg_A, A_crop, cubic(A_crop, qbx_Ac, qby_Ac))
        bg_from_A_lin = lin(A_crop, qbx_Ac, qby_Ac)
        bg_from_A = np.where(pa_guard_bg < 0.15, bg_from_A_cub, bg_from_A_lin)

    bg_A_strict = in_bg_A & (pa_at_bg < 0.15) & (pa_guard_bg < 0.22)
    bg_A_usable = in_bg_A & (pa_at_bg < 0.45)

    if use_b:
        ubg0 = lin(U0_B_blk, X / 16.0, Y / 16.0)
        ubg = lin(
            U0_B_blk,
            np.clip(X + (1.0 - s) * ubg0[..., 0], 0.5, W_orig - 0.5) / 16.0,
            np.clip(Y + (1.0 - s) * ubg0[..., 1], 0.5, H_orig - 0.5) / 16.0,
        )
        qbx_B = X + (1.0 - s) * ubg[..., 0]
        qby_B = Y + (1.0 - s) * ubg[..., 1]
        in_bg_B = (qbx_B >= -0.5) & (qbx_B <= W_orig + 0.5) & (qby_B >= -0.5) & (qby_B <= H_orig + 0.5)
        qbx_Bc = np.clip(qbx_B, 0.5, W_orig - 0.5)
        qby_Bc = np.clip(qby_B, 0.5, H_orig - 0.5)

        I_bgB_lin = lin(B_luma_p[:H_orig, :W_orig], qbx_Bc, qby_Bc)
        pb_at_bg = _jbu_prob_2x2_at_full(PB_h, hb, I_bgB_lin, qbx_Bc, qby_Bc, sigma_full, H_orig, W_orig)
        pb_guard_bg = lin(PB_guard_h, qbx_Bc * 0.5, qby_Bc * 0.5)

        zero_B = np.hypot(ubg[..., 0], ubg[..., 1]) < 0.0625
        if B_crop.ndim == 3:
            bg_from_B_cub = np.where(zero_B[..., None], B_crop, cubic(B_crop, qbx_Bc, qby_Bc))
            bg_from_B = np.where((pb_guard_bg < 0.15)[..., None], bg_from_B_cub, lin(B_crop, qbx_Bc, qby_Bc))
        else:
            bg_from_B_cub = np.where(zero_B, B_crop, cubic(B_crop, qbx_Bc, qby_Bc))
            bg_from_B = np.where(pb_guard_bg < 0.15, bg_from_B_cub, lin(B_crop, qbx_Bc, qby_Bc))

        bg_B_strict = in_bg_B & (pb_at_bg < 0.15) & (pb_guard_bg < 0.22)
        bg_B_usable = in_bg_B & (pb_at_bg < 0.45)

        take_A = bg_A_strict | ((~bg_B_strict) & bg_A_usable & ((~bg_B_usable) | (pa_at_bg <= pb_at_bg)))
        take_B = (~take_A) & (bg_B_strict | bg_B_usable)
        both_occ = (~take_A) & (~take_B)

        if A_crop.ndim == 3:
            I_bg_new = np.where(take_A[..., None], bg_from_A, bg_from_B)
        else:
            I_bg_new = np.where(take_A, bg_from_A, bg_from_B)
        bg_is_B = take_B.copy()

        need_open_fill = both_occ
        if need_open_fill.any():
            best_d = np.full((H_orig, W_orig), 1e9, dtype=np.float32)
            prefer_a_fb = pa_at_bg <= pb_at_bg
            if A_crop.ndim == 3:
                best_val = np.where(prefer_a_fb[..., None], bg_from_A_lin, lin(B_crop, qbx_Bc, qby_Bc))
            else:
                best_val = np.where(prefer_a_fb, bg_from_A_lin, lin(B_crop, qbx_Bc, qby_Bc))
            best_from_b = ~prefer_a_fb

            dirs = (
                (1.0, 0.0), (-1.0, 0.0), (0.0, 1.0), (0.0, -1.0),
                (0.7071, 0.7071), (-0.7071, 0.7071), (0.7071, -0.7071), (-0.7071, -0.7071),
            )
            ny_, nx_ = np.where(need_open_fill)
            tid = (ny_ // 16) * ((W_orig + 15) // 16) + nx_ // 16
            nt = int(tid.max()) + 1
            cnt = np.bincount(tid, minlength=nt).astype(np.float32)
            t_best = np.full(nt, -1e9, dtype=np.float32)
            px_ok = np.zeros(ny_.size, dtype=bool); px_x = np.zeros(ny_.size, np.float32); px_y = px_x.copy(); px_b = np.zeros(ny_.size, bool); near = np.full(ny_.size, 1e9, np.float32)
            t_ok = px_ok.copy(); t_x, t_y, t_b = px_x.copy(), px_y.copy(), px_b.copy()
            for st in (3.0, 6.0, 11.0, 18.0, 28.0, 44.0, 68.0, 104.0):
                for dx, dy in dirs:
                    for src_b, X0, Y0, G in ((False, qbx_A, qby_A, PA_guard_h), (True, qbx_B, qby_B, PB_guard_h)):
                        xr = X0[ny_, nx_] + st * dx; yr = Y0[ny_, nx_] + st * dy
                        inn = (xr >= 0.5) & (xr <= W_orig - 0.5) & (yr >= 0.5) & (yr <= H_orig - 0.5)
                        xc_, yc_ = np.clip(xr, 0.5, W_orig - 0.5), np.clip(yr, 0.5, H_orig - 0.5)
                        ok = inn & (lin(G, xc_ * 0.5, yc_ * 0.5) < 0.08)
                        n1 = ok & (st < near); near = np.where(n1, st, near); px_ok |= n1; px_x = np.where(n1, xc_, px_x); px_y = np.where(n1, yc_, px_y); px_b = np.where(n1, src_b, px_b)
                        sc = np.bincount(tid, weights=ok, minlength=nt) / np.maximum(cnt, 1) - 0.004 * st
                        win = sc > t_best + 1e-6; t_best = np.where(win, sc, t_best); w = win[tid]
                        t_ok = np.where(w, ok, t_ok); t_x = np.where(w, xc_, t_x); t_y = np.where(w, yc_, t_y); t_b = np.where(w, src_b, t_b)
            use = px_ok; fx = px_x[use]; fy = px_y[use]; fb = px_b[use]; yy_, xx_ = ny_[use], nx_[use]
            va, vb_ = lin(A_crop, fx, fy), lin(B_crop, fx, fy)
            best_val = best_val.astype(np.float32); best_val[yy_, xx_] = np.where(fb[:, None] if A_crop.ndim == 3 else fb, vb_, va); best_from_b[yy_, xx_] = fb
            open_map = (yy_, xx_, fx, fy, fb)
            if A_crop.ndim == 3:
                I_bg_new = np.where(need_open_fill[..., None], best_val, I_bg_new)
            else:
                I_bg_new = np.where(need_open_fill, best_val, I_bg_new)
            bg_is_B = np.where(need_open_fill, best_from_b, bg_is_B)
    else:
        vfg_at_bg = lin(V1_A_sub, qbx_Ac / 8.0, qby_Ac / 8.0)
        dv = vfg_at_bg - vbg
        dv_len = np.maximum(np.hypot(dv[..., 0], dv[..., 1]), 1.0)
        dir_x, dir_y = -dv[..., 0] / dv_len, -dv[..., 1] / dv_len
        fill_x, fill_y = qbx_Ac.copy(), qby_Ac.copy()
        found = bg_A_usable.copy()
        for step in (2.0, 4.0, 7.0, 11.0, 16.0, 24.0, 36.0, 54.0, 80.0, 120.0, 176.0):
            px_s = np.clip(qbx_A + step * dir_x, 0.5, W_orig - 0.5)
            py_s = np.clip(qby_A + step * dir_y, 0.5, H_orig - 0.5)
            ok_s = lin(PA_guard_h, px_s * 0.5, py_s * 0.5) < 0.12
            take_s = (~found) & ok_s
            fill_x = np.where(take_s, px_s, fill_x)
            fill_y = np.where(take_s, py_s, fill_y)
            found |= take_s
        bg_extrap_A = cubic(A_crop, fill_x, fill_y)
        if A_crop.ndim == 3:
            I_bg_new = np.where(bg_A_usable[..., None], bg_from_A, bg_extrap_A)
        else:
            I_bg_new = np.where(bg_A_usable, bg_from_A, bg_extrap_A)
        bg_is_B = np.zeros((H_orig, W_orig), dtype=bool)
        ubg = np.zeros_like(vbg)

    zero_fg = np.hypot(vfg_use[..., 0], vfg_use[..., 1]) < 0.0625
    if A_crop.ndim == 3:
        fg_val = np.where(zero_fg[..., None], A_crop, cubic(A_crop, qfx_c, qfy_c))
    else:
        fg_val = np.where(zero_fg, A_crop, cubic(A_crop, qfx_c, qfy_c))

    pa_gx = lin(PA_h, np.clip((qfx_c + 1.5) * 0.5, 0.5, W_orig * 0.5 - 0.5), qfy_c * 0.5) - \
            lin(PA_h, np.clip((qfx_c - 1.5) * 0.5, 0.5, W_orig * 0.5 - 0.5), qfy_c * 0.5)
    pa_gy = lin(PA_h, qfx_c * 0.5, np.clip((qfy_c + 1.5) * 0.5, 0.5, H_orig * 0.5 - 0.5)) - \
            lin(PA_h, qfx_c * 0.5, np.clip((qfy_c - 1.5) * 0.5, 0.5, H_orig * 0.5 - 0.5))
    pa_glen = np.hypot(pa_gx, pa_gy)
    on_rim = fg_hits & (pa_glen > 0.15)

    prov = np.where(fg_hits, 0, np.where(bg_is_B, 1, 0)).astype(np.uint8)
    if on_rim.any():
        nx = pa_gx / np.maximum(pa_glen, 1e-5)
        ny = pa_gy / np.maximum(pa_glen, 1e-5)
        px_in = np.clip(qfx_c + 2.5 * nx, 0.5, W_orig - 0.5)
        py_in = np.clip(qfy_c + 2.5 * ny, 0.5, H_orig - 0.5)
        px_out = np.clip(qfx_c - 2.5 * nx, 0.5, W_orig - 0.5)
        py_out = np.clip(qfy_c - 2.5 * ny, 0.5, H_orig - 0.5)
        pa_in = lin(PA_h, px_in * 0.5, py_in * 0.5)
        pa_out = lin(PA_h, px_out * 0.5, py_out * 0.5)
        A_luma_c = A_luma_p[:H_orig, :W_orig]
        I_fg_in = lin(A_luma_c, px_in, py_in)
        I_bg_old_l = lin(A_luma_c, px_out, py_out)
        denom = I_fg_in - I_bg_old_l
        fg_luma_val = _to_luma(fg_val)
        valid_matte = on_rim & (pa_in > 0.52) & (pa_out < 0.45) & (np.abs(denom) > 12.0)
        alpha = np.clip((fg_luma_val - I_bg_old_l) / np.where(np.abs(denom) > 12.0, denom, 1.0), 0.0, 1.0)
        is_partial = valid_matte & (alpha > 0.03) & (alpha < 0.97)
        if A_crop.ndim == 3:
            I_bg_old_c = lin(A_crop, np.clip(qfx_c - 2.5 * nx, 0.5, W_orig - 0.5), np.clip(qfy_c - 2.5 * ny, 0.5, H_orig - 0.5))
            fg_rematted = fg_val + (1.0 - alpha)[..., None] * (I_bg_new - I_bg_old_c)
            fg_val = np.where(is_partial[..., None], fg_rematted, fg_val)
        else:
            fg_rematted = fg_val + (1.0 - alpha) * (I_bg_new - I_bg_old_l)
            fg_val = np.where(is_partial, fg_rematted, fg_val)
        prov = np.where(is_partial & bg_is_B, 2, prov).astype(np.uint8)

    if fg_from_B_mask.any():
        fg_B_val = cubic(B_crop, qfx_B_c, qfy_B_c)
        if A_crop.ndim == 3:
            I_bg_new = np.where(fg_from_B_mask[..., None], fg_B_val, I_bg_new)
        else:
            I_bg_new = np.where(fg_from_B_mask, fg_B_val, I_bg_new)
        prov = np.where((~fg_hits) & fg_from_B_mask, 1, prov).astype(np.uint8)

    if A_crop.ndim == 3:
        out = np.where(fg_hits[..., None], fg_val, I_bg_new)
    else:
        out = np.where(fg_hits, fg_val, I_bg_new)

    uv_out = None
    if UV_A is not None:
        uh, uw = UV_A.shape[:2]
        Yc, Xc = np.mgrid[0:uh, 0:uw] + 0.5
        SX, SY = qbx_Ac.astype(np.float32).copy(), qby_Ac.astype(np.float32).copy(); SB = bg_is_B.copy(); K = np.where(SB, 1, 0).astype(np.int8)
        if use_b:
            SX = np.where(SB, qbx_Bc, SX); SY = np.where(SB, qby_Bc, SY)
            if open_map is not None:
                yy_, xx_, fx, fy, fb = open_map; SX[yy_, xx_] = fx; SY[yy_, xx_] = fy; SB[yy_, xx_] = fb; K[yy_, xx_] = 2
            if fg_from_B_mask.any():
                q = fg_from_B_mask & ~fg_hits; SX = np.where(q, qfx_B_c, SX); SY = np.where(q, qfy_B_c, SY); SB = np.where(q, True, SB); K = np.where(q, 3, K)
        else:
            SX = np.where(bg_A_usable, SX, fill_x); SY = np.where(bg_A_usable, SY, fill_y)
        SX = np.where(fg_hits, qfx_c, SX); SY = np.where(fg_hits, qfy_c, SY); SB = np.where(fg_hits, False, SB); K = np.where(fg_hits, 4, K)
        f4 = lambda M: M[:uh * 2, :uw * 2].reshape(uh, 2, uw, 2).transpose(0, 2, 1, 3).reshape(uh, uw, 4)
        k4 = f4(K); same4 = (k4[..., :, None] == k4[..., None, :]).sum(-1); r = same4.argmax(-1)[..., None]
        t4 = lambda M: np.take_along_axis(f4(M), r, -1)[..., 0]
        ox = np.where(r[..., 0] % 2 == 0, 0.5, -0.5); oy = np.where(r[..., 0] < 2, 0.5, -0.5)
        ux, uy = np.clip((t4(SX) + ox) * 0.5, 0.5, uw - 0.5), np.clip((t4(SY) + oy) * 0.5, 0.5, uh - 0.5)
        uv_out = np.where(t4(SB)[..., None], lin(UV_B if UV_B is not None else UV_A, ux, uy), lin(UV_A, ux, uy)).astype(np.float32)
    return out, uv_out, prov

def draw_ab(A, B, fwd, bwd, s, state=None):
    """Synthesize frame at shift s using finished A and finished B (disocclusions filled from B)."""
    return _synthesize_core(A, B, fwd, bwd, s, use_b=True, state=state)[0]

def draw_a(A, B, fwd, bwd, s, state=None):
    """Synthesize frame at shift s drawing 100% of pixels from A alone (disocclusions filled from A)."""
    return _synthesize_core(A, B, fwd, bwd, s, use_b=False, state=state)[0]

def draw(A, B, fwd, bwd, s, state=None):
    """Primary entry point for score.py and score2.py (calls draw_ab)."""
    return draw_ab(A, B, fwd, bwd, s, state=state)

def draw_yuv420(YA, UVA, YB, UVB, fwd, bwd, s, state=None):
    """Synthesize YUV 4:2:0 luma (H, W) and chroma (H//2, W//2, 2) at shift s."""
    out_y, out_uv, _ = _synthesize_core(YA, YB, fwd, bwd, s, use_b=True, state=state, UV_A=UVA, UV_B=UVB)
    return out_y, out_uv

def source(A, B, fwd, bwd, s, state=None):
    """Per-pixel provenance ('A', 'B', or 'mixed') matching draw(A, B, fwd, bwd, s)."""
    _, _, prov = _synthesize_core(A, B, fwd, bwd, s, use_b=True, state=state)
    return np.where(prov == 0, "A", np.where(prov == 1, "B", "mixed"))
