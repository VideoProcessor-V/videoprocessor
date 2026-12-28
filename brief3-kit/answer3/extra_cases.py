"""extra_cases.py: Round 3 Real-Film Failure Benchmarks, YUV 4:2:0 Colour Scorer, & General-Applicability Suite.

Covers all 6 real-film visual faults from Round 3 + Audit Must-Fixes + general player invariants:
1. film_r3_plain_shirt_shade   : Fault 1 -- Plain light shirt w/ moving light/shade + clustered wrong vectors + 2nd rider behind
2. film_r3_dark_rigging_water  : Fault 2 -- Thin 6-9 px DARK slanted rigging w/ gaps over glittering water (breaks half-res v3/v4!)
3. film_r3_soft_ear_muzzle     : Fault 3 -- Motion-blurred mane + sub-block (<12 px) ear + low-contrast muzzle + whipping flag/strap
4. film_r3_opening_rails_water : Fault 4 & 5 -- Double-occluded 16-px arm-body opening over poles + straight rails + dark water
5. film_r3_edge_enter_leave    : Fault 6 -- Fast-moving figures actively entering & leaving left/right picture edges (b=4 border score)
6. film_r3_pure_pan_zoom_bg    : General scene -- Pure camera pan+zoom with zero foreground objects (verifies 0 false-FG artifacts)
7. film_odd_crop_371x613       : General geometry -- Odd non-multiple-of-16 crop (371x613) + 3D RGB colour warp
8. film_1080p_1920x1080        : General resolution -- Full HD 1920x1080 (67.5 vertical blocks) + YUV 4:2:0 colour
9. draw_yuv420 colour suite    : UV MAE, UV judder removed %, and share of UV samples clearly worse than unmoved (v3 vs v4 vs answer3)
10. Audit & Player Invariants  : Forced g=0.6 damping (s=0.5 & s=1.0), 12-pair flash/lamp temporal run, 2-stream + seek isolation,
                                 [0, 1] float scale invariance, and empirically instrumented 50%-halo 4K hardware read counter.
"""
import importlib
import os
import sys
import time
import numpy as np

D = os.path.dirname(os.path.abspath(__file__))
KIT_DIR = os.path.dirname(D) if os.path.basename(D) in ("answer2", "answer3") else D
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

