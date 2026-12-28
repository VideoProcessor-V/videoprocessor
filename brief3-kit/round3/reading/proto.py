"""proto.py: two new ways to build the picture, offline. All on the half-size luma of A and B (8-bit codes); vectors in full px.
labels(): one vector per half pixel of A (or B): the block vectors around it, chosen by match, then carried from places that KNOW (one vector clearly better) to places that do not (flat, stripes) through equal colour.
(b) landing: labels per pixel, unclear patches decided as a whole. (a) whole: labels per connected patch of even colour, one decision per patch.
draw(): every pixel of A goes where its vector takes it; two land in one place: the one that matches B, then the smaller thing, is in front; nothing lands: the same from B; still nothing: the lowest lander."""
import numpy as np, torch, torch.nn.functional as Fn, mirror as M
from scipy import ndimage as nd
T_OK = 7.            # codes: a pixel whose 5x5 error is below this has been found in the other frame


def box(e, r): k = 2 * r + 1; return Fn.avg_pool2d(Fn.pad(e[None, None], (r,) * 4, mode="replicate"), k, 1)[0, 0]
def err(ha, hb, vx, vy, r=2):
    h, w = ha.shape; Y, X = torch.meshgrid(torch.arange(h, device=ha.device) + .5, torch.arange(w, device=ha.device) + .5, indexing="ij"); x, y = X + vx / 2, Y + vy / 2; e = (ha - M.lin(hb, x.clamp(.5, w - .5), y.clamp(.5, h - .5))).abs().clamp(max=40.)
    e = torch.where((x < 0) | (x > w) | (y < 0) | (y > h), torch.full_like(e, 40.), e); return box(e, r) if r else e
def up8(f, h, w): return f.repeat_interleave(8, 0).repeat_interleave(8, 1)[:h, :w]
def cands(F, Fb, h, w):
    """the vectors around each block: own field, the other frame's field turned round, standstill, the most common vector"""
    out = []; L = [(F, 1.)] + ([(Fb, -1.)] if Fb is not None else [])
    for G, sg in L:
        bad = G[3] > 14. if G.shape[0] > 3 else torch.zeros_like(G[0], dtype=torch.bool)
        for j in (-1, 0, 1):
            for i in (-1, 0, 1):
                P = Fn.pad(G[None, :2], (1, 1, 1, 1), mode="replicate")[0]; q = P[:, 1 + j:1 + j + G.shape[1], 1 + i:1 + i + G.shape[2]]; out.append((up8(q[0], h, w) * sg, up8(q[1], h, w) * sg, abs(i) + abs(j)))
    z = torch.zeros((h, w), device=F.device); out.append((z, z, 3)); ok = F[2] > .5
    if ok.any(): out.append((z + F[0][ok].median(), z + F[1][ok].median(), 3))
    return out
def first(ha, hb, C):
    E = torch.stack([err(ha, hb, vx, vy) + .15 * d for vx, vy, d in C]); k = E.argmin(0); VX, VY = torch.stack([c[0] for c in C]), torch.stack([c[1] for c in C]); vx, vy = VX.gather(0, k[None])[0], VY.gather(0, k[None])[0]; e = E.gather(0, k[None])[0]
    far = torch.hypot(VX - vx, VY - vy) > 2.; second = torch.where(far, E, torch.full_like(E, 40.)).amin(0); return vx, vy, e, (second - e).clamp(0, 20) * (e < T_OK), E, VX, VY
def roll(z, j, i): h, w = z.shape; y = (torch.arange(h, device=z.device) + j).clamp(0, h - 1); x = (torch.arange(w, device=z.device) + i).clamp(0, w - 1); return z[y][:, x]
def carry(ha, hb, vx, vy, e, c, steps=(32, 16, 8, 4, 2, 1, 1), sig=5., slack=1.5):
    s = box(ha, 1)
    for st in steps:
        for j, i in ((0, -st), (0, st), (-st, 0), (st, 0), (-st, -st), (st, st), (-st, st), (st, -st)):
            nx, ny, nc = roll(vx, j, i), roll(vy, j, i), roll(c, j, i) * torch.exp(-(s - roll(s, j, i)).abs() / sig) * .97; try_ = nc > c + .05
            en = err(ha, hb, nx, ny); t = try_ & (en <= e + slack); vx, vy, e, c = torch.where(t, nx, vx), torch.where(t, ny, vy), torch.where(t, en, e), torch.where(t, nc, c)
    return vx, vy, e, c
