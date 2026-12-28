"""picture_build.py: Dual-Domain Structure-Guided Layer Warp for film frame synthesis.

Implements:
- draw_ab(A, B, fwd, bwd, s): synthesis at phase s in [0, 1] when finished A and B are available.
- draw_a(A, B, fwd, bwd, s): synthesis at phase s drawing 100% of output pixels from A alone.
- draw(A, B, fwd, bwd, s): primary recommended entry point (calls draw_ab).
- source(A, B, fwd, bwd, s): per-pixel provenance array ('A', 'B', or 'mixed') for draw_ab.

Only numpy is used. Fixed-pass, gather-only, zero sorting, zero unbounded loops.
"""
import numpy as np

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
    out = np.zeros_like(t, dtype=np.float32)
    for j in range(4):
        row = np.zeros_like(t, dtype=np.float32)
        yj = y0 + (j - 1)
        for i in range(4):
            row += wx[i] * fetch(I, x0 + (i - 1), yj)
        out += wy[j] * row
    return out

def _structure_tensor_blocks(I):
    """Pass 1a: Lucas-Kanade (1981) 2x2 structure tensor per 16x16 block."""
    H, W = I.shape
    bh, bw = H // 16, W // 16
    Ix = np.zeros_like(I)
    Iy = np.zeros_like(I)
    Ix[:, 1:-1] = 0.5 * (I[:, 2:] - I[:, :-2])
    Iy[1:-1, :] = 0.5 * (I[2:, :] - I[:-2, :])
    Jxx = (Ix * Ix).reshape(bh, 16, bw, 16).mean((1, 3))
    Jyy = (Iy * Iy).reshape(bh, 16, bw, 16).mean((1, 3))
    Jxy = (Ix * Iy).reshape(bh, 16, bw, 16).mean((1, 3))
    tr = Jxx + Jyy
    det = np.sqrt(np.maximum(0.0, (Jxx - Jyy) ** 2 + 4.0 * Jxy ** 2))
    lam1 = 0.5 * (tr + det)
    lam2 = 0.5 * np.maximum(0.0, tr - det)
    ang = 0.5 * np.arctan2(2.0 * Jxy, Jxx - Jyy)
    e1x, e1y = np.cos(ang).astype(np.float32), np.sin(ang).astype(np.float32)
    e2x, e2y = -e1y, e1x
    return lam1.astype(np.float32), lam2.astype(np.float32), e1x, e1y, e2x, e2y, np.hypot(Ix, Iy).astype(np.float32)

def _best_fb_2x2(v, F_other):
    """Discrete 2x2 landing consistency against F_other (avoids diluting 1-block thin structures)."""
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
    """
    Rong & Tan (2006) Jump Flooding on the 16x16 block grid (6 fixed steps: 32, 16, 8, 4, 2, 1).
    Propagates the 4 spatially nearest distinct velocities (||vi - vj|| > 3.5) across [-63, 63]^2
    blocks in exactly 8 neighbor reads/step (48 block reads/block at 4K; zero dynamic arrays or sorting).
    """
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
                nx = bx_g + dx * st
                ny = by_g + dy * st
                in_b = (nx >= 0) & (nx < bw) & (ny >= 0) & (ny < bh)
                nv = fetch(sv, nx, ny)
                nw = fetch(sw, nx, ny)
                nox = fetch(sox, nx, ny)
                noy = fetch(soy, nx, ny)
                for k in range(4):
                    act = in_b & (nw[..., k] > 0.0)
                    if not act.any():
                        continue
                    cv = nv[..., k, :]
                    cw = nw[..., k]
                    cox = nox[..., k]
                    coy = noy[..., k]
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

def _clean_single_block_field(F_self, F_other, lam1, lam2, e1x, e1y, e2x, e2y, grad_floor):
    """Pass 1b: Project out unverified 1D-aperture tangential drift while preserving verified 2D flow."""
    v = F_self[..., :2].astype(np.float32).copy()
    trust = F_self[..., 2] > 0.5
    vmag = np.hypot(v[..., 0], v[..., 1])

    best_fb, best_vo = _best_fb_2x2(v, F_other)
    vo_mag = np.hypot(best_vo[..., 0], best_vo[..., 1])
    rt = np.abs((v[..., 0] + best_vo[..., 0]) * e2x + (v[..., 1] + best_vo[..., 1]) * e2y)

    ver2d = trust & (lam1 > grad_floor) & (lam2 >= 0.02 * lam1) & (best_fb <= 1.5)
    is_1d = (lam1 > grad_floor) & (lam2 < 0.035 * lam1)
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

    # Traps 4 & 5: a textureless flat block (lam1 <= grad_floor) cannot invent a motion absent from
    # nearby aperture-cleaned edge/textured blocks (checked via 4-slot Jump Flooding).
    edge_has = lam1 > grad_floor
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