def field(seed, cell, amp, h=1250, w=2100):
    r = np.random.default_rng(seed)
    g = r.normal(size=(h // cell + 4, w // cell + 4)).astype(np.float32)
    y = np.arange(h, dtype=np.float32) / cell
    x = np.arange(w, dtype=np.float32) / cell
    j, i = y.astype(np.int32), x.astype(np.int32)
    a = (y - j)[:, None]
    b = (x - i)[None, :]
    a = a * a * (3.0 - 2.0 * a)
    b = b * b * (3.0 - 2.0 * b)
    return amp * (
        (1.0 - a) * ((1.0 - b) * g[j][:, i] + b * g[j][:, i + 1])
        + a * ((1.0 - b) * g[j + 1][:, i] + b * g[j + 1][:, i + 1])
    )

def smp(T, x, y):
    x = np.clip(x, 0.0, T.shape[1] - 1.01)
    y = np.clip(y, 0.0, T.shape[0] - 1.01)
    i, j = x.astype(np.int32), y.astype(np.int32)
    a, b = (x - i).astype(np.float32), (y - j).astype(np.float32)
    return (1.0 - b) * ((1.0 - a) * T[j, i] + a * T[j, i + 1]) + \
           b * ((1.0 - a) * T[j + 1, i] + a * T[j + 1, i + 1])

def cap(x, y, x0, y0, x1, y1, r0, r1):
    dx, dy = x1 - x0, y1 - y0
    denom = max(float(dx * dx + dy * dy), 1e-6)
    t = np.clip(((x - x0) * dx + (y - y0) * dy) / denom, 0.0, 1.0)
    return np.hypot(x - x0 - t * dx, y - y0 - t * dy) < (r0 + t * (r1 - r0))

def smear_h(T, n):
    if n < 2:
        return T
    c = np.cumsum(np.pad(T, ((0, 0), (n, 0)), mode="edge"), axis=1)
    return ((c[:, n:] - c[:, :-n]) / float(n)).astype(np.float32)

def grad_block_matcher(I, vx_true, vy_true, L_mask, sg, rng, err_std=0.25, lost_rim=0.18):
    """Realistic 16x16 hardware SAD/gradient block matcher (dominant-gradient layer wins per block)."""
    H, W = I.shape
    bh, bw = (H + 15) // 16, (W + 15) // 16
    Hp, Wp = bh * 16, bw * 16
    Ip = np.pad(I, ((0, Hp - H), (0, Wp - W)), mode="edge")
    Lp = np.pad(L_mask, ((0, Hp - H), (0, Wp - W)), mode="edge")
    vxp = np.pad(vx_true, ((0, Hp - H), (0, Wp - W)), mode="edge")
    vyp = np.pad(vy_true, ((0, Hp - H), (0, Wp - W)), mode="edge")

    gy, gx = np.gradient(Ip)
    G = np.hypot(gx, gy) + 0.4
    out = np.zeros((bh, bw, 4), dtype=np.float32)
    out[..., 2] = 1.0
    for j in range(bh):
        for i in range(bw):
            c = np.s_[j * 16:j * 16 + 16, i * 16:i * 16 + 16]
            gc, lc = G[c], Lp[c]
            fg_g = float((gc * (lc > 0)).sum())
            if fg_g > 0.46 * float(gc.sum()):
                vals = lc[lc > 0]
                dom_k = int(np.bincount(vals).argmax())
                w = gc * (lc == dom_k)
            else:
                mk = (lc == 0)
                w = gc * mk if mk.any() else gc
            w_s = max(float(w.sum()), 1e-5)
            vx_b = float((vxp[c] * w).sum() / w_s)
            vy_b = float((vyp[c] * w).sum() / w_s)
            out[j, i, 0] = sg * vx_b + float(rng.normal(0.0, err_std))
            out[j, i, 1] = sg * vy_b + float(rng.normal(0.0, err_std))
            frac_fg = float((lc > 0).mean())
            if 0.0 < frac_fg < 1.0 and rng.random() < lost_rim:
                out[j, i, 2] = 0.0
    return out

def _rgb_to_yuv420(R, G, B_ch):
    """Converts 10-bit RGB (H, W) arrays to 10-bit Y (H, W) and 4:2:0 UV (H//2, W//2, 2)."""
    Y = (0.2126 * R + 0.7152 * G + 0.0722 * B_ch).astype(np.float32)
    U = (512.0 + 0.5389 * (B_ch - Y)).astype(np.float32)
    V = (512.0 + 0.6350 * (R - Y)).astype(np.float32)
    uh, uw = Y.shape[0] // 2, Y.shape[1] // 2
    U_h = U[:uh * 2, :uw * 2].reshape(uh, 2, uw, 2).mean((1, 3))
    V_h = V[:uh * 2, :uw * 2].reshape(uh, 2, uw, 2).mean((1, 3))
    return np.clip(Y, 0.0, 1023.0), np.clip(np.stack([U_h, V_h], axis=-1), 0.0, 1023.0)

def build_r3_case1_plain_shirt_shade():
    """
    Fault 1: Light, almost textureless plain shirt before busy trees & white fences, with moving
    dappled light/shade across the shirt, clustered interior vector errors, and a 2nd rider close behind.
    Reproduces real film Cut-out 2 where v3/v4 develop 2.8x more shirt holes than v2_ours (1.84% vs 0.66%).
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(77)
    T = field(41, 28, 70, 900, 1500) + field(42, 7, 60, 900, 1500) + field(43, 3, 30, 900, 1500)
    r = np.random.default_rng(41)
    for _ in range(28):
        y = int(r.integers(0, 860))
        x = int(r.integers(0, 1220))
        T[y:y + int(r.integers(3, 9)), x:x + int(r.integers(60, 260))] += 110.0 * r.choice([-1.6, 1.9])
    for _ in range(22):
        x = int(r.integers(0, 1460))
        T[:, x:x + int(r.integers(4, 18))] += 110.0 * r.choice([-1.4, 1.7])
    T1 = smear_h(T, 9)

    vb = (54.0, 0.0)
    figs = [
        (392.0, 180.0, (2.0, 1.5), 710.0, 845.0, 540.0, 6.0, 0.95, (790.0, 740.0, 280.0)),
        (315.0, 188.0, (3.0, 2.0), 730.0, 860.0, 560.0, 8.0, 1.00, (860.0, 850.0, 830.0)),
    ]

    def pic(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bg_l = 470.0 + smp(T1, x - vb[0] * s + 400.0, y - vb[1] * s + 250.0)
        R = np.clip(bg_l * 0.80, 64, 960)
        G = np.clip(bg_l * 1.12, 64, 960)
        Bc = np.clip(bg_l * 0.72, 64, 960)
        L = np.zeros(bg_l.shape, dtype=np.int16)
        vxt = np.full_like(bg_l, vb[0])
        vyt = np.full_like(bg_l, vb[1])
        for n, (x0, y0, v, lo, hi, mid, sw, sc, tint) in enumerate(figs):
            fx, fy = (x - x0 - v[0] * s) / sc, (y - y0 - v[1] * s) / sc
            sh = 34.0 * np.sin((x - 0.2 * vb[0] * s) / 13.0) * np.cos((y + 8.0 * s) / 15.0)
            parts = [
                (cap(fx, fy, -30, 70, -55 + sw * (s - 0.5), 150, 17, 12), mid * 0.8, (0.9, 0.7, 0.6)),
                (cap(fx, fy, -20, -20, 60, 30, 46, 50), hi + sh, (tint[0] / hi, tint[1] / hi, tint[2] / hi)),
                (cap(fx, fy, 60, 40, 10, 95, 30, 24), lo, (0.45, 0.55, 0.95)),
                (cap(fx, fy, 10, 95, 45, 150, 20, 14), lo * 0.95, (0.45, 0.55, 0.95)),
                (np.hypot((fx + 70) / 24.0, (fy + 48) / 28.0) < 1.0, mid, (1.18, 0.92, 0.74)),
                (cap(fx, fy, -25, -15, -55, 45, 16, 12), hi * 0.96 + sh, (tint[0] / hi, tint[1] / hi, tint[2] / hi)),
            ]
            for k, (m, val, rgb_mul) in enumerate(parts, 1):
                R = np.where(m, np.clip(val * rgb_mul[0], 64, 960), R)
                G = np.where(m, np.clip(val * rgb_mul[1], 64, 960), G)
                Bc = np.where(m, np.clip(val * rgb_mul[2], 64, 960), Bc)
                L = np.where(m, k + 16 * n, L)
                vxt = np.where(m, v[0], vxt)
                vyt = np.where(m, v[1], vyt)
        q = lambda Z: Z.reshape(H, SS, W, SS).mean((1, 3)).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(q(R), q(G), q(Bc))
        return Y_f, UV_f, L[1::SS, 1::SS], vxt[1::SS, 1::SS], vyt[1::SS, 1::SS]

    YA, UVA, La, vxa, vya = pic(0.0)
    YB, UVB, Lb, vxb, vyb = pic(1.0)
    shifts = (0.4, 0.8)
    snaps = [pic(s) for s in shifts]

    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng, lost_rim=0.10)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng, lost_rim=0.10)
    # Clustered interior block errors on plain textureless shirt (blocks 18..23 x 9..13 latch onto vb)
    for j in range(9, 14):
        for i in range(18, 24):
            c = np.s_[j * 16:j * 16 + 16, i * 16:i * 16 + 16]
            if ((La[c] == 18) | (La[c] == 2)).mean() > 0.65:
                fwd[j, i, :2] = [vb[0], vb[1]]
            if ((Lb[c] == 18) | (Lb[c] == 2)).mean() > 0.65:
                bwd[j, i, :2] = [-vb[0], -vb[1]]

    return dict(
        name="film_r3_plain_shirt_shade", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=False,
    )

def build_r3_case2_dark_rigging_water():
    """
    Fault 2: Thin 6-8 px DARK slanted rigging with shackle gaps over glittering chopping water & overcast sky.
    Reproduces real film Cut-out 3: whole in v1/v2 (0% upper rigging cut), 98.8% cut in half-size v3/v4!
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(902)
    vb = (24.0, 0.0)
    vf = (-10.0, 0.0)

    def render(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        wx, wy = x - vb[0] * s + 300.0, y - vb[1] * s + 150.0

        sky = 295.0 + 10.0 * np.sin(wx * 0.03)
        ripples = 55.0 * np.sin(wx * 0.95 + 1.4 * s) * np.cos(wy * 1.05 - 1.2 * s) + 35.0 * np.sin((wx - wy) * 1.3 + 2.0 * s)
        glint = 480.0 * (np.maximum(0.0, np.sin(wx * 0.52 + 2.3 * s) * np.cos(wy * 0.61 - 1.8 * s) - 0.35) / 0.65) ** 2
        water = 330.0 + ripples + glint
        horizon = 1.0 / (1.0 + np.exp(-(y - 142.0) / 3.0))
        bg = (1.0 - horizon) * sky + horizon * water

        R = np.clip(bg * (0.82 * (1.0 - horizon) + 0.62 * horizon), 40, 985)
        G = np.clip(bg * (0.98 * (1.0 - horizon) + 1.05 * horizon), 40, 985)
        Bc = np.clip(bg * (1.28 * (1.0 - horizon) + 1.38 * horizon), 40, 985)
        L = np.zeros_like(bg, dtype=np.int16)
        vxt = np.full_like(bg, vb[0])
        vyt = np.full_like(bg, vb[1])

        fx, fy = x - vf[0] * s, y - vf[1] * s
        hull = (fy > 332.0) & (np.abs(fx - 310.0) < 120.0)
        R = np.where(hull, 240.0, R)
        G = np.where(hull, 125.0, G)
        Bc = np.where(hull, 95.0, Bc)
        L = np.where(hull, 1, L)
        vxt = np.where(hull, vf[0], vxt)
        vyt = np.where(hull, vf[1], vyt)

        cables = [
            (230.0, 20.0, 205.0, 332.0, 3.0),  # 6.0 px dark cable
            (305.0, 18.0, 312.0, 332.0, 3.8),  # 7.6 px dark stay
            (378.0, 20.0, 410.0, 332.0, 3.3),  # 6.6 px dark cable
        ]
        for k, (x0, y0, x1, y1, rad) in enumerate(cables, 2):
            dx, dy = x1 - x0, y1 - y0
            t = np.clip(((fx - x0) * dx + (fy - y0) * dy) / (dx * dx + dy * dy), 0.0, 1.0)
            d = np.hypot(fx - x0 - t * dx, fy - y0 - t * dy)
            along = t * np.hypot(dx, dy)
            gap = ((along % 56.0) > 48.0) & (t > 0.08) & (t < 0.90)
            m = (d < rad) & (~gap)
            rl = 175.0 + 16.0 * np.sin(along * 0.15)
            R = np.where(m, rl * 1.05, R)
            G = np.where(m, rl * 0.98, G)
            Bc = np.where(m, rl * 0.90, Bc)
            L = np.where(m, k, L)
            vxt = np.where(m, vf[0], vxt)
            vyt = np.where(m, vf[1], vyt)

        q = lambda Z: Z.reshape(H, SS, W, SS).mean((1, 3)).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(q(R), q(G), q(Bc))
        return Y_f, UV_f, L[1::SS, 1::SS], vxt[1::SS, 1::SS], vyt[1::SS, 1::SS]

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    shifts = (0.4, 0.8)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng, err_std=0.2, lost_rim=0.0)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng, err_std=0.2, lost_rim=0.0)
    return dict(
        name="film_r3_dark_rigging_water", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=True,
    )

def build_r3_case3_soft_ear_muzzle():
    """
    Fault 3: Soft motion-blurred mane + sub-block (<11 px) horse ear + low-contrast muzzle + goggles/flag rim.
    Sub-block ear/flag blocks (<45% block area) carry background motion V0, producing BOTH left-behind ear holes
    and opposite-side ghost ears unless sub-block halo + bidirectional explain() rules work together.
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(103)
    T_bg = smear_h(field(11, 36, 65, 900, 1500) + field(12, 10, 48, 900, 1500) + field(13, 4, 24, 900, 1500), 7)
    T_hair = field(14, 10, 20, 900, 1500) + field(15, 4, 24, 900, 1500)
    vb = (46.0, 0.0)
    vf = (-9.0, 1.0)

    def render(s_center):
        acc_R = np.zeros((H * SS, W * SS), dtype=np.float32)
        acc_G = np.zeros_like(acc_R)
        acc_B = np.zeros_like(acc_R)
        center_L = None
        vxt_c, vyt_c = None, None
        for tap_i, ds in enumerate((-0.05, 0.0, 0.05)):
            s = s_center + ds
            yy, xx = np.mgrid[0:H * SS, 0:W * SS]
            x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
            bg = 310.0 + smp(T_bg, x - vb[0] * s + 420.0, y - vb[1] * s + 220.0)
            R = np.clip(bg * 0.92, 48, 960)
            G = np.clip(bg * 1.06, 48, 960)
            Bc = np.clip(bg * 0.88, 48, 960)
            L = np.zeros_like(bg, dtype=np.int16)
            vxt = np.full_like(bg, vb[0])
            vyt = np.full_like(bg, vb[1])

            fx, fy = x - 310.0 - vf[0] * s, y - 210.0 - vf[1] * s
            th = smp(T_hair, np.clip(fx + 400.0, 0, 1480), np.clip(fy + 400.0, 0, 880))

            neck = cap(fx, fy, -15, 45, 25, -25, 40, 32)
            head = cap(fx, fy, 25, -30, 72, -5, 26, 18)
            muzzle = cap(fx, fy, 70, -5, 98, 10, 16, 12)
            mane = cap(fx, fy, -34, 32, 12, -42, 22, 17) & (~neck)
            ear1 = cap(fx, fy, 20, -48, 25, -75, 5.2, 3.2)   # <11 px sub-block ear!
            ear2 = cap(fx, fy, 33, -45, 41, -70, 4.8, 3.0)   # 2nd sub-block ear!
            rider_t = cap(fx, fy, -55, -10, -30, 65, 34, 38)
            helmet = np.hypot((fx + 48.0) / 20.0, (fy + 48.0) / 22.0) < 1.0
            goggle = (np.hypot((fx + 35.0) / 9.0, (fy + 45.0) / 6.0) < 1.0)
            flag = (fx >= -112.0) & (fx <= -72.0) & (np.abs(fy + 22.0 - 4.0 * np.sin((fx + 90) * 0.2 + 2.5 * s)) < 6.5)

            parts = [
                (mane, 225.0 + 0.9 * th, (0.85, 0.72, 0.58)),
                (rider_t, 690.0 + 0.3 * th, (0.28, 0.78, 1.35)),
                (neck, 345.0 + 0.4 * th, (1.18, 0.92, 0.68)),
                (head, 355.0 + 0.4 * th, (1.18, 0.92, 0.68)),
                (muzzle, 285.0 + 0.3 * th, (1.05, 0.95, 0.88)),  # low contrast vs ~310 bg!
                (ear1, 560.0, (1.20, 0.92, 0.72)),
                (ear2, 210.0, (1.10, 0.88, 0.68)),
                (helmet, 480.0, (1.35, 0.55, 0.45)),
                (goggle, 835.0, (0.85, 1.05, 1.25)),
                (flag, 610.0, (1.45, 0.42, 0.36)),
            ]
            for k, (m, val, rgb_m) in enumerate(parts, 1):
                R = np.where(m, np.clip(val * rgb_m[0], 48, 960), R)
                G = np.where(m, np.clip(val * rgb_m[1], 48, 960), G)
                Bc = np.where(m, np.clip(val * rgb_m[2], 48, 960), Bc)
                L = np.where(m, k, L)
                vxt = np.where(m, vf[0], vxt)
                vyt = np.where(m, vf[1], vyt)

            acc_R += R / 3.0
            acc_G += G / 3.0
            acc_B += Bc / 3.0
            if tap_i == 1:
                center_L = L[1::SS, 1::SS]
                vxt_c = vxt[1::SS, 1::SS]
                vyt_c = vyt[1::SS, 1::SS]
        q = lambda Z: Z.reshape(H, SS, W, SS).mean((1, 3)).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(q(acc_R), q(acc_G), q(acc_B))
        return Y_f, UV_f, center_L, vxt_c, vyt_c

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    shifts = (0.4, 0.8)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    # Sub-block boundary blocks (<45% fg area, such as <11 px ears & flag tips) carry background V0 as on real film
    for j in range(H // 16):
        for i in range(W // 16):
            c = np.s_[j * 16:j * 16 + 16, i * 16:i * 16 + 16]
            if 0.0 < (La[c] > 0).mean() < 0.45:
                fwd[j, i, :2] = [vb[0], vb[1]]
            if 0.0 < (Lb[c] > 0).mean() < 0.45:
                bwd[j, i, :2] = [-vb[0], -vb[1]]

    return dict(
        name="film_r3_soft_ear_muzzle", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=True,
    )

def build_r3_case4_opening_rails_water():
    """
    Faults 4 & 5 + Colour: Rider with double-occluded 16-px arm-body opening over textured vertical poles,
    two straight horizontal white fence rails (with 1D aperture tangential block-vector slip!), and dark
    glittering water below; vividly coloured red jersey, blue trousers, green hedge, blue water.
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(104)
    T_wall = field(61, 24, 48, 900, 1500) + field(62, 6, 32, 900, 1500)
    vb = (32.0, 0.0)
    vf = (-18.0, 0.0)  # relative motion 50 px: torso in A & extended arm in B double-occlude the 16-px arm-body gap!

    def render(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        wx, wy = x - vb[0] * s + 360.0, y - vb[1] * s + 180.0

        wall = 380.0 + smp(T_wall, wx, wy)
        # Vertical wooden poles every 40 px behind the rider's arm-body opening
        in_pole = ((wx % 40.0) < 9.5) & (y < 268.0)
        wall = np.where(in_pole, 635.0 + 25.0 * np.sin(wy * 0.25), wall)
        # Two straight horizontal white fence rails (moving rigidly with background wx, wy!)
        in_rail = ((np.abs(y - 108.0) < 4.5) | (np.abs(y - 232.0) < 4.5))
        wall = np.where(in_rail, 835.0, wall)

        # Lower dark water (y >= 268) with twinkling specular glints
        glint = 490.0 * (np.maximum(0.0, np.sin(wx * 0.44 + 2.4 * s) * np.cos(wy * 0.49 - 2.0 * s) - 0.56) / 0.44) ** 2
        water = 195.0 + 18.0 * np.sin(wx * 0.35) + glint
        is_water = y >= 268.0
        bg = np.where(is_water, water, wall)

        R = np.where(is_water, bg * 0.65, np.where(in_rail, 845.0, np.where(in_pole, bg * 1.15, bg * 0.72)))
        G = np.where(is_water, bg * 0.95, np.where(in_rail, 840.0, np.where(in_pole, bg * 0.96, bg * 1.24)))
        Bc = np.where(is_water, bg * 1.48, np.where(in_rail, 825.0, np.where(in_pole, bg * 0.68, bg * 0.66)))

        L = np.zeros_like(bg, dtype=np.int16)
        vxt = np.full_like(bg, vb[0])
        vyt = np.full_like(bg, vb[1])

        fx, fy = x - 335.0 - vf[0] * s, y - 172.0 - vf[1] * s
        torso = cap(fx, fy, 0.0, -34.0, 4.0, 42.0, 22.0, 23.0)
        # Extended arm separated from torso by a 15-px wide vertical opening (fx in -37..-22 is OPEN!)
        arm = cap(fx, fy, -46.0, -28.0, -48.0, 34.0, 9.5, 8.5)
        shoulder = cap(fx, fy, -45.0, -30.0, -4.0, -34.0, 9.0, 11.0)
        hip_leg = cap(fx, fy, 2.0, 42.0, -8.0, 128.0, 21.0, 14.0)
        head = np.hypot(fx / 16.0, (fy + 56.0) / 19.0) < 1.0

        parts = [
            (torso | shoulder | arm, 520.0, (1.62, 0.52, 0.42)),   # vivid red jersey & sleeve
            (hip_leg, 330.0, (0.48, 0.72, 1.65)),                  # vivid blue trousers
            (head, 590.0, (1.24, 0.94, 0.76)),                     # warm skin tone
        ]
        for k, (m, val, rgb_m) in enumerate(parts, 1):
            R = np.where(m, np.clip(val * rgb_m[0], 40, 980), R)
            G = np.where(m, np.clip(val * rgb_m[1], 40, 980), G)
            Bc = np.where(m, np.clip(val * rgb_m[2], 40, 980), Bc)
            L = np.where(m, k, L)
            vxt = np.where(m, vf[0], vxt)
            vyt = np.where(m, vf[1], vyt)

        q = lambda Z: Z.reshape(H, SS, W, SS).mean((1, 3)).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(q(R), q(G), q(Bc))
        return Y_f, UV_f, L[1::SS, 1::SS], vxt[1::SS, 1::SS], vyt[1::SS, 1::SS]

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    shifts = (0.4, 0.8)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    # Inject realistic 1D aperture tangential slip along the straight horizontal rails (blocks far from rider!)
    for j in (108 // 16, 232 // 16):
        for i in (4, 8, 12, 28, 33, 36):
            fwd[j, i, 0] = 6.0   # aperture slip along horizontal rail!
            bwd[j, i, 0] = -6.2
    return dict(
        name="film_r3_opening_rails_water", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=False,
    )

def build_r3_case5_edge_enter_leave():
    """
    Fault 6: Fast-moving riders actively entering & leaving both left and right picture borders during a 52-px pan.
    Scored with border=4 so full border clipping/rescue is measured directly (v3/v4 suffer 16.0% border holes at s=0.8!).
    """
    H, W, SS = 384, 640, 3
    rng = np.random.default_rng(105)
    T_bg = smear_h(field(71, 30, 75, 900, 1600) + field(72, 8, 55, 900, 1600), 8)
    vb = (52.0, 0.0)
    # 4 figures crossing borders: leaving left, entering left, leaving right, entering right
    riders = [
        (22.0, 110.0, (-26.0, 1.0), 760.0, (1.25, 0.72, 0.52)),   # leaving left border
        (-14.0, 275.0, (28.0, -1.0), 710.0, (0.55, 1.15, 1.32)),  # entering left border (mostly off-screen in A!)
        (618.0, 112.0, (26.0, 1.0), 260.0, (0.65, 0.85, 1.45)),   # leaving right border
        (654.0, 278.0, (-30.0, -1.0), 790.0, (1.35, 0.95, 0.45)), # entering right border (off-screen in A!)
    ]

    def render(s):
        yy, xx = np.mgrid[0:H * SS, 0:W * SS]
        x, y = (xx + 0.5) / SS, (yy + 0.5) / SS
        bg = 440.0 + smp(T_bg, x - vb[0] * s + 460.0, y - vb[1] * s + 200.0)
        R = np.clip(bg * 0.86, 50, 960)
        G = np.clip(bg * 1.10, 50, 960)
        Bc = np.clip(bg * 0.80, 50, 960)
        L = np.zeros_like(bg, dtype=np.int16)
        vxt = np.full_like(bg, vb[0])
        vyt = np.full_like(bg, vb[1])
        for n, (x0, y0, v, val, rgb_m) in enumerate(riders, 1):
            fx, fy = x - x0 - v[0] * s, y - y0 - v[1] * s
            body = cap(fx, fy, -8.0, -24.0, 8.0, 38.0, 26.0, 24.0)
            head = np.hypot(fx / 16.0, (fy + 46.0) / 18.0) < 1.0
            legs = cap(fx, fy, 4.0, 38.0, -6.0, 92.0, 17.0, 12.0)
            m = body | head | legs
            tex = 18.0 * np.sin(fx * 0.25) * np.cos(fy * 0.22)
            R = np.where(m, np.clip((val + tex) * rgb_m[0], 50, 960), R)
            G = np.where(m, np.clip((val + tex) * rgb_m[1], 50, 960), G)
            Bc = np.where(m, np.clip((val + tex) * rgb_m[2], 50, 960), Bc)
            L = np.where(m, n, L)
            vxt = np.where(m, v[0], vxt)
            vyt = np.where(m, v[1], vyt)
        q = lambda Z: Z.reshape(H, SS, W, SS).mean((1, 3)).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(q(R), q(G), q(Bc))
        return Y_f, UV_f, L[1::SS, 1::SS], vxt[1::SS, 1::SS], vyt[1::SS, 1::SS]

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    shifts = (0.4, 0.8)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    return dict(
        name="film_r3_edge_enter_leave", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=4, eval_thin=False,
    )

def build_r3_case6_pure_pan_zoom_bg():
    """General scene check: pure camera pan + zoom over rich architectural/natural texture with ZERO foreground objects."""
    H, W = 384, 640
    rng = np.random.default_rng(106)
    T_bg = 460.0 + field(81, 32, 95, 900, 1500) + field(82, 8, 60, 900, 1500) + field(83, 3, 28, 900, 1500)

    def render(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        cx, cy = W * 0.5, H * 0.5
        z_scale = 1.0 - 0.045 * s
        wx = (xx - cx) * z_scale + cx - 22.0 * s + 300.0
        wy = (yy - cy) * z_scale + cy - 6.0 * s + 200.0
        bg = np.clip(smp(T_bg, wx, wy), 50, 970).astype(np.float32)
        vxt = 22.0 + 0.045 * (xx - cx)
        vyt = 6.0 + 0.045 * (yy - cy)
        Y_f, UV_f = _rgb_to_yuv420(bg * 1.05, bg * 0.98, bg * 0.90)
        return Y_f, UV_f, np.zeros((H, W), dtype=np.int16), vxt, vyt

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    shifts = (0.5,)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    return dict(
        name="film_r3_pure_pan_zoom_bg", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=False,
    )

def build_crop_or_1080p(H, W, name, shifts):
    """Arbitrary non-multiple-of-16 odd crop (371x613) and 1080p (1920x1080 = 67.5 blocks)."""
    rng = np.random.default_rng(107 + H)
    T_bg = 410.0 + field(91, 36, 85, H + 300, W + 400) + field(92, 9, 50, H + 300, W + 400)
    vb = (24.0, 0.0)
    vf = (-12.0, 2.0)

    def render(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bg = smp(T_bg, xx - vb[0] * s + 120.0, yy - vb[1] * s + 90.0)
        sc = min(H, W) / 384.0
        fx = (xx - W * 0.52 - vf[0] * s) / sc
        fy = (yy - H * 0.52 - vf[1] * s) / sc
        m1 = cap(fx, fy, -18, -30, 18, 45, 36, 34)
        m2 = np.hypot(fx / 22.0, (fy + 56.0) / 24.0) < 1.0
        m = m1 | m2
        R = np.where(m, 790.0, bg * 0.85)
        G = np.where(m, 520.0, bg * 1.08)
        Bc = np.where(m, 340.0, bg * 0.80)
        L = np.where(m, 1, 0).astype(np.int16)
        vxt = np.where(m, vf[0], vb[0]).astype(np.float32)
        vyt = np.where(m, vf[1], vb[1]).astype(np.float32)
        Y_f, UV_f = _rgb_to_yuv420(np.clip(R, 40, 980), np.clip(G, 40, 980), np.clip(Bc, 40, 980))
        return Y_f, UV_f, L, vxt, vyt

    YA, UVA, La, vxa, vya = render(0.0)
    YB, UVB, Lb, vxb, vyb = render(1.0)
    snaps = [render(s) for s in shifts]
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    return dict(
        name=name, A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=24, eval_thin=False,
    )


def build_r3_case7_articulated_limb_zoom():
    """
    General Tearing Case 7: Expanding torso zoom (div(v1) > 0) + fast opposite-shearing swinging arm & leg
    over high-contrast multi-scale background. Tests velocity-divergence seam cracks & articulated limb shear!
    """
    H, W = 256, 384
    rng = np.random.default_rng(7707)
    T_bg = 460.0 + field(701, 22, 110, 560, 800) + field(702, 5, 75, 560, 800)
    T_cloth = field(703, 7, 55, 400, 400) + field(704, 3, 30, 400, 400)
    vb = (16.0, 0.0)
    v_torso = (-6.0, 1.0)
    z_rate = 0.09
    v_arm = (-22.0, -4.0)
    v_leg = (12.0, 3.0)

    def snap(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bx = xx - vb[0] * s + 150.0
        by = yy - vb[1] * s + 90.0
        stripes = 85.0 * np.sin(bx * (2.0 * np.pi / 26.0))
        bg = np.clip(smp(T_bg, bx, by) + stripes, 60.0, 940.0)

        cx_t, cy_t = 196.0 + v_torso[0] * s, 128.0 + v_torso[1] * s
        sc_t = 1.0 + z_rate * (s - 0.5)
        tx = (xx - cx_t) / sc_t
        ty = (yy - cy_t) / sc_t
        m_torso = cap(tx, ty, -14, -44, 14, 38, 34, 30) | cap(tx, ty, 0, -68, 0, -54, 18, 17)
        vx_t = v_torso[0] + (z_rate / sc_t) * (xx - cx_t)
        vy_t = v_torso[1] + (z_rate / sc_t) * (yy - cy_t)

        ax, ay = xx - (168.0 + v_arm[0] * s), yy - (104.0 + v_arm[1] * s)
        m_arm = cap(ax, ay, -34, -10, 18, 8, 12, 11)
        lx, ly = xx - (206.0 + v_leg[0] * s), yy - (184.0 + v_leg[1] * s)
        m_leg = cap(lx, ly, -10, -24, 24, 34, 13, 12)

        tex_t = smp(T_cloth, tx + 200.0, ty + 200.0)
        tex_a = smp(T_cloth, ax + 140.0, ay + 140.0)
        tex_l = smp(T_cloth, lx + 260.0, ly + 260.0)

        R = np.where(m_arm, 740.0 + tex_a, np.where(m_leg, 300.0 + tex_l, np.where(m_torso, 620.0 + tex_t, bg * 0.88)))
        G = np.where(m_arm, 410.0 + tex_a, np.where(m_leg, 520.0 + tex_l, np.where(m_torso, 650.0 + tex_t, bg * 1.04)))
        Bc = np.where(m_arm, 330.0 + tex_a, np.where(m_leg, 720.0 + tex_l, np.where(m_torso, 700.0 + tex_t, bg * 0.82)))
        Y_f, UV_f = _rgb_to_yuv420(np.clip(R, 40, 980), np.clip(G, 40, 980), np.clip(Bc, 40, 980))

        L = np.where(m_arm, 2, np.where(m_leg, 3, np.where(m_torso, 1, 0))).astype(np.int16)
        vxt = np.where(m_arm, v_arm[0], np.where(m_leg, v_leg[0], np.where(m_torso, vx_t, vb[0]))).astype(np.float32)
        vyt = np.where(m_arm, v_arm[1], np.where(m_leg, v_leg[1], np.where(m_torso, vy_t, vb[1]))).astype(np.float32)
        return Y_f, UV_f, L, vxt, vyt

    YA, UVA, La, vxa, vya = snap(0.0)
    YB, UVB, Lb, vxb, vyb = snap(1.0)
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    shifts = (0.4, 0.8)
    snaps = [snap(s) for s in shifts]
    return dict(
        name="film_r3_artic_limb_zoom", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=20, eval_thin=False,
    )

def build_r3_case8_same_tone_dark_coat():
    """
    General Tearing Case 8: Same-tone dark coat & narrow limbs (~165..195 luma with subtle cloth folds)
    moving across dark textured forest shadow (~190 luma). Tests interior same-tone coat tearing!
    """
    H, W = 256, 384
    rng = np.random.default_rng(7808)
    T_bg = 192.0 + field(801, 20, 42, 560, 800) + field(802, 5, 32, 560, 800)
    T_coat = field(803, 9, 28, 400, 400) + field(804, 3, 18, 400, 400)
    vb = (22.0, 0.0)
    vf = (-12.0, 1.5)

    def snap(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bg = np.clip(smp(T_bg, xx - vb[0] * s + 150.0, yy + 80.0), 50.0, 380.0)
        fx, fy = xx - (196.0 + vf[0] * s), yy - (132.0 + vf[1] * s)
        m_coat = (
            cap(fx, fy, -14, -44, 14, 42, 34, 32)
            | cap(fx, fy, 0, -68, 0, -52, 17, 16)
            | cap(fx, fy, -44, -18, -18, -6, 10, 9)
            | cap(fx, fy, 18, -8, 46, 10, 10, 9)
        )
        ct = 176.0 + smp(T_coat, fx + 200.0, fy + 200.0) + 14.0 * np.sin(fx * 0.22)
        R = np.where(m_coat, ct * 0.95, bg * 0.90)
        G = np.where(m_coat, ct * 1.00, bg * 1.05)
        Bc = np.where(m_coat, ct * 1.12, bg * 0.94)
        Y_f, UV_f = _rgb_to_yuv420(np.clip(R, 30, 960), np.clip(G, 30, 960), np.clip(Bc, 30, 960))
        L = np.where(m_coat, 1, 0).astype(np.int16)
        vxt = np.where(m_coat, vf[0], vb[0]).astype(np.float32)
        vyt = np.where(m_coat, vf[1], vb[1]).astype(np.float32)
        return Y_f, UV_f, L, vxt, vyt

    YA, UVA, La, vxa, vya = snap(0.0)
    YB, UVB, Lb, vxb, vyb = snap(1.0)
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    shifts = (0.4, 0.8)
    snaps = [snap(s) for s in shifts]
    return dict(
        name="film_r3_same_dark_coat", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=20, eval_thin=False,
    )

def build_r3_case9_diag_thin_wires():
    """
    General Tearing Case 9: Diagonal 6-8 px dark cables/stays with shackle gaps moving obliquely across
    bright textured sky & glinting water. Tests 1D diagonal thin dark wire preservation across gaps!
    """
    H, W = 256, 384
    rng = np.random.default_rng(7909)
    T_bg = 640.0 + field(901, 24, 70, 560, 800) + field(902, 5, 48, 560, 800)
    vb = (18.0, 0.0)
    vf = (-10.0, 2.0)

    def snap(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bx, by = xx - vb[0] * s + 140.0, yy - vb[1] * s + 80.0
        glint = np.where(yy > 150.0, 95.0 * np.maximum(0.0, np.sin(bx * 0.35) * np.cos(by * 0.45)), 0.0)
        bg = np.clip(smp(T_bg, bx, by) + glint, 80.0, 960.0)

        fx, fy = xx - (192.0 + vf[0] * s), yy - (128.0 + vf[1] * s)
        # Two diagonal 7-8 px stays with a 10-px shackle gap + turnbuckle
        w1 = cap(fx, fy, -68, -96, -10, -14, 3.8, 3.8) | cap(fx, fy, -3, -4, 52, 74, 3.8, 3.8)
        w2 = cap(fx, fy, 64, -92, 14, -8, 3.5, 3.5) | cap(fx, fy, 8, 2, -38, 80, 3.5, 3.5)
        hull = cap(fx, fy, -55, 84, 55, 88, 18, 18)
        m_fg = w1 | w2 | hull

        R = np.where(hull, 240.0, np.where(w1 | w2, 135.0, bg * 0.90))
        G = np.where(hull, 255.0, np.where(w1 | w2, 140.0, bg * 1.00))
        Bc = np.where(hull, 280.0, np.where(w1 | w2, 150.0, bg * 1.08))
        Y_f, UV_f = _rgb_to_yuv420(np.clip(R, 30, 980), np.clip(G, 30, 980), np.clip(Bc, 30, 980))
        L = np.where(m_fg, 1, 0).astype(np.int16)
        vxt = np.where(m_fg, vf[0], vb[0]).astype(np.float32)
        vyt = np.where(m_fg, vf[1], vb[1]).astype(np.float32)
        return Y_f, UV_f, L, vxt, vyt

    YA, UVA, La, vxa, vya = snap(0.0)
    YB, UVB, Lb, vxb, vyb = snap(1.0)
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng, lost_rim=0.05)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng, lost_rim=0.05)
    shifts = (0.4, 0.8)
    snaps = [snap(s) for s in shifts]
    return dict(
        name="film_r3_diag_thin_wires", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=18, eval_thin=True,
    )

def build_r3_case10_crossing_3limbs():
    """
    General Tearing Case 10: Three articulated crossing/shearing limbs with distinct velocities over
    textured background. Tests 3-slot sub-block forward scatter and crossing occlusion ordering!
    """
    H, W = 256, 384
    rng = np.random.default_rng(8010)
    T_bg = 470.0 + field(1001, 20, 95, 560, 800) + field(1002, 5, 60, 560, 800)
    T_fg = field(1003, 6, 45, 400, 400)
    vb = (14.0, 0.0)
    v1 = (-10.0, 0.0)
    v2 = (14.0, -3.0)
    v3 = (-20.0, 4.0)

    def snap(s):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bg = np.clip(smp(T_bg, xx - vb[0] * s + 140.0, yy + 80.0), 60.0, 940.0)
        x1, y1 = xx - (196.0 + v1[0] * s), yy - (128.0 + v1[1] * s)
        m1 = cap(x1, y1, -4, -64, 4, 64, 20, 19)
        x2, y2 = xx - (186.0 + v2[0] * s), yy - (122.0 + v2[1] * s)
        m2 = cap(x2, y2, -48, -18, 48, 22, 13, 13)
        x3, y3 = xx - (206.0 + v3[0] * s), yy - (146.0 + v3[1] * s)
        m3 = cap(x3, y3, -44, 20, 44, -18, 12, 12)

        t1 = smp(T_fg, x1 + 200.0, y1 + 200.0)
        t2 = smp(T_fg, x2 + 150.0, y2 + 250.0)
        t3 = smp(T_fg, x3 + 250.0, y3 + 150.0)

        # Front-to-back depth ordering: m3 in front of m2 in front of m1
        R = np.where(m3, 810.0 + t3, np.where(m2, 310.0 + t2, np.where(m1, 610.0 + t1, bg * 0.88)))
        G = np.where(m3, 390.0 + t3, np.where(m2, 670.0 + t2, np.where(m1, 620.0 + t1, bg * 1.04)))
        Bc = np.where(m3, 340.0 + t3, np.where(m2, 760.0 + t2, np.where(m1, 680.0 + t1, bg * 0.84)))
        Y_f, UV_f = _rgb_to_yuv420(np.clip(R, 40, 980), np.clip(G, 40, 980), np.clip(Bc, 40, 980))

        L = np.where(m3, 3, np.where(m2, 2, np.where(m1, 1, 0))).astype(np.int16)
        vxt = np.where(m3, v3[0], np.where(m2, v2[0], np.where(m1, v1[0], vb[0]))).astype(np.float32)
        vyt = np.where(m3, v3[1], np.where(m2, v2[1], np.where(m1, v1[1], vb[1]))).astype(np.float32)
        return Y_f, UV_f, L, vxt, vyt

    YA, UVA, La, vxa, vya = snap(0.0)
    YB, UVB, Lb, vxb, vyb = snap(1.0)
    fwd = grad_block_matcher(YA, vxa, vya, La, +1.0, rng)
    bwd = grad_block_matcher(YB, vxb, vyb, Lb, -1.0, rng)
    shifts = (0.4, 0.8)
    snaps = [snap(s) for s in shifts]
    return dict(
        name="film_r3_crossing_3limbs", A=YA, B=YB, UVA=UVA, UVB=UVB, fwd=fwd, bwd=bwd,
        shifts=shifts, truth=[t[0] for t in snaps], uv_truth=[t[1] for t in snaps], mask=[t[2] for t in snaps],
        border=20, eval_thin=False,
    )

def check_multibit_flash_and_cut(mod):
    """Verifies uint8 [0..255], 10-bit [0..1023], 12-bit [0..4095], and [0,1] float equivalence under DC flash + hard cut."""
    c = build_r3_case1_plain_shirt_shade()
    A10 = c["A"]
    B10_flash = np.clip(c["B"] + 85.0, 0.0, 1023.0).astype(np.float32)
    fwd, bwd = c["fwd"], c["bwd"]
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    ref10 = mod.draw(A10, B10_flash, fwd, bwd, 0.5)
    maes = {}
    # 8-bit integer uint8 buffer (standard 8-bit video representation; avoids misclassifying dark 10-bit float32 night scenes!)
    sc8 = 255.0 / 1023.0
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    A_u8 = np.clip(np.round(A10 * sc8), 0, 255).astype(np.uint8)
    B_u8 = np.clip(np.round(B10_flash * sc8), 0, 255).astype(np.uint8)
    maes["8bit"] = float(np.abs(ref10 - (mod.draw(A_u8, B_u8, fwd, bwd, 0.5) / sc8)).mean())
    for label, sc in [("12bit", 4095.0 / 1023.0), ("float01", 1.0 / 1023.0)]:
        if hasattr(mod, "reset_state"):
            mod.reset_state()
        O_sc = mod.draw((A10 * sc).astype(np.float32), (B10_flash * sc).astype(np.float32), fwd, bwd, 0.5) / sc
        maes[label] = float(np.abs(ref10 - O_sc).mean())

    # Check [0, 1] float unrelated hard cut does NOT trigger false sequential continuation (is_seq must be False!)
    cut_ok = True
    if hasattr(mod, "solve_layers") and hasattr(mod, "make_state"):
        st = mod.make_state()
        _ = mod.solve_layers((A10 / 1023.0).astype(np.float32), (B10_flash / 1023.0).astype(np.float32), fwd, bwd, state=st)
        st.g_amb_prev = 0.25  # poison prior damping; hard cut MUST ignore g_amb_prev!
        A_cut = (1.0 - (A10[::-1, ::-1] / 1023.0)).astype(np.float32)
        B_cut = (1.0 - (c["B"][::-1, ::-1] / 1023.0)).astype(np.float32)
        L_cut = mod.solve_layers(A_cut, B_cut, np.zeros_like(fwd), np.zeros_like(bwd), state=st)
        cut_ok = abs(float(L_cut["g_amb"]) - 1.0) < 1e-3
    return maes, cut_ok

def measure_row(mod, A, B, fwd, bwd, s, T, L_mask=None, border=24, eval_thin=False, exp_jump=0.0):
    """Measures removed %, holes %, ghost %, pcs, % moving picture held unmoved, and hold reason."""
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

    dAT_s = _box5(np.abs(A - T))
    dOA_s = _box5(np.abs(O - A))
    moving_px = cut & (dAT_s > 12.0)
    if moving_px.any():
        unmoved_px = moving_px & (dOA_s <= np.maximum(1.5, 0.12 * dAT_s))
        pct_held = 100.0 * float(unmoved_px.sum()) / float(moving_px.sum())
    else:
        pct_held = 0.0

    why = "all layers moved"
    pc = None
    if hasattr(mod, "_STATE_POOL") and len(mod._STATE_POOL) > 0:
        last_st = list(mod._STATE_POOL.values())[-1]
        pc = getattr(last_st, "pair_cache", None)
    elif hasattr(mod, "_DEFAULT_STATE"):
        pc = getattr(mod._DEFAULT_STATE, "pair_cache", None)
    if pc is not None:
        why = pc.get("hold_reason", "all layers moved")
    if not moving_px.any():
        why = "stationary scene (0 moving px)"
    elif pct_held > 85.0 and why == "all layers moved":
        if float(np.hypot(fwd[..., 0], fwd[..., 1]).max()) < 0.1 and float(np.hypot(bwd[..., 0], bwd[..., 1]).max()) < 0.1:
            why = "0 blocks carry motion in fwd/bwd"
        else:
            why = "hard whole-frame amb_ok<0.35 hold"
    elif 5.0 < pct_held <= 85.0 and why == "all layers moved":
        why = "partial hold / missed fg blocks"

    rem = 100.0 * (1.0 - float(diff_OT[cut].sum()) / max(float(diff_AT[cut].sum()), 1e-5))

    if L_mask is not None and (L_mask > 0).any():
        edge = np.zeros(L_mask.shape, dtype=bool)
        edge[1:] |= L_mask[1:] != L_mask[:-1]
        edge[:, 1:] |= L_mask[:, 1:] != L_mask[:, :-1]
        th = L_mask > 0
        # For thin 6-10 px rigging/ears, 2-px erosion eats 5 px of a 6-px line; use 1-px erosion when eval_thin=True
        edge_in = grow(edge, 1 if eval_thin else 2)
        edge_out = grow(edge, 2)
        ins = th & (~edge_in) & cut
        near = grow(th, min(48, max(16, H // 8))) & (~th) & (~edge_out) & cut
        W_err = diff_OT > 40.0
        holes = 100.0 * float(W_err[ins].mean()) if ins.any() else 0.0
        ghost = 100.0 * float(W_err[near].mean()) if near.any() else 0.0
        pcs = patches(W_err & (ins | near))
    else:
        W_err = (diff_OT > 40.0) & cut
        holes = 0.0
        ghost = 100.0 * float(W_err.mean())
        pcs = patches(W_err)

    return dict(removed=rem, holes=holes, ghost=ghost, pcs=pcs, held=pct_held, why=why, sec=dt)

def measure_yuv420_colour(mod, case, idx):
    """
    Scores draw_yuv420(YA, UVA, YB, UVB, fwd, bwd, s):
    - uv_mae   : Mean absolute UV chroma error (10-bit codes)
    - uv_rem   : % UV chroma judder removed vs unmoved UVA
    - uv_worse : Share (%) of active chroma samples clearly worse than unmoved UVA
                 (max(|UV_out - UV_T|) > max(|UVA - UV_T|) + 12.0 codes and max(|UV_out - UV_T|) > 20.0 codes),
                 matching Claude's real-film colour damage readout!
    """
    if not hasattr(mod, "draw_yuv420"):
        return None
    s = float(case["shifts"][idx])
    YA, YB = case["A"], case["B"]
    UVA, UVB = case["UVA"], case["UVB"]
    UVT = case["uv_truth"][idx]
    _, UV_out = mod.draw_yuv420(YA, UVA, YB, UVB, case["fwd"], case["bwd"], s)
    uh, uw = UVA.shape[:2]
    bh = min(max(2, case["border"] // 2), uh // 8)
    cut_c = np.zeros((uh, uw), dtype=bool)
    cut_c[bh:uh - bh, bh:uw - bh] = True

    err_out = np.abs(UV_out - UVT).max(axis=-1)
    err_unm = np.abs(UVA - UVT).max(axis=-1)
    uv_mae = float(np.abs(UV_out - UVT)[cut_c].mean())
    uv_rem = 100.0 * (1.0 - float(np.abs(UV_out - UVT)[cut_c].sum()) / max(float(np.abs(UVA - UVT)[cut_c].sum()), 1e-5))
    clearly_worse = cut_c & (err_out > 20.0) & (err_out > err_unm + 12.0)
    uv_worse = 100.0 * float(clearly_worse.sum()) / max(float(cut_c.sum()), 1.0)
    return dict(uv_mae=uv_mae, uv_rem=uv_rem, uv_worse=uv_worse)

def check_forced_damping(mod, g_force=0.6):
    """Audit #1 verification: force g_amb = 0.6 on a 32-px fast pan at BOTH s=0.5 and s=1.0."""
    H, W = 256, 384
    T_bg = 440.0 + field(111, 24, 90, 600, 900) + field(112, 6, 55, 600, 900)
    vb = (32.0, 0.0)
    vf = (-8.0, 0.0)

    def frame(s_true):
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        O = smp(T_bg, xx - vb[0] * s_true + 160.0, yy + 100.0)
        m = cap(xx - 195.0 - vf[0] * s_true, yy - 128.0, -14, -24, 14, 34, 28, 26)
        return np.clip(np.where(m, 790.0, O), 40, 980).astype(np.float32), m.astype(np.int16), \
               np.where(m, vf[0], vb[0]).astype(np.float32), np.zeros((H, W), dtype=np.float32)

    rng = np.random.default_rng(113)
    A, La, vxa, vya = frame(0.0)
    B, Lb, vxb, vyb = frame(1.0)
    fwd = grad_block_matcher(A, vxa, vya, La, +1.0, rng, lost_rim=0.0)
    bwd = grad_block_matcher(B, vxb, vyb, Lb, -1.0, rng, lost_rim=0.0)

    orig_solve = mod.solve_layers

    def forced_solve(*args, **kwargs):
        res = dict(orig_solve(*args, **kwargs))
        res["g_amb"] = g_force
        return res

    # For v3_round2, g_amb was applied INSIDE solve_layers by bending V0/U0/V1/U1; test v3's actual g=0.6 behavior too!
    results = {}
    for s_req in (0.5, 1.0):
        T_eff, _, _, _ = frame(s_req * g_force)
        if hasattr(mod, "reset_state"):
            mod.reset_state()
        if mod.__name__.endswith("v3_round2"):
            res_orig = orig_solve(A, B, fwd, bwd)
            bent = dict(res_orig)
            for k in ("V0_A_blk", "U0_B_blk", "V1_A_sub", "U1_B_sub"):
                bent[k] = res_orig[k] * g_force
            bent["g_amb"] = g_force
            mod.solve_layers = lambda *a, **kw: bent
        else:
            mod.solve_layers = forced_solve
        O = mod.draw(A, B, fwd, bwd, s_req)
        mod.solve_layers = orig_solve
        cut = np.zeros((H, W), dtype=bool)
        cut[20:-20, 24:-24] = True
        wrong40 = 100.0 * float((np.abs(O - T_eff)[cut] > 40.0).mean())
        mae = float(np.abs(O - T_eff)[cut].mean())
        results[s_req] = (wrong40, mae)
    return results

def check_two_streams_and_seek(mod):
    """Audit #4 + [0,1] scale-invariance verification: interleaved stream_1 & stream_2 + seek + [0,1] float test."""
    from answer2.extra_cases import build_case_6_temporal_12pairs
    pairs1 = build_case_6_temporal_12pairs()[:4]
    # Second independent stream (horizontally flipped + shifted brightness)
    pairs2 = [
        dict(
            A=np.ascontiguousarray(p["A"][:, ::-1] * 0.85 + 40.0),
            B=np.ascontiguousarray(p["B"][:, ::-1] * 0.85 + 40.0),
            fwd=np.ascontiguousarray(p["fwd"][:, ::-1] * np.array([-1.0, 1.0, 1.0, 1.0], dtype=np.float32)),
            bwd=np.ascontiguousarray(p["bwd"][:, ::-1] * np.array([-1.0, 1.0, 1.0, 1.0], dtype=np.float32)),
        )
        for p in pairs1
    ]
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    ref1 = [mod.draw(p["A"], p["B"], p["fwd"], p["bwd"], 0.5) for p in pairs1]
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    ref2 = [mod.draw(p["A"], p["B"], p["fwd"], p["bwd"], 0.5) for p in pairs2]

    # Interleave stream 1 and stream 2 with default state=None!
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    int1, int2 = [], []
    for p1, p2 in zip(pairs1, pairs2):
        int1.append(mod.draw(p1["A"], p1["B"], p1["fwd"], p1["bwd"], 0.5))
        int2.append(mod.draw(p2["A"], p2["B"], p2["fwd"], p2["bwd"], 0.5))

    max_diff_interleaved = max(
        max(float(np.abs(a - b).max()) for a, b in zip(ref1, int1)),
        max(float(np.abs(a - b).max()) for a, b in zip(ref2, int2)),
    )

    # Normalized [0, 1] float pipeline scale invariance check on pair 0
    p0 = pairs1[0]
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    O_10bit = mod.draw(p0["A"], p0["B"], p0["fwd"], p0["bwd"], 0.5)
    if hasattr(mod, "reset_state"):
        mod.reset_state()
    O_float01 = mod.draw(p0["A"] / 1023.0, p0["B"] / 1023.0, p0["fwd"], p0["bwd"], 0.5) * 1023.0
    scale_mae = float(np.abs(O_10bit - O_float01).mean())
    return max_diff_interleaved, scale_mae


def check_adversarial_zero_false_positives(mod):
    """Round 3 zero-shortcut adversarial verification:
    - Dark 10-bit float32 night scene [45..192] & single 1250.0 specular pixel (zero _unit_code false positives)
    - >50% bright (+600) moving wall & >50% local spotlight (zero false global dc_shift!) vs true global flash
    - Zero-mean off-::16-lattice in-place pixel mutation cache invalidation
    - Pure off-screen entering object (0px in A -> 24px in B, fg_hits==False)
    - Unseen 5.4-6.2 px diagonal dark wires over textured background
    """
    T_night = 115.0 + field(91, 22, 32, 360, 520) + field(92, 5, 18, 360, 520)
    yy, xx = np.mgrid[0:192, 0:256].astype(np.float32) + 0.5
    A_night = np.clip(smp(T_night, xx + 40.0, yy + 40.0), 45.0, 192.0).astype(np.float32)
    B_night = np.clip(smp(T_night, xx - 12.0 + 40.0, yy + 40.0), 45.0, 192.0).astype(np.float32)
    fwd_n = np.zeros((12, 16, 4), np.float32); fwd_n[..., 0] = 12.0; fwd_n[..., 2] = 1.0
    bwd_n = np.zeros((12, 16, 4), np.float32); bwd_n[..., 0] = -12.0; bwd_n[..., 2] = 1.0

    mod.reset_state()
    Ln = mod.solve_layers(A_night, B_night, fwd_n, bwd_n)
    u_night = float(Ln.get("u_code", 1.0))

    A_spec = (A_night * 4.0).copy(); B_spec = (B_night * 4.0).copy()
    A_spec[10, 10] = 1250.0
    mod.reset_state()
    u_spec = float(mod.solve_layers(A_spec, B_spec, fwd_n, bwd_n).get("u_code", 1.0))

    A_base = np.full((256, 256), 220.0, np.float32) + smp(T_night, np.mgrid[0:256, 0:256][1].astype(np.float32) + 20, np.mgrid[0:256, 0:256][0].astype(np.float32) + 20) * 0.2
    A_wall = A_base.copy(); A_wall[:, :115] += 600.0
    B_wall = A_base.copy(); B_wall[:, :135] += 600.0
    fwd_w = np.zeros((16, 16, 4), np.float32); fwd_w[:, :8, 0] = 20.0; fwd_w[..., 2] = 1.0
    bwd_w = np.zeros((16, 16, 4), np.float32); bwd_w[:, :9, 0] = -20.0; bwd_w[..., 2] = 1.0
    mod.reset_state()
    dc_truck = float(mod.solve_layers(A_wall, B_wall, fwd_w, bwd_w).get("dc_shift", 0.0))

    B_spot = A_base.copy(); B_spot[:, :135] += 600.0
    z_vec = np.zeros((16, 16, 4), np.float32); z_vec[..., 2] = 1.0
    mod.reset_state()
    dc_spot = float(mod.solve_layers(A_base, B_spot, z_vec, z_vec).get("dc_shift", 0.0))

    st_c = mod.make_state()
    A_c, B_c = A_night.copy(), B_night.copy()
    O_b = mod.draw(A_c, B_c, fwd_n, bwd_n, 0.5, state=st_c).copy()
    A_c[5, 5] += 250.0; A_c[5, 6] -= 250.0
    O_a = mod.draw(A_c, B_c, fwd_n, bwd_n, 0.5, state=st_c)
    cache_diff = float(np.abs(O_a - O_b).max())

    B_ent = A_base.copy(); B_ent[80:160, 0:24] = 820.0
    bwd_e = z_vec.copy(); bwd_e[5:10, 0:2, 0] = -24.0
    mod.reset_state()
    O_ent = mod.draw(A_base, B_ent, z_vec, bwd_e, 0.5)
    ent_mae = float(np.abs(O_ent[85:155, 0:10] - 820.0).mean())

    H, W = 256, 384
    rng = np.random.default_rng(4242)
    T_wbg = 600.0 + field(51, 18, 35, 500, 700) + field(52, 4, 28, 500, 700)
    def snap_w5(s):
        yw, xw = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bg = np.clip(smp(T_wbg, xw - 10.0 * s + 90.0, yw + 70.0), 100, 920)
        fx, fy = xw - (190.0 - 6.0 * s), yw - (128.0 + 2.0 * s)
        m = cap(fx, fy, -70, -90, 65, 90, 2.7, 2.7) | cap(fx, fy, 68, -88, -60, 88, 3.1, 3.1)
        return np.where(m, 180.0, bg).astype(np.float32), m.astype(np.int16), np.where(m, -6.0, 10.0).astype(np.float32), np.where(m, 2.0, 0.0).astype(np.float32)
    Aw, Law, vxaw, vyaw = snap_w5(0.0); Bw, Lbw, vxbw, vybw = snap_w5(1.0)
    fwdw = grad_block_matcher(Aw, vxaw, vyaw, Law, +1.0, rng); bwdw = grad_block_matcher(Bw, vxbw, vybw, Lbw, -1.0, rng)
    Tw8, Lw8, _, _ = snap_w5(0.8)
    rw8 = measure_row(mod, Aw, Bw, fwdw, bwdw, 0.8, Tw8, Lw8, border=16, eval_thin=True)

    # 1.0% @ 1400.0 specular highlight on 10-bit night/mid frames + NaN/Inf 2-channel vectors + 5px wire over +180 glint (0 fwd FG blocks!)
    A_sp1 = A_night.copy(); B_sp1 = B_night.copy()
    A_sp1.ravel()[rng.choice(A_sp1.size, size=int(0.01 * A_sp1.size), replace=False)] = 1400.0
    mod.reset_state()
    u_spec1pct = float(mod.solve_layers(A_sp1, B_sp1, fwd_n, bwd_n).get("u_code", 1.0))

    fnan = fwd_n[..., :2].copy(); bnan = bwd_n[..., :2].copy()
    fnan[2, 3, 0] = np.nan; fnan[4, 5, 1] = np.inf; bnan[1, 2, 0] = -np.inf
    nan_ok = bool(np.isfinite(mod.draw(A_night, B_night, fnan, bnan, 0.5)).all())

    rng_g = np.random.default_rng(777)
    T_gbg = 500.0 + field(51, 18, 55, 560, 800) + field(52, 4, 45, 560, 800)
    def snap_wg(s):
        yw, xw = np.mgrid[0:H, 0:W].astype(np.float32) + 0.5
        bx, by = xw - 14.0 * s + 120.0, yw + 80.0
        glint = 180.0 * np.maximum(0.0, np.sin(bx * 0.22) * np.cos(by * 0.25))
        bg = np.clip(smp(T_gbg, bx, by) + glint, 40.0, 980.0)
        fx, fy = xw - (192.0 - 8.0 * s), yw - (128.0 + 2.0 * s)
        m = cap(fx, fy, -70, -90, 65, 90, 2.5, 2.5) | cap(fx, fy, 68, -88, -60, 88, 2.5, 2.5)
        return np.where(m, 120.0, bg).astype(np.float32), m.astype(np.int16), np.where(m, -8.0, 14.0).astype(np.float32), np.where(m, 2.0, 0.0).astype(np.float32)
    Ag, Lag, vxag, vyag = snap_wg(0.0); Bg, Lbg, vxbg, vybg = snap_wg(1.0)
    fwdg = grad_block_matcher(Ag, vxag, vyag, Lag, +1.0, rng_g); bwdg = grad_block_matcher(Bg, vxbg, vybg, Lbg, -1.0, rng_g)
    Tg8, Lg8, _, _ = snap_wg(0.8)
    rwg8 = measure_row(mod, Ag, Bg, fwdg, bwdg, 0.8, Tg8, Lg8, border=16, eval_thin=True)

    return dict(u_night=u_night, u_spec=u_spec, u_spec1pct=u_spec1pct, nan_ok=nan_ok,
                dc_truck=dc_truck, dc_spot=dc_spot, cache_diff=cache_diff, ent_mae=ent_mae,
                wire5_holes=rw8["holes"], wire5_glint180_holes=rwg8["holes"])

def run_all():
    mods = [
        ("v2", importlib.import_module("round3.versions.v2_ours")),
        ("v3", importlib.import_module("round3.versions.v3_round2")),
        ("v4", importlib.import_module("round3.versions.v4_start")),
        ("ans3", importlib.import_module("answer3.picture_build")),
    ]

    cases = [
        build_r3_case1_plain_shirt_shade(),
        build_r3_case2_dark_rigging_water(),
        build_r3_case3_soft_ear_muzzle(),
        build_r3_case4_opening_rails_water(),
        build_r3_case5_edge_enter_leave(),
        build_r3_case6_pure_pan_zoom_bg(),
        build_r3_case7_articulated_limb_zoom(),
        build_r3_case8_same_tone_dark_coat(),
        build_r3_case9_diag_thin_wires(),
        build_r3_case10_crossing_3limbs(),
        build_crop_or_1080p(371, 613, "film_odd_crop_371x613", (0.4, 0.8)),
        build_crop_or_1080p(1080, 1920, "film_1080p_1920x1080", (0.5,)),
    ]

    print("=== 1. ROUND 3 FILM-FAULT & GENERALITY BENCHMARKS (Luma: rem% / hole% / ghst% / pcs / held%) ===")
    hdr = "%-26s %3s | %-25s | %-25s | %-25s | %-25s | %s" % (
        "case", "s", "v2_ours", "v3_round2", "v4_start", "answer3", "ans3 why"
    )
    print(hdr)
    print("-" * len(hdr))

    for c in cases:
        for _, m in mods:
            if hasattr(m, "reset_state"):
                m.reset_state()
        for idx, (s, T, L) in enumerate(zip(c["shifts"], c["truth"], c["mask"])):
            cols = []
            ans3_why = ""
            for tag, m in mods:
                try:
                    r = measure_row(m, c["A"], c["B"], c["fwd"], c["bwd"], s, T, L, border=c["border"], eval_thin=c["eval_thin"])
                    cols.append("%5.1f %5.2f %5.2f %3d %4.1f" % (r["removed"], r["holes"], r["ghost"], r["pcs"], r["held"]))
                    if tag == "ans3":
                        ans3_why = r["why"]
                except Exception as exc:
                    cols.append("CRASH (%s)" % type(exc).__name__)
            print("%-26s %3.1f | %-25s | %-25s | %-25s | %-25s | %s" % (
                c["name"], s, cols[0], cols[1], cols[2], cols[3], ans3_why
            ), flush=True)

    print("\n=== 2. YUV 4:2:0 COLOUR BENCHMARK (uvMAE codes / uvRem% / uvWorse% clearly worse than unmoved) ===")
    chdr = "%-26s %3s | %-24s | %-24s | %-24s" % ("case", "s", "v3_round2", "v4_start", "answer3")
    print(chdr)
    print("-" * len(chdr))
    for c in cases:
        for _, m in mods[1:]:
            if hasattr(m, "reset_state"):
                m.reset_state()
        for idx, s in enumerate(c["shifts"]):
            ccols = []
            for _, m in mods[1:]:
                rc = measure_yuv420_colour(m, c, idx)
                ccols.append("%5.2f / %5.1f%% / %5.2f%%" % (rc["uv_mae"], rc["uv_rem"], rc["uv_worse"]))
            print("%-26s %3.1f | %-24s | %-24s | %-24s" % (c["name"], s, ccols[0], ccols[1], ccols[2]), flush=True)

    print("\n=== 3. FORCED DAMPING (g_amb = 0.6), 2-STREAM + SEEK ISOLATION, & 12-PAIR TEMPORAL RUN ===")
    for tag, m in mods[1:]:
        fd = check_forced_damping(m, 0.6)
        st_diff, sc_mae = check_two_streams_and_seek(m)
        mb_maes, cut_ok = check_multibit_flash_and_cut(m)
        print("  %-8s | forced g=0.6 s=0.5: wrong>40=%5.2f%% (MAE=%5.2f) | s=1.0: wrong>40=%5.2f%% (MAE=%5.2f) | 2-stream maxDiff=%6.2f | [0,1] MAE=%5.2f | flash(8b/12b/f01)=%.2f/%.2f/%.2f | f01_cut_reset=%s" % (
            tag, fd[0.5][0], fd[0.5][1], fd[1.0][0], fd[1.0][1], st_diff, sc_mae,
            mb_maes["8bit"], mb_maes["12bit"], mb_maes["float01"], cut_ok
        ), flush=True)

    from answer2.extra_cases import build_case_6_temporal_12pairs
    seq_pairs = build_case_6_temporal_12pairs()
    for tag, m in [("v2_ours", mods[0][1]), ("v4_start", mods[2][1]), ("answer3", mods[3][1])]:
        if hasattr(m, "reset_state"):
            m.reset_state()
        rems, helds = [], []
        for p in seq_pairs:
            r = measure_row(m, p["A"], p["B"], p["fwd"], p["bwd"], 0.5, p["truth"][0], p["mask"][0], border=16, exp_jump=p["exp_jump"])
            rems.append(r["removed"])
            helds.append(r["held"])
        max_jump = max(abs(rems[i] - rems[i - 1]) for i in range(1, len(rems)))
        print("  12-pair temporal %-8s: removed min..max = %5.1f%%..%5.1f%% | max pair-to-pair jump = %5.1f%% | max held = %4.1f%%" % (
            tag, min(rems), max(rems), max_jump, max(helds)
        ), flush=True)

    print("\n=== 4. ADVERSARIAL ZERO-FALSE-POSITIVE & UNSEEN TEARING STRESS VERIFICATION (answer3) ===")
    adv = check_adversarial_zero_false_positives(mods[3][1])
    print("  u_night10b=%.3f (1.0) | u_spec1250=%.3f (1.0) | u_spec1pct1400=%.3f (1.0) | nan_2ch_ok=%s | dc_truck52%%=%.4f (0.0) | dc_spot52%%=%.4f (0.0) | off16_cache_diff=%.1f | pure_enter_MAE=%.2f | wire5px_holes=%.2f%% | wire5px_glint180_holes=%.2f%%" % (
        adv["u_night"], adv["u_spec"], adv["u_spec1pct"], adv["nan_ok"], adv["dc_truck"], adv["dc_spot"], adv["cache_diff"], adv["ent_mae"], adv["wire5_holes"], adv["wire5_glint180_holes"]
    ), flush=True)

if __name__ == "__main__":
    run_all()