def patches(vx, vy, e, E, VX, VY, mask_, grow=1):
    """each connected patch of mask_ gets ONE of the vectors tried there: the smallest summed error"""
    lab, n = nd.label(nd.binary_dilation(mask_.cpu().numpy(), iterations=grow)); lab = torch.from_numpy(lab.astype(np.int64)).to(vx.device)
    if n == 0: return vx, vy, e, lab
    q = torch.stack([(VX * 1.0).round(), (VY * 1.0).round()]); best = torch.full((n + 1,), 1e18, device=vx.device); bx, by = torch.zeros(n + 1, device=vx.device), torch.zeros(n + 1, device=vx.device); cnt = torch.bincount(lab.view(-1), minlength=n + 1).float()
    # candidates of a patch: the per-pixel choices' mode in up to 6 rounds
    rem = lab > 0; key = (vx.round() + 512).long() * 1024 + (vy.round() + 512).long()
    tried = []
    for _ in range(5):
        k = lab[rem] * (1 << 20) + key[rem]
        if k.numel() == 0: break
        u, m = torch.unique(k, return_counts=True); o = torch.argsort(m); lb, ky = u[o] >> 20, u[o] & ((1 << 20) - 1); mode = torch.zeros(n + 1, dtype=torch.long, device=vx.device); mode[lb] = ky; mx, my = (mode // 1024 - 512).float(), (mode % 1024 - 512).float()
        tried.append((mx, my)); rem = rem & (torch.hypot(vx - mx[lab], vy - my[lab]) > 2.)
    tried.append((mx * 0, my * 0))
    for mx, my in tried:
        en = err_cache(mx[lab], my[lab]); s = torch.zeros(n + 1, device=vx.device).index_add_(0, lab.view(-1), en.view(-1)); t = s < best; best = torch.where(t, s, best); bx, by = torch.where(t, mx, bx), torch.where(t, my, by)
    i = lab > 0; ex = err_cache(bx[lab], by[lab]); return torch.where(i, bx[lab], vx), torch.where(i, by[lab], vy), torch.where(i, ex, e), lab
err_cache = None


def labels(ha, hb, F, Fb, kind):
    global err_cache
    err_cache = lambda x, y: err(ha, hb, x, y); h, w = ha.shape; vx, vy, e, c, E, VX, VY = first(ha, hb, cands(F, Fb, h, w)); vx, vy, e, c = carry(ha, hb, vx, vy, e, c)
    if kind == "b": vx, vy, e, _ = patches(vx, vy, e, E, VX, VY, e > T_OK); return vx, vy, e
    s = box(ha, 1); g = torch.maximum((s - roll(s, 0, 1)).abs(), (s - roll(s, 1, 0)).abs()); flat = g < 2.5; lab, n = nd.label(flat.cpu().numpy()); size = np.bincount(lab.ravel(), minlength=n + 1); big = size >= 64; big[0] = False
    near = nd.distance_transform_edt(~big[lab], return_distances=False, return_indices=True); lab = np.where(big[lab], lab, lab[near[0], near[1]])                       # edges and crumbs join the nearest patch
    keep = nd.distance_transform_edt(~big[nd.label(flat.cpu().numpy())[0]]) <= 6; L = torch.from_numpy(np.where(keep, lab, 0).astype(np.int64)).to(ha.device)
    v0 = (vx, vy, e); vx, vy, e = whole(vx, vy, e, L, n + 1); r = (L == 0) | (e > T_OK); vx, vy, e = [torch.where(L == 0, a, b) for a, b in zip(v0, (vx, vy, e))]; vx, vy, e, _ = patches(vx, vy, e, E, VX, VY, e > T_OK); return vx, vy, e
def whole(vx, vy, e, lab, n):
    best = torch.full((n,), 1e18, device=vx.device); bx, by = torch.zeros(n, device=vx.device), torch.zeros(n, device=vx.device); rem = lab > 0; key = (vx.round() + 512).long() * 1024 + (vy.round() + 512).long()
    for _ in range(5):
        k = lab[rem] * (1 << 20) + key[rem]
        if k.numel() == 0: break
        u, m = torch.unique(k, return_counts=True); o = torch.argsort(m); mode = torch.zeros(n, dtype=torch.long, device=vx.device); mode[u[o] >> 20] = u[o] & ((1 << 20) - 1); mx, my = (mode // 1024 - 512).float(), (mode % 1024 - 512).float(); rem = rem & (torch.hypot(vx - mx[lab], vy - my[lab]) > 2.)
        s = torch.zeros(n, device=vx.device).index_add_(0, lab.view(-1), err_cache(mx[lab], my[lab]).view(-1)); t = s < best; best = torch.where(t, s, best); bx, by = torch.where(t, mx, bx), torch.where(t, my, by)
    return bx[lab], by[lab], err_cache(bx[lab], by[lab])


def share(vx, vy):
    """how much of the surroundings (+-48 half px) moves like this pixel"""
    n = 0.
    for j in (-48, -24, 0, 24, 48):
        for i in (-48, -24, 0, 24, 48): n = n + (torch.hypot(roll(vx, j, i) - vx, roll(vy, j, i) - vy) < 2.5).float()
    return n / 25
def splat(vx, vy, e, s):
    """carry every half pixel by s * v; returns the vector that lands at each place, its rank and whether anything landed"""
    h, w = vx.shape; dev = vx.device; Y, X = torch.meshgrid(torch.arange(h, device=dev), torch.arange(w, device=dev), indexing="ij"); tx, ty = (X + s * vx / 2).round().long(), (Y + s * vy / 2).round().long(); ok = (tx >= 0) & (tx < w) & (ty >= 0) & (ty < h)
    rank = (e < T_OK).float() * 4 + (1 - share(vx, vy)) * 2 + (1 - e / 41) * .5; q = (rank * 1000).long() + 1; src = (Y * w + X)[ok]; dst = (ty * w + tx)[ok]; code = q[ok] * (h * w) + src; buf = torch.zeros(h * w, dtype=torch.long, device=dev).scatter_reduce_(0, dst, code, "amax"); hit = buf > 0; sidx = buf % (h * w)
    ox, oy, r = vx.view(-1)[sidx].view(h, w), vy.view(-1)[sidx].view(h, w), (buf // (h * w)).view(h, w).float() / 1000; hit = hit.view(h, w)
    for _ in range(2):                                      # one-pixel cracks between neighbours that spread apart
        miss = ~hit
        for j, i in ((0, 1), (1, 0)):
            a, b = roll(hit, j, i) & roll(hit, -j, -i) & miss, (torch.hypot(roll(ox, j, i) - roll(ox, -j, -i), roll(oy, j, i) - roll(oy, -j, -i)) < 3); t = a & b; ox, oy, r, hit = torch.where(t, roll(ox, j, i), ox), torch.where(t, roll(oy, j, i), oy), torch.where(t, roll(r, j, i), r), hit | t
    return ox, oy, r, hit


class New:
    def __init__(s, a, b, F, Fb, kind):
        """a, b full-size 10-bit luma; F, Fb = (vx, vy, trust, err) per 16 px block, forward from A and forward from B's side (B to A)"""
        s.a, s.b = a, b; s.ha, s.hb = M.half(a) / 4, M.half(b) / 4; s.la = labels(s.ha, s.hb, F, Fb, kind); s.lb = labels(s.hb, s.ha, Fb if Fb is not None else torch.stack([-F[0], -F[1], F[2], F[3]]), F, kind)
    def draw(s, sc, parts=False):
        ax, ay, ar, ah = splat(*s.la, sc); bx, by, br, bh = splat(*s.lb, 1 - sc); good, bgood = ah & (ar >= 4), bh & (br >= 4); useb = ~good & bgood; vx, vy = torch.where(useb, -bx, ax), torch.where(useb, -by, ay); none = ~ah & ~useb
        if none.any():                                      # nothing at all: the vector of the nearest place that has one
            i = nd.distance_transform_edt(none.cpu().numpy(), return_distances=False, return_indices=True); iy, ix = [torch.from_numpy(q.astype(np.int64)).to(vx.device) for q in i]; vx, vy, useb = vx[iy, ix], vy[iy, ix], useb[iy, ix]
        u = lambda z: z.repeat_interleave(2, 0).repeat_interleave(2, 1); X, Y, W, H = M.X, M.Y, M.W, M.H; vx, vy, ub = u(vx), u(vy), u(useb)
        o = M.cat(s.a, (X - sc * vx).clamp(.5, W - .5), (Y - sc * vy).clamp(.5, H - .5)); p = M.cat(s.b, (X + (1 - sc) * vx).clamp(.5, W - .5), (Y + (1 - sc) * vy).clamp(.5, H - .5)); z = torch.where(ub, p, o); return (z, vx, vy, ub, u(none)) if parts else z