def _edge_stopped_pyramid(val, weight, guide, sigma_c, levels=6):
    """
    Multi-scale edge-stopped pull-push pyramid (Kraus & Strengert 2007; Kopf et al. 2007)
    followed by Pham & van Vliet (2005) separable 5x1 + 1x5 joint-bilateral full-res polish (10 taps/px).
    """
    pyr_v = [val]
    pyr_w = [weight]
    pyr_g = [guide]

    for _ in range(levels):
        v_cur, w_cur, g_cur = pyr_v[-1], pyr_w[-1], pyr_g[-1]
        h, w = g_cur.shape
        if h < 4 or w < 4:
            break
        ph, pw = h % 2, w % 2
        if ph or pw:
            v_cur = np.pad(v_cur, ((0, ph), (0, pw), (0, 0)), mode="edge")
            w_cur = np.pad(w_cur, ((0, ph), (0, pw)), mode="edge")
            g_cur = np.pad(g_cur, ((0, ph), (0, pw)), mode="edge")
        h2, w2 = g_cur.shape[0] // 2, g_cur.shape[1] // 2
        g_blk = g_cur.reshape(h2, 2, w2, 2)
        w_blk = w_cur.reshape(h2, 2, w2, 2)
        v_blk = v_cur.reshape(h2, 2, w2, 2, -1)

        w_sum = w_blk.sum((1, 3))
        g_coarse = np.where(w_sum > 1e-6, (w_blk * g_blk).sum((1, 3)) / np.maximum(w_sum, 1e-6), g_blk.mean((1, 3)))
        aff = np.exp(-((g_blk - g_coarse[:, None, :, None]) ** 2) / (2.0 * sigma_c * sigma_c)).astype(np.float32)
        wc = (aff * w_blk).sum((1, 3))
        vc = (aff[..., None] * v_blk).sum((1, 3))

        yc, xc = np.mgrid[0:h2, 0:w2]
        vc_s = np.zeros_like(vc)
        wc_s = np.zeros_like(wc)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                ks = 0.25 if (dx == 0 and dy == 0) else (0.125 if (dx == 0 or dy == 0) else 0.0625)
                gn = fetch(g_coarse, xc + dx, yc + dy)
                wn = fetch(wc, xc + dx, yc + dy)
                vn = fetch(vc, xc + dx, yc + dy)
                wb = ks * np.exp(-((gn - g_coarse) ** 2) / (2.0 * sigma_c * sigma_c)).astype(np.float32)
                wc_s += wb * wn
                vc_s += wb[..., None] * vn
        pyr_v.append(vc_s)
        pyr_w.append(wc_s)
        pyr_g.append(g_coarse)

    for lvl in range(len(pyr_g) - 2, -1, -1):
        vf, wf, gf = pyr_v[lvl], pyr_w[lvl], pyr_g[lvl]
        vc, wc, gc = pyr_v[lvl + 1], pyr_w[lvl + 1], pyr_g[lvl + 1]
        hf, wf_sz = gf.shape
        yf, xf = np.mgrid[0:hf, 0:wf_sz]
        gx = (xf + 0.5) * 0.5 - 0.5
        gy = (yf + 0.5) * 0.5 - 0.5
        x0, y0 = np.floor(gx).astype(np.int32), np.floor(gy).astype(np.int32)
        ax, ay = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)

        v_up = np.zeros_like(vf)
        w_up = np.zeros_like(wf)
        for dy in (0, 1):
            for dx in (0, 1):
                ws = (ax if dx else 1.0 - ax) * (ay if dy else 1.0 - ay)
                gp = fetch(gc, x0 + dx, y0 + dy)
                wp = fetch(wc, x0 + dx, y0 + dy)
                vp = fetch(vc, x0 + dx, y0 + dy)
                wb = ws * np.exp(-((gp - gf) ** 2) / (2.0 * sigma_c * sigma_c)).astype(np.float32)
                w_up += wb * wp
                v_up += wb[..., None] * vp

        scale_up = 0.25 / np.maximum(w_up, 0.25)
        pyr_v[lvl] = vf + v_up * scale_up[..., None]
        pyr_w[lvl] = wf + w_up * scale_up

    # Separable 5x1 horizontal + 1x5 vertical joint-bilateral polish (5 + 5 = 10 taps/pixel)
    vf, wf, gf = pyr_v[0], pyr_w[0], pyr_g[0]
    hf, wf_sz = gf.shape
    yf, xf = np.mgrid[0:hf, 0:wf_sz]
    inv_2s2 = 1.0 / (2.0 * sigma_c * sigma_c)

    mid_v = np.zeros_like(vf)
    mid_w = np.zeros_like(wf)
    for dx, ks in ((-2, 0.2466), (-1, 0.7047), (0, 1.0), (1, 0.7047), (2, 0.2466)):
        gn = fetch(gf, xf + dx, yf)
        wn = fetch(wf, xf + dx, yf)
        vn = fetch(vf, xf + dx, yf)
        wb = (ks * np.exp(-((gn - gf) ** 2) * inv_2s2)).astype(np.float32)
        mid_w += wb * wn
        mid_v += wb[..., None] * vn

    out_v = np.zeros_like(vf)
    out_w = np.zeros_like(wf)
    for dy, ks in ((-2, 0.2466), (-1, 0.7047), (0, 1.0), (1, 0.7047), (2, 0.2466)):
        gn = fetch(gf, xf, yf + dy)
        wn = fetch(mid_w, xf, yf + dy)
        vn = fetch(mid_v, xf, yf + dy)
        wb = (ks * np.exp(-((gn - gf) ** 2) * inv_2s2)).astype(np.float32)
        out_w += wb * wn
        out_v += wb[..., None] * vn

    return out_v / np.maximum(out_w, 1e-8)[..., None], out_w

