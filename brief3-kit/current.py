"""current.py: today's de-judder warp in numpy (own port of WARP_LUMA_BODY: PIXEL_TRUST, PIXEL_MOTION, look-up guard, landing check). The baseline to beat.
draw(A, B, fwd, bwd, s): A, B float32 (H, W) 10-bit luma; fwd, bwd (by, bx, 4): vx, vy in source px a film frame, trust 0/1, match error (8-bit codes); 16 px blocks. Returns the picture at shift s."""
import numpy as np
def fetch(I, x, y):
    h, w = I.shape[:2]; return I[np.clip(y, 0, h - 1).astype(int), np.clip(x, 0, w - 1).astype(int)]
def lin(I, x, y):
    gx, gy = x - .5, y - .5; x0, y0 = np.floor(gx), np.floor(gy); a, b = gx - x0, gy - y0
    return (1 - b) * ((1 - a) * fetch(I, x0, y0) + a * fetch(I, x0 + 1, y0)) + b * ((1 - a) * fetch(I, x0, y0 + 1) + a * fetch(I, x0 + 1, y0 + 1))
def cubic(I, x, y):
    gx, gy = x - .5, y - .5; x0, y0 = np.floor(gx), np.floor(gy); t, u = gx - x0, gy - y0
    k = lambda t: (t * (-.5 + t * (1 - .5 * t)), 1 + t * t * (-2.5 + 1.5 * t), t * (.5 + t * (2 - 1.5 * t)), t * t * (-.5 + .5 * t)); wx, wy = k(t), k(u)
    return sum(wy[j] * sum(wx[i] * fetch(I, x0 + i - 1, y0 + j - 1) for i in range(4)) for j in range(4))
def field_all(F, x, y):
    gx, gy = x / 16 - .5, y / 16 - .5; x0, y0 = np.floor(gx), np.floor(gy); a, b = gx - x0, gy - y0; sx = sy = ws = 0
    for j in (0, 1):
        for i in (0, 1):
            f = fetch(F, x0 + i, y0 + j); w = (a if i else 1 - a) * (b if j else 1 - b) * (f[..., 2] > .5); sx = sx + w * f[..., 0]; sy = sy + w * f[..., 1]; ws = ws + w
    bad = ws <= 0; tx = ty = ts = 0
    if bad.any():
        for j in range(-1, 3):
            for i in range(-1, 3): f = fetch(F, x0 + i, y0 + j); q = f[..., 2] > .5; tx = tx + q * f[..., 0]; ty = ty + q * f[..., 1]; ts = ts + q
        sx, sy, ws = np.where(bad, tx, sx), np.where(bad, ty, sy), np.where(bad, ts, ws)
    ws = np.where(ws > 0, ws, 1e9); return sx / ws, sy / ws
def mask(F, A, B):
    H, W = A.shape; h, w = H // 2, W // 2; ha, hb = [q.reshape(h, 2, w, 2).mean((1, 3)) / 4 for q in (A, B)]; Y, X = np.mgrid[0:h, 0:w] + .5; vx, vy = field_all(F, X * 2, Y * 2); e = 0
    for j in (-1, 0, 1):
        for i in (-1, 0, 1): qx, qy = np.clip(X + i, .5, w - .5), np.clip(Y + j, .5, h - .5); e = e + np.abs(fetch(ha, qx - .5, qy - .5) - lin(hb, qx + vx / 2, qy + vy / 2))
    t = np.clip((e / 9 - 13.5) / 22.5, 0, 1); return 1 - t * t * (3 - 2 * t)
def draw(A, B, fwd, bwd, s):
    H, W = A.shape; Y, X = np.mgrid[0:H, 0:W] + .5; F = fwd; vx, vy = field_all(F, X, Y)
    for _ in range(2):
        nx, ny = field_all(F, X - s * vx, Y - s * vy); l2, b2 = vx * vx + vy * vy, nx * nx + ny * ny; keep = (l2 >= 4) & ((b2 < .00390625) | ((b2 < .5 * l2) & (s * np.hypot(vx - nx, vy - ny) > 2))); vx, vy = np.where(keep, vx, nx), np.where(keep, vy, ny)
    fx, fy = X - s * vx, Y - s * vy; m = lin(mask(F, A, B), np.clip(fx / 2, .5, W / 2 - .5), np.clip(fy / 2, .5, H / 2 - .5)); lx, ly = field_all(F, fx, fy)
    m = np.where(np.hypot(fx + s * lx - X, fy + s * ly - Y) > max(.75, 1.5 * H / 2160), 0, m); return cubic(A, np.clip(X - m * s * vx, .5, W - .5), np.clip(Y - m * s * vy, .5, H - .5))
