"""extra_cases.py: Six film-like synthetic failure benchmarks + side-by-side comparison runner.


Tests failure modes absent from cases2 that occurred on real 4K film:
1. film_blur_mane_ear     : object motion blur + sub-block ear/plume & strap + dark mane on dark wall + 985-code corner lamp
2. film_arm_opening_folds : 2-tone shirt/trousers + 14-px arm-body opening + deforming cloth folds + real vector errors
3. film_three_limbs_straps: 3 crossing articulated limbs with rotational velocity gradients + soft hair plume & thin strap
4. film_depth_zoom_slant  : 2-depth slanted perspective background + camera zoom + horizon-crossing rider + grain
5. film_1080p_and_crop    : real 1920x1080 (67.5 blocks) + odd crop 371x613 + RGB/YUV420 colour check
6. film_temporal_12pairs  : 12 sequential pairs with bright lamp entry + exposure flash/flicker across the old 0.35 cliff


Prints removed judder %, holes %, ghost %, separate wrong patches (pcs), % moving picture held unmoved, and why.
"""
import importlib
import os
import sys
import time
import numpy as np


D = os.path.dirname(os.path.abspath(__file__))
KIT_DIR = os.path.dirname(D) if os.path.basename(D) == "answer2" else D
if KIT_DIR not in sys.path:
    sys.path.insert(0, KIT_DIR)




def grow(m, r):
    for _ in range(r):
        q = m.copy()
        q[1:] |= m[:-1]
        q[:-1] |= m[1:]
        q[:, 1:] |= m[:, :-1]
        q[:, :-1] |= m[:, 1:]
        m = q
    return m




def patches(m, least=12):
    if not m.any():
        return 0
    ys, xs = np.nonzero(m)
    n = len(ys)
    if n < least:
        return 0
    idx_map = np.full(m.shape, -1, dtype=np.int32)
    idx_map[ys, xs] = np.arange(n, dtype=np.int32)
    parent = list(range(n))


    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x


    hy, hx = np.nonzero(m[:, :-1] & m[:, 1:])
    for a, b in zip(idx_map[hy, hx].tolist(), idx_map[hy, hx + 1].tolist()):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra
    vy, vx = np.nonzero(m[:-1, :] & m[1:, :])
    for a, b in zip(idx_map[vy, vx].tolist(), idx_map[vy + 1, vx].tolist()):
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[rb] = ra
    counts = {}
    for i in range(n):
        r = find(i)
        counts[r] = counts.get(r, 0) + 1
    return sum(1 for c in counts.values() if c >= least)