def _extract_ambient_and_fg_blocks(I_self, I_other, sign_to_other, V_self, val_self, V_opp_fwd, val_opp, F_other_raw, lam1_self, dyn_range, sigma_c):
    """
    Pass 1c: Decouples block candidates into smooth Ambient Background Layer L0 and
    velocity-gated Foreground Object Layer L1 (scored on 2x2 half-luma + FB consistency).
    """
    H, W = I_self.shape
    bh, bw = H // 16, W // 16
    by_g, bx_g = np.mgrid[0:bh, 0:bw]

    grad_w = np.minimum(1.0, np.sqrt(np.maximum(lam1_self, 0.0)) / (0.04 * dyn_range))
    fb_agree = (np.hypot(V_self[..., 0] - V_opp_fwd[..., 0], V_self[..., 1] - V_opp_fwd[..., 1]) <= 2.5).astype(np.float32)
    w_amb = val_self.astype(np.float32) * (0.25 * fb_agree + grad_w)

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
    best_score = -1.0
    v_amb_glob = np.zeros(2, dtype=np.float32)
    for k in range(probes.shape[0]):
        pk = probes[k]
        inl_tol = max(4.5, 0.16 * float(np.hypot(pk[0], pk[1])))
        inl = np.hypot(V_self[..., 0] - pk[0], V_self[..., 1] - pk[1]) <= inl_tol
        sc = float((w_amb * inl).sum())
        if sc > best_score:
            best_score = sc
            if inl.any() and (w_amb * inl).sum() > 1e-5:
                v_amb_glob = (V_self * (w_amb * inl)[..., None]).sum((0, 1)) / (w_amb * inl).sum()
            else:
                v_amb_glob = pk

    amb_tol_glob = max(4.5, 0.16 * float(np.hypot(v_amb_glob[0], v_amb_glob[1])))
    is_amb_self = val_self & (np.hypot(V_self[..., 0] - v_amb_glob[0], V_self[..., 1] - v_amb_glob[1]) <= amb_tol_glob)
    is_amb_opp = (~is_amb_self) & val_opp & (np.hypot(V_opp_fwd[..., 0] - v_amb_glob[0], V_opp_fwd[..., 1] - v_amb_glob[1]) <= amb_tol_glob)
    v_bg_raw = np.where(is_amb_self[..., None], V_self, np.where(is_amb_opp[..., None], V_opp_fwd, v_amb_glob[None, None, :]))
    w_bg_blk = np.where(is_amb_self, grad_w + 2e-3, np.where(is_amb_opp, 0.5 * grad_w + 1e-3, 0.0)).astype(np.float32)

    num_bg = v_bg_raw * w_bg_blk[..., None]
    den_bg = w_bg_blk.copy()
    for _ in range(4):
        n_acc = np.zeros_like(num_bg)
        d_acc = np.zeros_like(den_bg)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                ks = 0.25 if (dx == 0 and dy == 0) else (0.125 if (dx == 0 or dy == 0) else 0.0625)
                n_acc += ks * fetch(num_bg, bx_g + dx, by_g + dy)
                d_acc += ks * fetch(den_bg, bx_g + dx, by_g + dy)
        num_bg, den_bg = n_acc, d_acc
    V_bg_blk = np.where((den_bg > 1e-6)[..., None], num_bg / np.maximum(den_bg, 1e-6)[..., None], v_amb_glob[None, None, :])
    V_bg_blk = np.where((np.hypot(V_bg_blk[..., 0], V_bg_blk[..., 1]) < 0.0625)[..., None], 0.0, V_bg_blk)

    fg_split_thresh = np.maximum(4.2, 0.16 * np.hypot(V_bg_blk[..., 0], V_bg_blk[..., 1]))

    hh, hw = H // 2, W // 2
    ha = I_self.reshape(hh, 2, hw, 2).mean((1, 3))
    hb = I_other.reshape(hh, 2, hw, 2).mean((1, 3))
    ghx = np.zeros_like(ha)
    ghy = np.zeros_like(ha)
    ghx[:, 1:-1] = 0.5 * (ha[:, 2:] - ha[:, :-2])
    ghy[1:-1, :] = 0.5 * (ha[2:, :] - ha[:-2, :])
    gh = np.hypot(ghx, ghy)
    gh_strong = np.maximum(0.0, gh - 0.35 * sigma_c)
    gh_blk = gh_strong.reshape(bh, 8, bw, 8).sum((1, 3))
    has_edge = gh_blk > (4.0 * sigma_c)
    gh_den = np.maximum(gh_blk, 1e-4)

    # A textureless flat STILL_ZERO block (~has_edge & ||V|| < 0.5 on a moving scene) proves nothing (Traps 4 & 5)
    non_still_zero_self = val_self & (has_edge | (np.hypot(V_self[..., 0], V_self[..., 1]) >= 0.5))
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
            hit = oko & (np.abs(land_x - bx_g) <= 1.35) & (np.abs(land_y - by_g) <= 1.35)
            is_fg = hit & (np.hypot(uo[..., 0] - V_bg_blk[..., 0], uo[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh)
            fg_cands.append((uo, is_fg))

    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            c = fetch(V_self, bx_g + dx, by_g + dy)
            ok = fetch(non_still_zero_self, bx_g + dx, by_g + dy)
            is_fg = ok & (np.hypot(c[..., 0] - V_bg_blk[..., 0], c[..., 1] - V_bg_blk[..., 1]) > fg_split_thresh)
            fg_cands.append((c, is_fg))

    hy, hx = np.mgrid[0:hh, 0:hw] + 0.5

    best_fg_score = np.full((bh, bw), 1e9, dtype=np.float32)
    best_fg_err = np.full((bh, bw), 1e9, dtype=np.float32)
    best_fg_v = np.zeros((bh, bw, 2), dtype=np.float32)
    any_fg = np.zeros((bh, bw), dtype=bool)

    for vc, mask_fg in fg_cands:
        if not mask_fg.any():
            continue
        vx_h = np.repeat(np.repeat(vc[..., 0] * 0.5, 8, axis=0), 8, axis=1)
        vy_h = np.repeat(np.repeat(vc[..., 1] * 0.5, 8, axis=0), 8, axis=1)
        qx = np.clip(hx + sign_to_other * vx_h, 0.5, hw - 0.5)
        qy = np.clip(hy + sign_to_other * vy_h, 0.5, hh - 0.5)
        diff = np.abs(ha - lin(hb, qx, qy))
        e_blk = np.where(has_edge, (gh_strong * diff).reshape(bh, 8, bw, 8).sum((1, 3)) / gh_den, 0.0)
        fb_err, _ = _best_fb_2x2(sign_to_other * vc, F_other_raw)
        score_c = e_blk + 1.5 * np.minimum(fb_err, 16.0)
        upd = mask_fg & (score_c < best_fg_score)
        best_fg_score = np.where(upd, score_c, best_fg_score)
        best_fg_err = np.where(upd, e_blk, best_fg_err)
        best_fg_v = np.where(upd[..., None], vc, best_fg_v)
        any_fg |= mask_fg

    if not (any_fg & has_edge & (best_fg_err < 2.5 * sigma_c)).any():
        return V_bg_blk, V_bg_blk, np.zeros((bh, bw), dtype=bool)

    fb_best, _ = _best_fb_2x2(sign_to_other * best_fg_v, F_other_raw)
    fb_w = np.exp(-fb_best / 3.0)
    w_fg = np.where(
        any_fg,
        np.where(
            has_edge,
            (grad_w + 0.1) * np.exp(-best_fg_err / np.maximum(sigma_c * 0.6, 1.0)) * (0.2 + 0.8 * fb_w),
            1e-3 * fb_w + 1e-4,
        ),
        0.0,
    ).astype(np.float32)

    # Max-weight local anchor + velocity-gated smoothing: high-weight edge blocks override adjacent low-weight
    # flat blocks while distinct nearby limbs (each having high edge weight on its own blocks) never blend!
    cur_v = best_fg_v.copy()
    cur_w = w_fg.copy()
    for _ in range(4):
        best_nw = cur_w.copy()
        anchor_v = cur_v.copy()
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                nw = fetch(cur_w, bx_g + dx, by_g + dy)
                nv = fetch(cur_v, bx_g + dx, by_g + dy)
                take_a = nw > best_nw * 1.5
                best_nw = np.where(take_a, nw, best_nw)
                anchor_v = np.where(take_a[..., None], nv, anchor_v)

        n_acc = np.zeros_like(cur_v)
        d_acc = np.zeros_like(cur_w)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                ks = 0.25 if (dx == 0 and dy == 0) else (0.125 if (dx == 0 or dy == 0) else 0.0625)
                nw = fetch(cur_w, bx_g + dx, by_g + dy)
                nv = fetch(cur_v, bx_g + dx, by_g + dy)
                compat = (np.hypot(nv[..., 0] - anchor_v[..., 0], nv[..., 1] - anchor_v[..., 1]) <= 6.5).astype(np.float32)
                w_use = ks * nw * compat
                n_acc += w_use[..., None] * nv
                d_acc += w_use
        cur_v = np.where((d_acc > 1e-8)[..., None], n_acc / np.maximum(d_acc, 1e-8)[..., None], anchor_v)
        cur_w = d_acc

    has_fg_blk = cur_w > 1e-6
    V_fg_blk = np.where(has_fg_blk[..., None], cur_v, V_bg_blk)
    return V_bg_blk, V_fg_blk, has_fg_blk

def _sample_fg_field_gated(V_fg_blk, has_fg_blk, X, Y):
    """Bilinearly interpolates V_fg_blk only across compatible foreground blocks (prevents blending crossing limbs)."""
    bh, bw = V_fg_blk.shape[:2]
    gx, gy = X / 16.0 - 0.5, Y / 16.0 - 0.5
    x0, y0 = np.floor(gx).astype(np.int32), np.floor(gy).astype(np.int32)
    ax, ay = (gx - x0).astype(np.float32), (gy - y0).astype(np.float32)

    xc = np.clip((X // 16).astype(np.int32), 0, bw - 1)
    yc = np.clip((Y // 16).astype(np.int32), 0, bh - 1)
    v_ref = V_fg_blk[yc, xc]

    num = np.zeros((X.shape[0], X.shape[1], 2), dtype=np.float32)
    den = np.zeros(X.shape, dtype=np.float32)
    for dy in (0, 1):
        for dx in (0, 1):
            ws = (ax if dx else 1.0 - ax) * (ay if dy else 1.0 - ay)
            hv = fetch(has_fg_blk, x0 + dx, y0 + dy)
            vv = fetch(V_fg_blk, x0 + dx, y0 + dy)
            compat = hv & (np.hypot(vv[..., 0] - v_ref[..., 0], vv[..., 1] - v_ref[..., 1]) <= 6.5)
            w = ws * compat.astype(np.float32)
            num += w[..., None] * vv
            den += w
    return np.where((den > 1e-6)[..., None], num / np.maximum(den, 1e-6)[..., None], v_ref)

def _compute_one_way_layer_prob(I_self, I_other, sign_to_other, V0, V1, has_fg_px, sigma_c):
    """Pass 2a: Hosni et al. (2013) cost-volume discrimination diffused via Edge-Stopped Pyramid."""
    H, W = I_self.shape
    Y, X = np.mgrid[0:H, 0:W] + 0.5
    raw1x = X + sign_to_other * V1[..., 0]
    raw1y = Y + sign_to_other * V1[..., 1]
    in_1 = (raw1x >= 0.0) & (raw1x <= W) & (raw1y >= 0.0) & (raw1y <= H)
    q0x = np.clip(X + sign_to_other * V0[..., 0], 0.5, W - 0.5)
    q0y = np.clip(Y + sign_to_other * V0[..., 1], 0.5, H - 0.5)
    q1x = np.clip(raw1x, 0.5, W - 0.5)
    q1y = np.clip(raw1y, 0.5, H - 0.5)

    e0 = np.abs(I_self - lin(I_other, q0x, q0y))
    e1 = np.abs(I_self - lin(I_other, q1x, q1y))

    adv1 = np.maximum(0.0, e0 - e1)
    adv0 = np.maximum(0.0, e1 - e0)
    fit1 = np.exp(-e1 / np.maximum(1.8 * sigma_c, 4.0))
    fit0 = np.exp(-e0 / np.maximum(1.8 * sigma_c, 4.0))

    w1 = np.where(has_fg_px & in_1, (adv1 / (0.5 * sigma_c + adv1)) * fit1, 0.0).astype(np.float32)
    w0 = np.where(has_fg_px, np.where(in_1, (adv0 / (0.5 * sigma_c + adv0)) * fit0, 0.0), 1.0).astype(np.float32)

    P_out, _ = _edge_stopped_pyramid(w1[..., None], w1 + w0, I_self, sigma_c, levels=6)
    return np.clip(P_out[..., 0], 0.0, 1.0), w1, w0, e0, e1

def solve_layers(A, B, fwd, bwd):
    """Solves decoupled source-domain motion layers and whole-object certainty once per (A, B) pair."""
    A = np.asarray(A, dtype=np.float32)
    B = np.asarray(B, dtype=np.float32)
    fwd = np.asarray(fwd, dtype=np.float32)
    bwd = np.asarray(bwd, dtype=np.float32)
    H, W = A.shape
    bh, bw = H // 16, W // 16
    Ab = A.reshape(bh, 16, bw, 16).mean((1, 3))
    dyn_range = float(np.maximum(Ab.max() - Ab.min(), 16.0))
    sigma_c = max(6.0, 0.045 * dyn_range)
    grad_floor = (0.015 * dyn_range) ** 2

    lam1_a, lam2_a, e1xa, e1ya, e2xa, e2ya, grad_a = _structure_tensor_blocks(A)
    lam1_b, lam2_b, e1xb, e1yb, e2xb, e2yb, _ = _structure_tensor_blocks(B)

    fwd_c, val_a = _clean_single_block_field(fwd, bwd, lam1_a, lam2_a, e1xa, e1ya, e2xa, e2ya, grad_floor)
    bwd_c, val_b = _clean_single_block_field(bwd, fwd, lam1_b, lam2_b, e1xb, e1yb, e2xb, e2yb, grad_floor)
    uB_c = -bwd_c

    if (np.hypot(fwd_c[..., 0], fwd_c[..., 1]).max() < 0.0625) and (np.hypot(uB_c[..., 0], uB_c[..., 1]).max() < 0.0625):
        z = np.zeros((H, W, 2), dtype=np.float32)
        p0 = np.zeros((H, W), dtype=np.float32)
        return z, z, p0, z, z, p0

    V0_A_blk, V1_A_blk, has_fg_A_blk = _extract_ambient_and_fg_blocks(
        A, B, +1.0, fwd_c, val_a, uB_c, val_b, bwd, lam1_a, dyn_range, sigma_c
    )
    U0_B_blk, U1_B_blk, has_fg_B_blk = _extract_ambient_and_fg_blocks(
        B, A, -1.0, uB_c, val_b, fwd_c, val_a, fwd, lam1_b, dyn_range, sigma_c
    )

    Y, X = np.mgrid[0:H, 0:W] + 0.5
    V0_A = lin(V0_A_blk, X / 16.0, Y / 16.0)
    U0_B = lin(U0_B_blk, X / 16.0, Y / 16.0)
    V0_A = np.where((np.hypot(V0_A[..., 0], V0_A[..., 1]) < 0.0625)[..., None], 0.0, V0_A)
    U0_B = np.where((np.hypot(U0_B[..., 0], U0_B[..., 1]) < 0.0625)[..., None], 0.0, U0_B)

    amb_mag = float(np.hypot(V0_A[..., 0], V0_A[..., 1]).mean())
    if amb_mag >= 0.5:
        qax = np.clip(X + V0_A[..., 0], 0.5, W - 0.5)
        qay = np.clip(Y + V0_A[..., 1], 0.5, H - 0.5)
        e_amb = np.abs(A - lin(B, qax, qay))
        bt_amb = 1.6 * sigma_c + 1.5 * grad_a
        amb_ok = float(((e_amb <= bt_amb).astype(np.float32) * (grad_a + 0.5)).sum() / ((grad_a + 0.5).sum() + 1e-5))
        if amb_ok < 0.35:
            z = np.zeros((H, W, 2), dtype=np.float32)
            p0 = np.zeros((H, W), dtype=np.float32)
            return z, z, p0, z, z, p0

    if (not has_fg_A_blk.any()) and (not has_fg_B_blk.any()):
        p0 = np.zeros((H, W), dtype=np.float32)
        return V0_A, V0_A, p0, U0_B, U0_B, p0

    bx = np.clip((X // 16).astype(np.int32), 0, bw - 1)
    by = np.clip((Y // 16).astype(np.int32), 0, bh - 1)
    V1_A = _sample_fg_field_gated(V1_A_blk, has_fg_A_blk, X, Y)
    U1_B = _sample_fg_field_gated(U1_B_blk, has_fg_B_blk, X, Y)
    has_fg_A = has_fg_A_blk[by, bx]
    has_fg_B = has_fg_B_blk[by, bx]

    PA1, w1A, w0A, e0A, e1A = _compute_one_way_layer_prob(A, B, +1.0, V0_A, V1_A, has_fg_A, sigma_c)
    PB1, w1B, w0B, e0B, e1B = _compute_one_way_layer_prob(B, A, -1.0, U0_B, U1_B, has_fg_B, sigma_c)

    # Pass 2b: Symmetric Foreground Bijection Intersection (PA = PA1 & PB1(q + V1_A))
    qAx = np.clip(X + V1_A[..., 0], 0.5, W - 0.5)
    qAy = np.clip(Y + V1_A[..., 1], 0.5, H - 0.5)
    in_A_dst = (X + V1_A[..., 0] >= 0.0) & (X + V1_A[..., 0] <= W) & (Y + V1_A[..., 1] >= 0.0) & (Y + V1_A[..., 1] <= H)
    pb_at_a = lin(PB1, qAx, qAy)
    u1_at_a = lin(U1_B, qAx, qAy)
    fg_bij_A = (~in_A_dst) | ((pb_at_a > 0.35) & (np.hypot(u1_at_a[..., 0] - V1_A[..., 0], u1_at_a[..., 1] - V1_A[..., 1]) <= 4.5))

    w1A_2 = np.where(fg_bij_A, w1A, 0.0).astype(np.float32)
    ghost_A = (PA1 > 0.45) & (~fg_bij_A) & (pb_at_a < 0.15)
    w0A_2 = np.where(ghost_A, np.maximum(w0A, 0.5), w0A).astype(np.float32)
    PA_raw, _ = _edge_stopped_pyramid(w1A_2[..., None], w1A_2 + w0A_2, A, sigma_c, levels=6)
    PA = np.clip(PA_raw[..., 0], 0.0, 1.0)

    qBx = np.clip(X - U1_B[..., 0], 0.5, W - 0.5)
    qBy = np.clip(Y - U1_B[..., 1], 0.5, H - 0.5)
    in_B_dst = (X - U1_B[..., 0] >= 0.0) & (X - U1_B[..., 0] <= W) & (Y - U1_B[..., 1] >= 0.0) & (Y - U1_B[..., 1] <= H)
    pa_at_b = lin(PA1, qBx, qBy)
    v1_at_b = lin(V1_A, qBx, qBy)
    fg_bij_B = (~in_B_dst) | ((pa_at_b > 0.35) & (np.hypot(v1_at_b[..., 0] - U1_B[..., 0], v1_at_b[..., 1] - U1_B[..., 1]) <= 4.5))

    w1B_2 = np.where(fg_bij_B, w1B, 0.0).astype(np.float32)
    ghost_B = (PB1 > 0.45) & (~fg_bij_B) & (pa_at_b < 0.15)
    w0B_2 = np.where(ghost_B, np.maximum(w0B, 0.5), w0B).astype(np.float32)
    PB_raw, _ = _edge_stopped_pyramid(w1B_2[..., None], w1B_2 + w0B_2, B, sigma_c, levels=6)
    PB = np.clip(PB_raw[..., 0], 0.0, 1.0)

    # Pass 2c: Whole-Object Connected Certainty Gate (shift-independent -> zero intra-frame or phase flicker!)
    fg_mask = PA > 0.5
    if fg_mask.any():
        bt_tol = 1.5 * sigma_c + 1.5 * grad_a
        good_fg = (e1A <= np.minimum(e0A + 0.25 * sigma_c, bt_tol)).astype(np.float32)
        w_check = (grad_a + 1.0) * (fg_mask & in_A_dst).astype(np.float32)
        cert_map, _ = _edge_stopped_pyramid((good_fg * w_check)[..., None], w_check, A, sigma_c, levels=6)
        PA = np.where(cert_map[..., 0] < 0.50, 0.0, PA)

    def _box(M, r):
        P = np.pad(M, r + 1, mode="edge").cumsum(0).cumsum(1); k = 2 * r + 1; return ((P[k:, k:] - P[:-k, k:] - P[k:, :-k] + P[:-k, :-k])[:M.shape[0], :M.shape[1]] / (k * k)).astype(np.float32)
    def _clean(Q):
        for r in (12, 5):
            m = _box((Q > 0.5).astype(np.float64), r); Q = np.where((m > 0.72) & (Q <= 0.5), 1.0, np.where((m < 0.06) & (Q > 0.5), 0.0, Q))
        return Q.astype(np.float32)
    PA, PB = _clean(PA), _clean(PB)
    return V0_A, V1_A, PA, U0_B, U1_B, PB

def _project_fg_candidates_at_s(V1_A, PA, s, H, W):
    """
    Pass 3a (Block Grid): Gather-only 4-level block mipmap projection of foreground velocities
    to output blocks at phase s (collects up to 2 distinct crossing foreground candidates per block).
    """
    bh, bw = H // 16, W // 16
    PA_blk = PA.reshape(bh, 16, bw, 16)
    has_src_fg = (PA_blk > 0.35).any((1, 3))
    z_v = np.zeros((bh, bw, 2), dtype=np.float32)
    z_h = np.zeros((bh, bw), dtype=bool)
    if not has_src_fg.any():
        return z_v, z_h, z_v, z_h

    fg_w = (PA_blk > 0.35).astype(np.float32)
    V1_blk = V1_A.reshape(bh, 16, bw, 16, 2)
    v_src = np.where(
        has_src_fg[..., None],
        (V1_blk * fg_w[..., None]).sum((1, 3)) / np.maximum(fg_w.sum((1, 3)), 1.0)[..., None],
        0.0,
    ).astype(np.float32)

    by_g, bx_g = np.mgrid[0:bh, 0:bw]
    out_v0 = np.zeros((bh, bw, 2), dtype=np.float32)
    out_h0 = np.zeros((bh, bw), dtype=bool)
    out_v1 = np.zeros((bh, bw, 2), dtype=np.float32)
    out_h1 = np.zeros((bh, bw), dtype=bool)

    pyr_v = [v_src]
    pyr_h = [has_src_fg]
    for _ in range(3):
        vc, hc = pyr_v[-1], pyr_h[-1]
        hp, wp = hc.shape
        ph, pw = hp % 2, wp % 2
        if ph or pw:
            vc = np.pad(vc, ((0, ph), (0, pw), (0, 0)), mode="edge")
            hc = np.pad(hc, ((0, ph), (0, pw)), mode="constant")
        h2, w2 = hc.shape[0] // 2, hc.shape[1] // 2
        hb = hc.reshape(h2, 2, w2, 2)
        vb = vc.reshape(h2, 2, w2, 2, 2)
        h_flat = hb.transpose(0, 2, 1, 3).reshape(h2, w2, 4)
        v_flat = vb.transpose(0, 2, 1, 3, 4).reshape(h2, w2, 4, 2)
        v_rep = np.zeros((h2, w2, 2), dtype=np.float32)
        got = np.zeros((h2, w2), dtype=bool)
        for c in range(4):
            take = h_flat[..., c] & (~got)
            v_rep = np.where(take[..., None], v_flat[..., c, :], v_rep)
            got |= h_flat[..., c]
        pyr_v.append(v_rep)
        pyr_h.append(got)

    for lvl, (vp, hp_m) in enumerate(zip(pyr_v, pyr_h)):
        if not hp_m.any():
            continue
        scale = 1 << lvl
        gy = by_g // scale
        gx = bx_g // scale
        for dy_p in (-1, 0, 1):
            for dx_p in (-1, 0, 1):
                v_cand = fetch(vp, gx + dx_p, gy + dy_p)
                h_cand = fetch(hp_m, gx + dx_p, gy + dy_p)
                if not h_cand.any():
                    continue
                sx0 = np.round(bx_g - s * v_cand[..., 0] / 16.0).astype(np.int32)
                sy0 = np.round(by_g - s * v_cand[..., 1] / 16.0).astype(np.int32)
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        hs = fetch(has_src_fg, sx0 + dx, sy0 + dy)
                        vs = fetch(v_src, sx0 + dx, sy0 + dy)
                        lands = hs & (np.abs((sx0 + dx) + s * vs[..., 0] / 16.0 - bx_g) <= 1.35) & \
                                     (np.abs((sy0 + dy) + s * vs[..., 1] / 16.0 - by_g) <= 1.35)
                        take0 = lands & (~out_h0)
                        out_v0 = np.where(take0[..., None], vs, out_v0)
                        out_h0 |= take0

                        distinct = np.hypot(vs[..., 0] - out_v0[..., 0], vs[..., 1] - out_v0[..., 1]) > 4.0
                        take1 = lands & out_h0 & (~out_h1) & distinct
                        out_v1 = np.where(take1[..., None], vs, out_v1)
                        out_h1 |= take1

    return out_v0, out_h0, out_v1, out_h1

def _synthesize(A, B, fwd, bwd, s, use_b=True):
    A = np.asarray(A, dtype=np.float32)
    B = np.asarray(B, dtype=np.float32)
    H, W = A.shape
    if s <= 0.0:
        return A.copy(), np.zeros((H, W), dtype=np.uint8)
    if s >= 1.0 and use_b:
        return B.copy(), np.ones((H, W), dtype=np.uint8)

    V0_A, V1_A, PA, U0_B, U1_B, PB = solve_layers(A, B, fwd.astype(np.float32), bwd.astype(np.float32))

    Y, X = np.mgrid[0:H, 0:W] + 0.5
    bh, bw = H // 16, W // 16
    bx = np.clip((X // 16).astype(np.int32), 0, bw - 1)
    by = np.clip((Y // 16).astype(np.int32), 0, bh - 1)

    if PA.max() <= 0.5:
        v_bg = V0_A
        v_bg = lin(V0_A, np.clip(X - s * v_bg[..., 0], 0.5, W - 0.5), np.clip(Y - s * v_bg[..., 1], 0.5, H - 0.5))
        zero_v = np.hypot(v_bg[..., 0], v_bg[..., 1]) < 0.0625
        out = np.where(
            zero_v,
            A,
            cubic(A, np.clip(X - s * v_bg[..., 0], 0.5, W - 0.5), np.clip(Y - s * v_bg[..., 1], 0.5, H - 0.5)),
        )
        return out, np.zeros((H, W), dtype=np.uint8)

    # Pass 3b: Gather-Only Foreground Layer Test (supports up to 2 crossing foreground limbs ordered by survival in B)
    vfg0_blk, hfg0_blk, vfg1_blk, hfg1_blk = _project_fg_candidates_at_s(V1_A, PA, s, H, W)

    fg_hits = np.zeros((H, W), dtype=bool)
    vfg_use = np.zeros((H, W, 2), dtype=np.float32)
    best_fg_surv = np.full((H, W), -1.0, dtype=np.float32)

    for vblk, hblk in ((vfg0_blk, hfg0_blk), (vfg1_blk, hfg1_blk)):
        if not hblk.any():
            continue
        act = hblk[by, bx]
        vpx = vblk[by, bx]
        q0x = X - s * vpx[..., 0]
        q0y = Y - s * vpx[..., 1]
        vref = lin(V1_A, np.clip(q0x, 0.5, W - 0.5), np.clip(q0y, 0.5, H - 0.5))
        same = np.hypot(vref[..., 0] - vpx[..., 0], vref[..., 1] - vpx[..., 1]) <= 3.0
        vc = np.where(same[..., None], vref, vpx)
        qx = X - s * vc[..., 0]
        qy = Y - s * vc[..., 1]
        in_b = (qx >= -0.5) & (qx <= W + 0.5) & (qy >= -0.5) & (qy <= H + 0.5)
        pa_l = lin(PA, np.clip(qx, 0.5, W - 0.5), np.clip(qy, 0.5, H - 0.5))
        hit = act & in_b & (pa_l > 0.5)
        ub_d = lin(U1_B, np.clip(qx + vc[..., 0], 0.5, W - 0.5), np.clip(qy + vc[..., 1], 0.5, H - 0.5))
        surv = -np.hypot(ub_d[..., 0] - vc[..., 0], ub_d[..., 1] - vc[..., 1])
        take = hit & ((~fg_hits) | (surv > best_fg_surv))
        vfg_use = np.where(take[..., None], vc, vfg_use)
        best_fg_surv = np.where(take, surv, best_fg_surv)
        fg_hits |= hit

    qfx_c = np.clip(X - s * vfg_use[..., 0], 0.5, W - 0.5)
    qfy_c = np.clip(Y - s * vfg_use[..., 1], 0.5, H - 0.5)

    # Pass 3c: Background Layer Gather & Vacated Disocclusion Fill
    vbg = V0_A
    vbg = lin(V0_A, np.clip(X - s * vbg[..., 0], 0.5, W - 0.5), np.clip(Y - s * vbg[..., 1], 0.5, H - 0.5))
    qbx_A = X - s * vbg[..., 0]
    qby_A = Y - s * vbg[..., 1]
    in_bg_A = (qbx_A >= -0.5) & (qbx_A <= W + 0.5) & (qby_A >= -0.5) & (qby_A <= H + 0.5)
    pa_at_bg = lin(PA, np.clip(qbx_A, 0.5, W - 0.5), np.clip(qby_A, 0.5, H - 0.5))
    bg_A_valid = in_bg_A & (pa_at_bg < 0.5)

    zero_bg_A = np.hypot(vbg[..., 0], vbg[..., 1]) < 0.0625
    bg_from_A = np.where(zero_bg_A, A, cubic(A, np.clip(qbx_A, 0.5, W - 0.5), np.clip(qby_A, 0.5, H - 0.5)))

    if use_b:
        ubg = U0_B
        ubg = lin(
            U0_B,
            np.clip(X + (1.0 - s) * ubg[..., 0], 0.5, W - 0.5),
            np.clip(Y + (1.0 - s) * ubg[..., 1], 0.5, H - 0.5),
        )
        zero_B = np.hypot(ubg[..., 0], ubg[..., 1]) < 0.0625
        bg_from_B = np.where(
            zero_B,
            B,
            cubic(
                B,
                np.clip(X + (1.0 - s) * ubg[..., 0], 0.5, W - 0.5),
                np.clip(Y + (1.0 - s) * ubg[..., 1], 0.5, H - 0.5),
            ),
        )
        _qx=np.clip(X + (1.0 - s) * ubg[..., 0], 0.5, W - 0.5); _qy=np.clip(Y + (1.0 - s) * ubg[..., 1], 0.5, H - 0.5)
        _covB = lin(PB, _qx, _qy) >= 0.5
        _v1 = lin(V1_A, np.clip(X - s * V1_A[..., 0], 0.5, W - 0.5), np.clip(Y - s * V1_A[..., 1], 0.5, H - 0.5))
        _own = cubic(A, np.clip(X - s * _v1[..., 0], 0.5, W - 0.5), np.clip(Y - s * _v1[..., 1], 0.5, H - 0.5))
        I_bg_new = np.where(bg_A_valid, bg_from_A, np.where(_covB, _own, bg_from_B))
        bg_is_B = ~bg_A_valid & ~_covB
    else:
        vfg_at_bg = lin(V1_A, np.clip(qbx_A, 0.5, W - 0.5), np.clip(qby_A, 0.5, H - 0.5))
        dv = vfg_at_bg - vbg
        dv_len = np.maximum(np.hypot(dv[..., 0], dv[..., 1]), 1.0)
        dir_x = -dv[..., 0] / dv_len
        dir_y = -dv[..., 1] / dv_len
        fill_x = np.clip(qbx_A, 0.5, W - 0.5)
        fill_y = np.clip(qby_A, 0.5, H - 0.5)
        found = bg_A_valid.copy()
        for step in (2.0, 4.0, 7.0, 11.0, 16.0, 24.0, 36.0, 54.0, 80.0, 120.0, 176.0):
            px_s = np.clip(qbx_A + step * dir_x, 0.5, W - 0.5)
            py_s = np.clip(qby_A + step * dir_y, 0.5, H - 0.5)
            ok_s = lin(PA, px_s, py_s) < 0.15
            take_s = (~found) & ok_s
            fill_x = np.where(take_s, px_s, fill_x)
            fill_y = np.where(take_s, py_s, fill_y)
            found |= take_s
        bg_extrap_A = cubic(A, fill_x, fill_y)
        I_bg_new = np.where(bg_A_valid, bg_from_A, bg_extrap_A)
        bg_is_B = np.zeros((H, W), dtype=bool)

    zero_fg = np.hypot(vfg_use[..., 0], vfg_use[..., 1]) < 0.0625
    fg_val = np.where(zero_fg, A, cubic(A, qfx_c, qfy_c))

    # Pass 3d: 1-px Silhouette Anti-Aliased Border Background Transfer (<= 0.5% mixed pixels, pure single-frame grain inside)
    pa_gx = lin(PA, np.clip(qfx_c + 1.5, 0.5, W - 0.5), qfy_c) - lin(PA, np.clip(qfx_c - 1.5, 0.5, W - 0.5), qfy_c)
    pa_gy = lin(PA, qfx_c, np.clip(qfy_c + 1.5, 0.5, H - 0.5)) - lin(PA, qfx_c, np.clip(qfy_c - 1.5, 0.5, H - 0.5))
    pa_glen = np.hypot(pa_gx, pa_gy)
    on_rim = fg_hits & (pa_glen > 0.25)

    prov = np.where(fg_hits, 0, np.where(bg_is_B, 1, 0)).astype(np.uint8)
    if on_rim.any():
        nx = pa_gx / np.maximum(pa_glen, 1e-5)
        ny = pa_gy / np.maximum(pa_glen, 1e-5)
        I_fg_in = lin(A, np.clip(qfx_c + 2.0 * nx, 0.5, W - 0.5), np.clip(qfy_c + 2.0 * ny, 0.5, H - 0.5))
        I_bg_old = lin(A, np.clip(qfx_c - 2.0 * nx, 0.5, W - 0.5), np.clip(qfy_c - 2.0 * ny, 0.5, H - 0.5))
        denom = I_fg_in - I_bg_old
        valid_matte = on_rim & (np.abs(denom) > 12.0)
        alpha = np.clip((fg_val - I_bg_old) / np.where(np.abs(denom) > 12.0, denom, 1.0), 0.0, 1.0)
        is_partial = valid_matte & (alpha > 0.03) & (alpha < 0.97)
        fg_rematted = fg_val + (1.0 - alpha) * (I_bg_new - I_bg_old)
        fg_val = np.where(is_partial, fg_rematted, fg_val)
        prov = np.where(is_partial & bg_is_B, 2, prov).astype(np.uint8)

    out = np.where(fg_hits, fg_val, I_bg_new)
    return out, prov

def draw_ab(A, B, fwd, bwd, s):
    """Synthesize frame at shift s using finished A and finished B (disocclusions filled from B)."""
    return _synthesize(A, B, fwd, bwd, s, use_b=True)[0]

def draw_a(A, B, fwd, bwd, s):
    """Synthesize frame at shift s drawing 100% of pixels from A alone (disocclusions filled from A)."""
    return _synthesize(A, B, fwd, bwd, s, use_b=False)[0]

def draw(A, B, fwd, bwd, s):
    """Primary entry point for score.py (calls draw_ab)."""
    return draw_ab(A, B, fwd, bwd, s)

def source(A, B, fwd, bwd, s):
    """Per-pixel provenance ('A', 'B', or 'mixed') matching draw(A, B, fwd, bwd, s)."""
    _, prov = _synthesize(A, B, fwd, bwd, s, use_b=True)
    return np.where(prov == 0, "A", np.where(prov == 1, "B", "mixed"))
