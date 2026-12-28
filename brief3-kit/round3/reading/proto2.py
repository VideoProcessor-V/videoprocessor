"""proto2.py: the landing construction with a class of its own for things that are NOT found in the other frame.
known   : matches, one vector clearly better (or carried from such a place through equal colour), and the neighbourhood agrees
covered : not known, but the other frame shows a known thing on top of where it would go -> background, goes under
unknown : everything else. A connected patch of it is ONE thing: small ones go with what surrounds them, larger ones stay unmoved as a whole, IN FRONT."""
import numpy as np, torch, torch.nn.functional as Fn, mirror as M, proto as P
from proto import box, roll, first, cands, carry, err, share
from scipy import ndimage as nd
O = dict(T=7., cmin=.7, sup=.35, small=600, close=2, r=8, front=True)


def near(vx, vy, K):
    i = nd.distance_transform_edt(~K.cpu().numpy(), return_distances=False, return_indices=True); iy, ix = [torch.from_numpy(q.astype(np.int64)).to(vx.device) for q in i]; return vx[iy, ix], vy[iy, ix]
def support(vx, vy, K, r):
    n = t = 0.
    for j in (-r, -r // 2, 0, r // 2, r):
        for i in (-r, -r // 2, 0, r // 2, r):
            if i or j: n = n + (K & roll(K, j, i) & (torch.hypot(roll(vx, j, i) - vx, roll(vy, j, i) - vy) < 2.5)).float(); t += 1
    return n / t


class Side: pass
def known(ha, hb, F, Fb, o):
    s = Side(); s.h = ha; h, w = ha.shape; vx, vy, e, c, *_ = first(ha, hb, cands(F, Fb, h, w)); vx, vy, e, c = carry(ha, hb, vx, vy, e, c); K = (e < o["T"]) & (c > o["cmin"]); K = K & (support(vx, vy, K, o["r"]) >= o["sup"]); s.K = K; s.vx, s.vy, s.e, s.c = vx, vy, e, c; s.nx, s.ny = near(vx, vy, K) if K.any() else (vx * 0, vy * 0); return s
def classify(s, t, o):
    """s = this frame, t = the other one"""
    h, w = s.h.shape; Y, X = torch.meshgrid(torch.arange(h, device=s.h.device), torch.arange(w, device=s.h.device), indexing="ij"); x, y = (X + s.nx / 2).round().long().clamp(0, w - 1), (Y + s.ny / 2).round().long().clamp(0, h - 1)
    cov = ~s.K & t.K[y, x] & (torch.hypot(t.vx[y, x] + s.nx, t.vy[y, x] + s.ny) > 2.5); U = (~s.K & ~cov).cpu().numpy(); C = nd.binary_closing(U, iterations=o["close"]) if o["close"] else U; lab, n = nd.label(C); size = np.bincount(lab.ravel(), minlength=n + 1); big = size >= o["small"]; big[0] = False; s.held = torch.from_numpy(big[lab] & U).to(s.h.device) ; s.cov = cov
    z = torch.zeros_like(s.vx); s.lx = torch.where(s.K, s.vx, torch.where(s.held, z, s.nx)); s.ly = torch.where(s.K, s.vy, torch.where(s.held, z, s.ny)); return s
def splat(s, sc, o):
    h, w = s.lx.shape; dev = s.lx.device; Y, X = torch.meshgrid(torch.arange(h, device=dev), torch.arange(w, device=dev), indexing="ij"); tx, ty = (X + sc * s.lx / 2).round().long(), (Y + sc * s.ly / 2).round().long(); ok = (tx >= 0) & (tx < w) & (ty >= 0) & (ty < h)
    rank = s.K.float() * 4 + (1 - share(s.lx, s.ly)) * 2 + (1 - s.e / 41) * .5 + ~s.K * ~s.held * ~s.cov * 1.; rank = torch.where(s.held, torch.full_like(rank, 7.5 if o["front"] else 3.9), rank)
    q = (rank * 1000).long() + 1; src = (Y * w + X)[ok]; dst = (ty * w + tx)[ok]; buf = torch.zeros(h * w, dtype=torch.long, device=dev).scatter_reduce_(0, dst, q[ok] * (h * w) + src, "amax"); hit = buf > 0; i = buf % (h * w); ox, oy, r, hit = s.lx.view(-1)[i].view(h, w), s.ly.view(-1)[i].view(h, w), (buf // (h * w)).view(h, w).float() / 1000, hit.view(h, w)
    for _ in range(2):
        for j, i in ((0, 1), (1, 0)):
            t = roll(hit, j, i) & roll(hit, -j, -i) & ~hit & (torch.hypot(roll(ox, j, i) - roll(ox, -j, -i), roll(oy, j, i) - roll(oy, -j, -i)) < 3); ox, oy, r, hit = torch.where(t, roll(ox, j, i), ox), torch.where(t, roll(oy, j, i), oy), torch.where(t, roll(r, j, i), r), hit | t
    return ox, oy, r, hit


class New2:
    def __init__(s, a, b, F, Fb, **k):
        s.o = {**O, **k}; s.a, s.b = a, b; ha, hb = M.half(a) / 4, M.half(b) / 4; A, B = known(ha, hb, F, Fb, s.o), known(hb, ha, Fb, F, s.o); s.A, s.B = classify(A, B, s.o), classify(B, A, s.o)
    def draw(s, sc, parts=False):
        ax, ay, ar, ah = splat(s.A, sc, s.o); bx, by, br, bh = splat(s.B, 1 - sc, s.o); good = ah & (ar >= 4); bgood = bh & (br >= 4) & (br < 7.4); useb = ~good & bgood; vx, vy = torch.where(useb, -bx, ax), torch.where(useb, -by, ay); none = ~ah & ~useb; vx, vy = torch.where(none, 0 * vx, vx), torch.where(none, 0 * vy, vy)
        u = lambda z: z.repeat_interleave(2, 0).repeat_interleave(2, 1); X, Y, W, H = M.X, M.Y, M.W, M.H; vx, vy, ub = u(vx), u(vy), u(useb)
        z = torch.where(ub, M.cat(s.b, (X + (1 - sc) * vx).clamp(.5, W - .5), (Y + (1 - sc) * vy).clamp(.5, H - .5)), M.cat(s.a, (X - sc * vx).clamp(.5, W - .5), (Y - sc * vy).clamp(.5, H - .5))); return (z, vx, vy, ub, u(none)) if parts else z