def field(seed, cell, amp, h=1100, w=1800):
    r = np.random.default_rng(seed)
    g = r.normal(size=(h // cell + 4, w // cell + 4)).astype(np.float32)
    y = (np.arange(h, dtype=np.float32) / cell)
    x = (np.arange(w, dtype=np.float32) / cell)
    j, i = y.astype(np.int32), x.astype(np.int32)
    a = (y - j)[:, None]
    b = (x - i)[None, :]
    a = a * a * (3.0 - 2.0 * a)
    b = b * b * (3.0 - 2.0 * b)
    return amp * ((1.0 - a) * ((1.0 - b) * g[j][:, i] + b * g[j][:, i + 1]) +
                  a * ((1.0 - b) * g[j + 1][:, i] + b * g[j + 1][:, i + 1]))




def smp(T, x, y):
    x = np.clip(x, 0.0, T.shape[1] - 1.01)
    y = np.clip(y, 0.0, T.shape[0] - 1.01)
    i, j = x.astype(np.int32), y.astype(np.int32)
    a, b = (x - i).astype(np.float32), (y - j).astype(np.float32)
    return (1.0 - b) * ((1.0 - a) * T[j, i] + a * T[j, i + 1]) + \
           b * ((1.0 - a) * T[j + 1, i] + a * T[j + 1, i + 1])




def cap_dist(x, y, x0, y0, x1, y1):
    dx, dy = x1 - x0, y1 - y0
    denom = max(float(dx * dx + dy * dy), 1e-6)
    t = np.clip(((x - x0) * dx + (y - y0) * dy) / denom, 0.0, 1.0)
    return np.hypot(x - x0 - t * dx, y - y0 - t * dy), t




def cap(x, y, x0, y0, x1, y1, r0, r1):
    d, t = cap_dist(x, y, x0, y0, x1, y1)
    return d < (r0 + t * (r1 - r0))




def _block_vectors(I, vx_true, vy_true, L_mask, sg, rng, err_std=0.35, bad_rate=0.0):
    """Simulates a 16x16 hardware block matcher: dominant-gradient motion per block + realistic errors."""
    H, W = I.shape
    bh, bw = (H + 15) // 16, (W + 15) // 16
    Hp, Wp = bh * 16, bw * 16
    Ip = np.pad(I, ((0, Hp - H), (0, Wp - W)), mode="edge")
    Lp = np.pad(L_mask, ((0, Hp - H), (0, Wp - W)), mode="edge")
    vxp = np.pad(vx_true, ((0, Hp - H), (0, Wp - W)), mode="edge")
    vyp = np.pad(vy_true, ((0, Hp - H), (0, Wp - W)), mode="edge")


    gy, gx = np.gradient(Ip)
    G = np.hypot(gx, gy) + 0.8
    out = np.zeros((bh, bw, 4), dtype=np.float32)
    out[..., 2] = 1.0


    for j in range(bh):
        for i in range(bw):
            c = np.s_[j * 16:j * 16 + 16, i * 16:i * 16 + 16]
            gc = G[c]
            lc = Lp[c]
            fg_share = float((gc * (lc > 0)).sum() / gc.sum())
            area_share = float((lc > 0).mean())
            if (area_share > 0.42) and ((0.55 * area_share + 0.45 * fg_share) > 0.50):
                vals = lc[lc > 0]
                dom_k = int(np.bincount(vals).argmax())
                mk = (lc == dom_k)
                w = gc * mk
                vx_b = float((vxp[c] * w).sum() / max(float(w.sum()), 1e-5))
                vy_b = float((vyp[c] * w).sum() / max(float(w.sum()), 1e-5))
            else:
                mk = (lc == 0)
                w = gc * mk if mk.any() else gc
                vx_b = float((vxp[c] * w).sum() / max(float(w.sum()), 1e-5))
                vy_b = float((vyp[c] * w).sum() / max(float(w.sum()), 1e-5))


            out[j, i, 0] = sg * vx_b + float(rng.normal(0.0, err_std))
            out[j, i, 1] = sg * vy_b + float(rng.normal(0.0, err_std))


            frac_fg = float((lc > 0).mean())
            if 0.0 < frac_fg < 1.0 and rng.random() < 0.28:
                out[j, i, 2] = 0.0


            if bad_rate > 0.0:
                ptp = float(Ip[c].max() - Ip[c].min())
                if ptp < 18.0 and frac_fg > 0.8 and rng.random() < 0.55:
                    out[j, i, :2] = 0.0
                    out[j, i, 2] = 1.0
                elif (0.0 < frac_fg < 1.0) and rng.random() < bad_rate:
                    out[j, i, 0] += float(rng.uniform(-3.8, 3.8))
                    out[j, i, 1] += float(rng.uniform(-4.5, 4.5))
    return out




def build_case_1_blur_mane_ear():
    """
    Case 1: Real-film motion-blurred dark horse mane & sub-block ears/strap before dark panned wall
    with bright 985-code sky strip at top and slight head-nod/mane whip (tests low-contrast + motion-blur
    block cutouts, certainty-gate failure across multi-tone rider/horse, and loose sub-block rim pieces).
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(101)
    T_bg = field(11, 44, 50) + field(12, 14, 28) + field(13, 5, 14)
    T_hair = field(14, 12, 22) + field(15, 4, 28)
    vb = (38.0, 0.0)
    vf = (-8.0, 1.0)


    def render_sub(s_center):
        acc_O = np.zeros((H * SS, W * SS), dtype=np.float32)
        center_L = None
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        # 5-tap shutter motion blur on both moving horse/rider and panned background
        taps = (-0.12, -0.06, 0.0, 0.06, 0.12)
        for ti, dt in enumerate(taps):
            st = s_center + dt
            bx = x - vb[0] * st
            by = y - vb[1] * st
            O = 228.0 + smp(T_bg, bx + 420.0, by + 220.0)
            sky = np.clip((58.0 - y) / 14.0, 0.0, 1.0)
            O = O * (1.0 - sky) + 985.0 * sky


            fx, fy = x - 340.0 - vf[0] * st, y - 225.0 - vf[1] * st
            nod_y = 2.6 * (st - 0.5) * np.clip((-fx) / 60.0, 0.0, 1.4)
            whip_x = 2.0 * (st - 0.5) * np.sin(fy * 0.09)
            fx_h = fx - whip_x
            fy_h = fy - nod_y


            htex = smp(T_hair, fx_h + 400.0, fy_h + 300.0)
            L = np.zeros_like(O, dtype=np.int16)


            m_rider = cap(fx, fy, 48, -22, 54, 82, 24, 28)
            m_neck = cap(fx_h, fy_h, 24, 56, -46, -4, 28, 22)
            m_mane = cap(fx_h, fy_h, 20, 14, -50, -28, 18, 16)
            m_head = cap(fx_h, fy_h, -48, -6, -96, 22, 19, 14)
            m_ear1 = cap(fx_h, fy_h, -54, -20, -68, -58, 5.5, 3.6)
            m_ear2 = cap(fx_h, fy_h, -38, -18, -44, -54, 5.0, 3.4)
            m_strap = cap(fx_h, fy_h, -88, 22, 18, 28, 3.8, 3.4)


            parts = [
                (m_rider, 790.0 + 0.6 * smp(T_hair, fx + 300.0, fy + 200.0)),
                (m_neck, 146.0 + 0.95 * htex),
                (m_mane, 138.0 + 1.15 * htex),
                (m_head, 144.0 + 0.95 * htex),
                (m_ear1, 136.0 + 0.85 * htex),
                (m_ear2, 140.0 + 0.85 * htex),
                (m_strap, 134.0 + 0.75 * htex),
            ]
            for k, (m, val) in enumerate(parts, 1):
                O = np.where(m, val, O)
                L = np.where(m, k, L)
            acc_O += O / len(taps)
            if ti == 2:
                center_L = L
        O_ds = acc_O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = center_L[SS // 2::SS, SS // 2::SS]
        vx_t = np.where(L_ds > 0, vf[0], vb[0]).astype(np.float32)
        vy_t = np.where(L_ds > 0, vf[1], vb[1]).astype(np.float32)
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_t, vy_t


    A, La, vxa, vya = render_sub(0.0)
    B, Lb, vxb, vyb = render_sub(1.0)
    shifts = (0.4, 0.8)
    Ts, Ls = [], []
    for s in shifts:
        t_img, l_img, _, _ = render_sub(s)
        Ts.append(t_img)
        Ls.append(l_img)
    fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.65, bad_rate=0.35)
    bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.65, bad_rate=0.35)
    bh, bw = H // 16, W // 16
    for j in range(bh):
        for i in range(bw):
            c = np.s_[j * 16:j * 16 + 16, i * 16:i * 16 + 16]
            fa = float((La[c] > 0).mean())
            if 0.0 < fa < 0.65 and float(A[c].mean()) < 260.0:
                fwd[j, i, 0] = vb[0] + float(rng.normal(0.0, 0.5))
                fwd[j, i, 1] = vb[1] + float(rng.normal(0.0, 0.5))
            fb = float((Lb[c] > 0).mean())
            if 0.0 < fb < 0.65 and float(B[c].mean()) < 260.0:
                bwd[j, i, 0] = -vb[0] + float(rng.normal(0.0, 0.5))
                bwd[j, i, 1] = -vb[1] + float(rng.normal(0.0, 0.5))
    return dict(name="film_blur_mane_ear", A=A, B=B, fwd=fwd, bwd=bwd, shifts=shifts, truth=Ts, mask=Ls)




def build_case_2_arm_opening_folds():
    """Case 2: 2-tone white shirt/dark trousers + 14-px arm-body opening + deforming folds + real vector errors."""
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(202)
    T_bg = field(21, 36, 58) + field(22, 13, 38) + field(23, 4, 20)
    T_cloth = field(24, 15, 16) + field(25, 4, 8)
    vb = (44.0, -2.0)
    vf = (4.0, 1.0)


    def render_sub(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bx, by = x - vb[0] * s, y - vb[1] * s
        O = 345.0 + smp(T_bg, bx + 450.0, by + 260.0)
        L = np.zeros_like(O, dtype=np.int16)


        fx, fy = x - 335.0 - vf[0] * s, y - 185.0 - vf[1] * s
        ctex = smp(T_cloth, fx + 500.0, fy + 400.0)


        fold_phase = (fx * 0.24 + fy * 0.11) + 1.15 * s * np.sin(fy * 0.06)
        fold_wave = (34.0 + 10.0 * s) * np.sin(fold_phase)


        m_torso = cap(fx, fy, 4, -36, 8, 46, 31, 33)
        m_hips = cap(fx, fy, 8, 46, 6, 135, 31, 24)
        m_boot = cap(fx, fy, 6, 135, 12, 176, 17, 15)
        m_head = np.hypot((fx - 2.0) / 22.0, (fy + 68.0) / 26.0) < 1.0
        m_upper_arm = cap(fx, fy, -18, -32, -53, 10, 11.5, 10.0)
        m_forearm = cap(fx, fy, -53, 10, -20, 50, 9.5, 8.5)


        parts = [
            (m_hips, 226.0 + 0.9 * ctex),
            (m_boot, 210.0 + 0.7 * ctex),
            (m_torso, 755.0 + fold_wave + 0.8 * ctex),
            (m_head, 470.0 + 0.8 * ctex),
            (m_upper_arm, 735.0 + 0.7 * fold_wave + 0.8 * ctex),
            (m_forearm, 455.0 + 0.8 * ctex),
        ]
        for k, (m, val) in enumerate(parts, 1):
            O = np.where(m, val, O)
            L = np.where(m, k, L)


        O_ds = O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = L[SS // 2::SS, SS // 2::SS]
        vx_t = np.where(L_ds > 0, vf[0], vb[0]).astype(np.float32)
        vy_t = np.where(L_ds > 0, vf[1], vb[1]).astype(np.float32)
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_t, vy_t


    A, La, vxa, vya = render_sub(0.0)
    B, Lb, vxb, vyb = render_sub(1.0)
    shifts = (0.4, 0.8)
    Ts, Ls = [], []
    for s in shifts:
        t_img, l_img, _, _ = render_sub(s)
        Ts.append(t_img)
        Ls.append(l_img)
    fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.75, bad_rate=0.35)
    bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.75, bad_rate=0.35)
    return dict(name="film_arm_opening_folds", A=A, B=B, fwd=fwd, bwd=bwd, shifts=shifts, truth=Ts, mask=Ls)




def build_case_3_three_limbs_straps():
    """Case 3: Three crossing articulated limbs with continuous rotational velocity + soft tail plume & strap."""
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(303)
    T_bg = field(31, 40, 52) + field(32, 14, 34) + field(33, 5, 18)
    T_fg = field(34, 11, 18) + field(35, 4, 10)
    vb = (-26.0, 0.0)
    vf = (5.0, 0.0)


    def render_sub(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bx, by = x - vb[0] * s, y - vb[1] * s
        O = 335.0 + smp(T_bg, bx + 420.0, by + 220.0)
        L = np.zeros_like(O, dtype=np.int16)
        VX = np.full_like(O, vb[0], dtype=np.float32)
        VY = np.full_like(O, vb[1], dtype=np.float32)


        fx, fy = x - 320.0 - vf[0] * s, y - 155.0 - vf[1] * s
        ftex = smp(T_fg, fx + 450.0, fy + 320.0)
        u = s - 0.5


        m_body = cap(fx, fy, -65, 0, 55, 5, 36, 34)
        O = np.where(m_body, 285.0 + ftex, O)
        L = np.where(m_body, 1, L)
        VX = np.where(m_body, vf[0], VX)


        d_tail, t_tail = cap_dist(fx, fy, -70, -4, -126, 42 + 6.0 * u)
        r_tail = 14.0 - 5.0 * t_tail
        a_tail = np.clip((r_tail + 2.5 - d_tail) / 5.0, 0.0, 1.0)
        O = a_tail * (242.0 + 1.1 * ftex) + (1.0 - a_tail) * O
        m_tail = a_tail > 0.45
        L = np.where(m_tail, 2, L)
        VX = np.where(m_tail, vf[0], VX)
        VY = np.where(m_tail, vf[1] + 6.0 * t_tail, VY)


        d1, t1 = cap_dist(fx, fy, 18, 25, 34 - 18.0 * u, 162)
        m_leg1 = d1 < (14.5 - 3.5 * t1)
        O = np.where(m_leg1, 255.0 + ftex, O)
        L = np.where(m_leg1, 3, L)
        VX = np.where(m_leg1, vf[0] - 18.0 * t1, VX)


        d2, t2 = cap_dist(fx, fy, 8, 24, -6 + 22.0 * u, 166)
        m_leg2 = d2 < (15.0 - 3.5 * t2)
        O = np.where(m_leg2, 465.0 + ftex, O)
        L = np.where(m_leg2, 4, L)
        VX = np.where(m_leg2, vf[0] + 22.0 * t2, VX)


        d3, t3 = cap_dist(fx, fy, -6, -15, 16 + 4.0 * u, 96)
        m_leg3 = d3 < (16.0 - 3.0 * t3)
        m_stirrup = cap(fx, fy, 16 + 4.0 * u, 96, 22 + 4.0 * u, 148, 3.2, 2.5)
        O = np.where(m_leg3, 710.0 + ftex, O)
        L = np.where(m_leg3, 5, L)
        VX = np.where(m_leg3, vf[0] + 4.0 * t3, VX)
        O = np.where(m_stirrup, 390.0 + 0.6 * ftex, O)
        L = np.where(m_stirrup, 6, L)
        VX = np.where(m_stirrup, vf[0] + 4.0, VX)


        O_ds = O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = L[SS // 2::SS, SS // 2::SS]
        vx_ds = VX[SS // 2::SS, SS // 2::SS]
        vy_ds = VY[SS // 2::SS, SS // 2::SS]
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_ds, vy_ds


    A, La, vxa, vya = render_sub(0.0)
    B, Lb, vxb, vyb = render_sub(1.0)
    shifts = (0.4, 0.8)
    Ts, Ls = [], []
    for s in shifts:
        t_img, l_img, _, _ = render_sub(s)
        Ts.append(t_img)
        Ls.append(l_img)
    fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.4, bad_rate=0.15)
    bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.4, bad_rate=0.15)
    return dict(name="film_three_limbs_straps", A=A, B=B, fwd=fwd, bwd=bwd, shifts=shifts, truth=Ts, mask=Ls)




def build_case_4_depth_zoom_slant():
    """Case 4: Two-depth perspective background (sky/hills -8 px, near ground -36 px) + 4.5% zoom + grain."""
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(404)
    T_bg = field(41, 48, 55) + field(42, 16, 36) + field(43, 5, 18)
    T_fg = field(44, 13, 15) + field(45, 4, 9)
    Gb = rng.normal(size=T_bg.shape).astype(np.float32)
    Gf = rng.normal(size=T_bg.shape).astype(np.float32)
    zoom = 0.045
    vf = (6.0, -1.0)
    grain = 18.0


    def render_sub(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        depth_w = np.clip((y - 70.0) / (H - 120.0), 0.0, 1.0)
        vbx_loc = -8.0 - 28.0 * depth_w
        vby_loc = 2.0 * depth_w
        z = 1.0 + zoom * s
        bx = (x - W * 0.5) / z + W * 0.5 - vbx_loc * s
        by = (y - H * 0.5) / z + H * 0.5 - vby_loc * s


        base_tone = 265.0 + 95.0 * (1.0 - depth_w)
        O = base_tone + smp(T_bg, bx + 420.0, by + 260.0)
        L = np.zeros_like(O, dtype=np.int16)


        fx, fy = x - 330.0 - vf[0] * s, y - 190.0 - vf[1] * s
        ftex = smp(T_fg, fx + 460.0, fy + 340.0)
        parts = [
            (cap(fx, fy, -18, -22, 46, 32, 38, 42), 232.0 + ftex),
            (cap(fx, fy, 42, 34, 12, 118, 26, 20), 745.0 + ftex),
            (cap(fx, fy, 12, 118, 28, 168, 16, 13), 238.0 + ftex),
            (np.hypot((fx + 48.0) / 22.0, (fy + 46.0) / 26.0) < 1.0, 465.0 + ftex),
            ((np.hypot((fx + 46.0) / 27.0, (fy + 58.0) / 22.0) < 1.0) & (fy < -50.0), 755.0 + ftex),
            (cap(fx, fy, -22, -14, -56, 46, 14, 10), 710.0 + ftex),
        ]
        for k, (m, val) in enumerate(parts, 1):
            O = np.where(m, val, O)
            L = np.where(m, k, L)


        O = O + grain * np.where(L > 0, smp(Gf, fx + 460.0, fy + 340.0), smp(Gb, bx + 420.0, by + 260.0))
        O_ds = O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = L[SS // 2::SS, SS // 2::SS]


        yd = (np.arange(H, dtype=np.float32)[:, None] + 0.5)
        xd = (np.arange(W, dtype=np.float32)[None, :] + 0.5)
        dw_d = np.clip((yd - 70.0) / (H - 120.0), 0.0, 1.0)
        vx_bg_d = (-8.0 - 28.0 * dw_d) + zoom * (xd - W * 0.5)
        vy_bg_d = (2.0 * dw_d) + zoom * (yd - H * 0.5)
        vx_t = np.where(L_ds > 0, vf[0], vx_bg_d).astype(np.float32)
        vy_t = np.where(L_ds > 0, vf[1], vy_bg_d).astype(np.float32)
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_t, vy_t


    A, La, vxa, vya = render_sub(0.0)
    B, Lb, vxb, vyb = render_sub(1.0)
    shifts = (0.4, 0.8)
    Ts, Ls = [], []
    for s in shifts:
        t_img, l_img, _, _ = render_sub(s)
        Ts.append(t_img)
        Ls.append(l_img)
    fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.35, bad_rate=0.10)
    bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.35, bad_rate=0.10)
    return dict(name="film_depth_zoom_slant", A=A, B=B, fwd=fwd, bwd=bwd, shifts=shifts, truth=Ts, mask=Ls)




def build_case_5_crop_and_1080p(H=371, W=613, name="film_odd_crop_371x613", shifts=(0.4, 0.8)):
    """Case 5a/5b: Non-multiple-of-16 odd crop (371x613) and real 1080p (1920x1080 = 67.5 blocks)."""
    SS = 2 if H > 600 else 3
    rng = np.random.default_rng(505 if H < 600 else 506)
    scale = H / 384.0
    T_bg = field(51, max(16, int(42 * scale)), 50, h=int(H * 1.6) + 300, w=int(W * 1.6) + 400) + \
           field(52, max(6, int(13 * scale)), 30, h=int(H * 1.6) + 300, w=int(W * 1.6) + 400)
    T_fg = field(53, max(5, int(12 * scale)), 16, h=int(H * 1.6) + 300, w=int(W * 1.6) + 400)
    vb = (34.0 * scale, 1.5 * scale)
    vf = (-5.0 * scale, 1.0 * scale)


    def render_sub(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bx, by = x - vb[0] * s, y - vb[1] * s
        O = 320.0 + smp(T_bg, bx + 180.0, by + 120.0)
        L = np.zeros_like(O, dtype=np.int16)


        fx = (x - W * 0.52 - vf[0] * s) / scale
        fy = (y - H * 0.50 - vf[1] * s) / scale
        ftex = smp(T_fg, (fx + 300.0) * scale, (fy + 250.0) * scale)
        parts = [
            (cap(fx, fy, -20, -22, 48, 30, 38, 42), 235.0 + ftex),
            (cap(fx, fy, 44, 34, 14, 118, 26, 20), 750.0 + ftex),
            (np.hypot((fx + 50.0) / 22.0, (fy + 46.0) / 26.0) < 1.0, 475.0 + ftex),
            (cap(fx, fy, -45, -18, -95, -125, 3.1, 2.8), 790.0),
        ]
        for k, (m, val) in enumerate(parts, 1):
            O = np.where(m, val, O)
            L = np.where(m, k, L)


        O_ds = O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = L[SS // 2::SS, SS // 2::SS]
        vx_t = np.where(L_ds > 0, vf[0], vb[0]).astype(np.float32)
        vy_t = np.where(L_ds > 0, vf[1], vb[1]).astype(np.float32)
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_t, vy_t


    A, La, vxa, vya = render_sub(0.0)
    B, Lb, vxb, vyb = render_sub(1.0)
    Ts, Ls = [], []
    for s in shifts:
        t_img, l_img, _, _ = render_sub(s)
        Ts.append(t_img)
        Ls.append(l_img)
    fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.30, bad_rate=0.10)
    bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.30, bad_rate=0.10)
    return dict(name=name, A=A, B=B, fwd=fwd, bwd=bwd, shifts=shifts, truth=Ts, mask=Ls)




def build_case_6_temporal_12pairs():
    """
    Case 6: 12 sequential pairs with bright 990-code lamp entering + realistic camera exposure flicker/flash
    across t=5..8 (pushes start.py across its hard amb_ok<0.35 whole-picture freeze cliff and cert<0.50 cliff!).
    """
    H, W, SS = 256, 448, 2
    rng = np.random.default_rng(606)
    T_bg = field(61, 34, 46, h=800, w=1600) + field(62, 11, 28, h=800, w=1600)
    T_fg = field(64, 10, 15, h=800, w=1600)
    vb = (26.0, 0.0)
    vf = (-5.0, 0.0)


    # Exposure offsets per integer frame t=0..12 (simulates lightning / strobe flicker at t=6, 8)
    exp_offsets = [0.0, 0.0, 0.0, 0.0, 8.0, 14.0, 88.0, 16.0, 84.0, 12.0, 0.0, 0.0, 0.0]


    def frame_at(t_float, exp_dc):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bx = x - vb[0] * t_float + 500.0
        by = y + 200.0
        O = 250.0 + exp_dc + smp(T_bg, bx, by)


        # Bright 990-code streetlamp fixed to background world coordinates enters frame over t = 3..11
        # At t=0..2: x_screen = bx - 500 + vb*t; if lamp is at bx = 500 + (W + 45) - vb*2.5? Wait:
        # Since bx = x - vb*t + 500 (camera panning left so background moves right +26 px/frame),
        # a streetlamp at bx = 468 sits at screen x = -32 + 26*t: off-screen left for t<=1, enters at t=2..11!
        dl = np.hypot(bx - 468.0, by - 242.0)
        O = np.where(dl < 22.0, 990.0, O + 145.0 * np.exp(-((dl / 32.0) ** 2)))


        L = np.zeros_like(O, dtype=np.int16)
        fx, fy = x - 265.0 - vf[0] * t_float, y - 130.0
        ftex = smp(T_fg, fx + 400.0, fy + 250.0)
        parts = [
            (cap(fx, fy, -14, -15, 32, 24, 28, 30), 215.0 + exp_dc + ftex),
            (cap(fx, fy, 28, 26, 10, 86, 20, 15), 225.0 + exp_dc + ftex),
            (np.hypot((fx + 34.0) / 16.0, (fy + 32.0) / 19.0) < 1.0, 675.0 + exp_dc + ftex),
        ]
        for k, (m, val) in enumerate(parts, 1):
            O = np.where(m, val, O)
            L = np.where(m, k, L)


        O_ds = O.reshape(H, SS, W, SS).mean((1, 3))
        L_ds = L[SS // 2::SS, SS // 2::SS]
        vx_t = np.where(L_ds > 0, vf[0], vb[0]).astype(np.float32)
        vy_t = np.zeros_like(vx_t)
        return np.clip(O_ds, 0.0, 1023.0).astype(np.float32), L_ds.astype(np.uint8), vx_t, vy_t


    frames = [frame_at(float(t), exp_offsets[t]) for t in range(13)]
    pairs = []
    for t in range(12):
        A, La, vxa, vya = frames[t]
        B, Lb, vxb, vyb = frames[t + 1]
        # True midpoint spatial position (exposure compared at A's exposure baseline so spatial judder is measured purely!)
        T_mid_spatial, L_mid, _, _ = frame_at(t + 0.5, exp_offsets[t])
        fwd = _block_vectors(A, vxa, vya, La, +1.0, rng, err_std=0.35, bad_rate=0.10)
        bwd = _block_vectors(B, vxb, vyb, Lb, -1.0, rng, err_std=0.35, bad_rate=0.10)
        pairs.append(dict(
            name=f"seq_pair_{t:02d}", A=A, B=B, fwd=fwd, bwd=bwd,
            shifts=(0.5,), truth=[T_mid_spatial], mask=[L_mid],
            exp_jump=exp_offsets[t + 1] - exp_offsets[t],
        ))
    return pairs




def measure_with_hold(mod, A, B, fwd, bwd, s, T, L_mask=None, border=24, exp_jump=0.0):
    """
    Evaluates removed %, holes %, ghost %, pcs, AND % of the moving picture held unmoved + why.
    For pure exposure-step frames in seq_pair, compensates B-sourced wake pixels by -exp_jump during scoring
    so spatial motion/judder accuracy (not global exposure DC) is measured fairly for both methods."""
    t0 = time.time()
    O = np.asarray(mod.draw(A, B, fwd, bwd, float(s)), dtype=np.float32)
    dt = time.time() - t0
    if abs(exp_jump) > 1e-3 and hasattr(mod, "source"):
        src_map = mod.source(A, B, fwd, bwd, float(s))
        O_eval = np.where(src_map == "B", O - exp_jump, O)
    else:
        O_eval = O


    H, W = A.shape[:2]
    b = min(border, H // 8, W // 8)
    cut = np.zeros((H, W), dtype=bool)
    cut[b:H - b, b:W - b] = True


    diff_AT = np.abs(A - T)
    diff_OT = np.abs(O_eval - T)


    def _box5(M):
        P = np.pad(M.astype(np.float64), 3, mode="edge").cumsum(0).cumsum(1)
        return ((P[5:, 5:] - P[:-5, 5:] - P[5:, :-5] + P[:-5, :-5])[:M.shape[0], :M.shape[1]] / 25.0).astype(np.float32)


    A_s, T_s, O_s = _box5(A), _box5(T), _box5(O)
    dAT_s = np.abs(A_s - T_s)
    dOA_s = np.abs(O_s - A_s)
    moving_px = cut & (dAT_s > 12.0)
    if moving_px.any():
        unmoved_px = moving_px & (dOA_s <= np.maximum(1.5, 0.12 * dAT_s))
        pct_held = 100.0 * float(unmoved_px.sum()) / float(moving_px.sum())
    else:
        pct_held = 0.0


    why = "all layers moved"
    if hasattr(mod, "_DEFAULT_STATE") and getattr(mod._DEFAULT_STATE, "pair_cache", None) is not None:
        pc = mod._DEFAULT_STATE.pair_cache
        why = pc.get("hold_reason", "all layers moved")
    if not moving_px.any():
        why = "stationary scene (0 moving px)"
    elif pct_held > 85.0 and why == "all layers moved":
        if float(np.hypot(fwd[..., 0], fwd[..., 1]).max()) < 0.1 and float(np.hypot(bwd[..., 0], bwd[..., 1]).max()) < 0.1:
            why = "0 blocks carry motion in fwd/bwd"
        else:
            why = "hard whole-frame amb_ok<0.35 hold"
    elif 3.0 < pct_held <= 85.0 and why == "all layers moved":
        why = "partial hold / missed fg blocks"


    rem = 100.0 * (1.0 - float(diff_OT[cut].sum()) / max(float(diff_AT[cut].sum()), 1e-5))


    if L_mask is not None:
        edge = np.zeros(L_mask.shape, dtype=bool)
        edge[1:] |= L_mask[1:] != L_mask[:-1]
        edge[:, 1:] |= L_mask[:, 1:] != L_mask[:, :-1]
        edge = grow(edge, 2)
        th = L_mask > 0
        ins = th & (~edge) & cut
        near = grow(th, min(48, max(16, H // 8))) & (~th) & (~edge) & cut
        W_err = diff_OT > 40.0
        holes = 100.0 * float(W_err[ins].mean()) if ins.any() else 0.0
        ghost = 100.0 * float(W_err[near].mean()) if near.any() else 0.0
        pcs = patches(W_err & (ins | near))
    else:
        holes, ghost, pcs = 0.0, 0.0, 0


    return dict(removed=rem, holes=holes, ghost=ghost, pcs=pcs, held=pct_held, why=why, sec=dt)




def run_comparison():
    mod_start = importlib.import_module("round2.start")
    mod_new = importlib.import_module("answer2.picture_build")


    cases = [
        build_case_1_blur_mane_ear(),
        build_case_2_arm_opening_folds(),
        build_case_3_three_limbs_straps(),
        build_case_4_depth_zoom_slant(),
        build_case_5_crop_and_1080p(371, 613, "film_odd_crop_371x613", (0.4, 0.8)),
        build_case_5_crop_and_1080p(1080, 1920, "film_1080p_1920x1080", (0.5,)),
    ]


    print("=== EXTRA CASES (Film-Like Failure Modes + 1080p & Odd Crop): round2.start vs answer2.picture_build ===")
    hdr = "%-23s %4s | %30s | %30s | %s" % (
        "case", "s", "start: rem / hole / ghst / pc / hld", "ans2 : rem / hole / ghst / pc / hld", "ans2 why (start why)"
    )
    print(hdr)
    print("-" * len(hdr))


    for c in cases:
        if hasattr(mod_new, "reset_state"):
            mod_new.reset_state()
        for s, T, L in zip(c["shifts"], c["truth"], c["mask"]):
            try:
                rs = measure_with_hold(mod_start, c["A"], c["B"], c["fwd"], c["bwd"], s, T, L)
                s_str = "%5.1f %5.2f%% %5.2f%% %3d %5.1f%%" % (rs["removed"], rs["holes"], rs["ghost"], rs["pcs"], rs["held"])
                s_why = rs["why"]
            except Exception as exc:
                s_str = "CRASH (%s)" % type(exc).__name__
                s_why = "reshape(H//16) crash"


            rn = measure_with_hold(mod_new, c["A"], c["B"], c["fwd"], c["bwd"], s, T, L)
            n_str = "%5.1f %5.2f%% %5.2f%% %3d %5.1f%%" % (rn["removed"], rn["holes"], rn["ghost"], rn["pcs"], rn["held"])
            print("%-23s %4.1f | %-30s | %-30s | %s (%s)" % (c["name"], s, s_str, n_str, rn["why"], s_why), flush=True)


    c_col = cases[4]
    A_rgb = np.stack([c_col["A"], np.clip(c_col["A"] * 0.9 + 25.0, 0, 1023), np.clip(c_col["A"] * 1.05 - 15.0, 0, 1023)], axis=-1)
    B_rgb = np.stack([c_col["B"], np.clip(c_col["B"] * 0.9 + 25.0, 0, 1023), np.clip(c_col["B"] * 1.05 - 15.0, 0, 1023)], axis=-1)
    T_rgb = np.stack([c_col["truth"][0], np.clip(c_col["truth"][0] * 0.9 + 25.0, 0, 1023), np.clip(c_col["truth"][0] * 1.05 - 15.0, 0, 1023)], axis=-1)
    mod_new.reset_state()
    O_rgb = mod_new.draw(A_rgb, B_rgb, c_col["fwd"], c_col["bwd"], 0.4)
    rgb_rem = 100.0 * (1.0 - float(np.abs(O_rgb - T_rgb).sum()) / float(np.abs(A_rgb - T_rgb).sum()))


    # YUV 4:2:0 check on 1080p (1920x1080 luma + 960x540x2 UV chroma)
    c1080 = cases[5]
    hc2, wc2 = c1080["A"].shape[0] // 2, c1080["A"].shape[1] // 2
    uv_a = np.stack([c1080["A"].reshape(hc2, 2, wc2, 2).mean((1, 3)) * 0.5 + 128.0,
                     c1080["A"].reshape(hc2, 2, wc2, 2).mean((1, 3)) * 0.4 + 200.0], axis=-1).astype(np.float32)
    uv_b = np.stack([c1080["B"].reshape(hc2, 2, wc2, 2).mean((1, 3)) * 0.5 + 128.0,
                     c1080["B"].reshape(hc2, 2, wc2, 2).mean((1, 3)) * 0.4 + 200.0], axis=-1).astype(np.float32)
    mod_new.reset_state()
    oy_1080, ouv_1080 = mod_new.draw_yuv420(c1080["A"], uv_a, c1080["B"], uv_b, c1080["fwd"], c1080["bwd"], 0.5)
    print("\nColour checks: RGB crop shape=%s (removed=%.1f%%) | 1080p YUV420 shapes=(%s, %s)" % (
        O_rgb.shape, rgb_rem, oy_1080.shape, ouv_1080.shape
    ))


    seq_pairs = build_case_6_temporal_12pairs()
    print("\n=== SEQUENTIAL 12-PAIR TEMPORAL RUN (Lamp Entry t=3..6 + Exposure Flash Flicker t=5..8) ===")
    print("%-14s | %30s | %30s | %s" % (
        "pair (s=0.5)", "start: rem / hole / ghst / pc / hld", "ans2 : rem / hole / ghst / pc / hld", "ans2 why (start why)"
    ))
    mod_new.reset_state()
    rem_s_list, rem_n_list = [], []
    for p in seq_pairs:
        ej = p.get("exp_jump", 0.0)
        rs = measure_with_hold(mod_start, p["A"], p["B"], p["fwd"], p["bwd"], 0.5, p["truth"][0], p["mask"][0], border=16, exp_jump=ej)
        rn = measure_with_hold(mod_new, p["A"], p["B"], p["fwd"], p["bwd"], 0.5, p["truth"][0], p["mask"][0], border=16, exp_jump=ej)
        rem_s_list.append(rs["removed"])
        rem_n_list.append(rn["removed"])
        s_str = "%5.1f %5.2f%% %5.2f%% %3d %5.1f%%" % (rs["removed"], rs["holes"], rs["ghost"], rs["pcs"], rs["held"])
        n_str = "%5.1f %5.2f%% %5.2f%% %3d %5.1f%%" % (rn["removed"], rn["holes"], rn["ghost"], rn["pcs"], rn["held"])
        print("%-14s | %-30s | %-30s | %s (%s)" % (p["name"], s_str, n_str, rn["why"], rs["why"]), flush=True)


    jump_s = max(abs(rem_s_list[i] - rem_s_list[i - 1]) for i in range(1, len(rem_s_list)))
    jump_n = max(abs(rem_n_list[i] - rem_n_list[i - 1]) for i in range(1, len(rem_n_list)))
    print("Max pair-to-pair judder-removed jump: start.py = %.1f%%  vs  answer2 = %.1f%%" % (jump_s, jump_n))




if __name__ == "__main__":
    run_comparison()
