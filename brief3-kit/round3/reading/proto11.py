"""proto11.py: gather only, no label solve, no landing buffer (after design D3). Ground = today's picture with the hold rule (S2).
At each half pixel to be drawn, few vectors are tried: own block, its 4 neighbours, the blocks the thing would come FROM (one step back along the largest vector around), standstill.
  moved  : A at p - s v and B at p + (1-s) v look the same (3x3, error < T) and A's own block there really carries v (within 3 px). Of several, the one that is NOT the ground's (moves most against the surroundings).
  vacated: nothing fits, A's pixel here fits B at p + v for a moving v (it has left): B at p + (1-s) v0, v0 = the slowest candidate that B's own block carries.
Anything else stays the ground."""
import torch, mirror as M, repairs as R, proto4 as P4
from proto import box
O = dict(T=4., Tl=4., n=5, med=1, vac=1, own=3., ring=2)


class New11:
    def __init__(s, a, b, F, Fb, pre=None, **k): s.pre = None; s.o = {**O, **k}; s.a, s.b, s.F, s.Fb = a, b, F, Fb; s.ha, s.hb = M.half(a) / 4, M.half(b) / 4; q = R.Pair.__new__(R.Pair); q.__dict__.update(a=a, b=b, F=F, ha=s.ha, hb=s.hb, c=None, n=0, cache={}, masks={}); s.Q = q
    def draw(s, sc, parts=False):
        o = s.o; h, w = s.ha.shape; dev = s.ha.device; X, Y = torch.arange(w, device=dev)[None] + .5, torch.arange(h, device=dev)[:, None] + .5; bh, bw = s.F.shape[1:]
        at = lambda G, x, y: (lambda i, j: (G[0][j, i], G[1][j, i]))((x / 8).floor().long().clamp(0, bw - 1), (y / 8).floor().long().clamp(0, bh - 1)); C = lambda z, x, y: M.lin(z, x.clamp(.5, w - .5), y.clamp(.5, h - .5)); X, Y = X.expand(h, w), Y.expand(h, w)
        V = [at(s.F, X + i * 8, Y + j * 8) for i, j in ((0, 0), (1, 0), (-1, 0), (0, 1), (0, -1))]
        if o["ring"] > 1: V += [at(s.F, X + i * 16, Y + j * 16) for i, j in ((1, 0), (-1, 0), (0, 1), (0, -1))]
        big = V[0]
        for v in V[1:]: t = torch.hypot(*v) > torch.hypot(*big); big = tuple(torch.where(t, p, q) for p, q in zip(v, big))
        V += [at(s.F, X - sc * big[0] / 2, Y - sc * big[1] / 2), big, (X * 0, X * 0)]; mx, my = sum(v[0] for v in V[:5]) / 5, sum(v[1] for v in V[:5]) / 5
        best = torch.full_like(X, -1.); vx, vy = X * 0, X * 0; slow = torch.full_like(X, 1e9); gx, gy = X * 0, X * 0; left = torch.zeros_like(X, dtype=torch.bool); d0 = None; lx, ly, le = X * 0, X * 0, torch.full_like(X, 1e9)
        for v in V:
            x, y = X - sc * v[0] / 2, Y - sc * v[1] / 2; e = box((C(s.ha, x, y) - C(s.hb, x + v[0] / 2, y + v[1] / 2)).abs().clamp(max=40), 1); f = at(s.F, x, y); own = torch.hypot(f[0] - v[0], f[1] - v[1]) < o["own"]; r = torch.hypot(v[0] - 0, v[1] - 0) - 2 * e; t = (e < o["T"]) & own & (r > best); best, vx, vy = torch.where(t, r, best), torch.where(t, v[0], vx), torch.where(t, v[1], vy)
            el = box((s.ha - C(s.hb, X + v[0] / 2, Y + v[1] / 2)).abs().clamp(max=40), 1); l = el < o["Tl"]; tt = (el < le) & (torch.hypot(*v) > 1.); le, lx, ly = torch.where(tt, el, le), torch.where(tt, v[0], lx), torch.where(tt, v[1], ly); still = box((s.ha - C(s.hb, X, Y)).abs().clamp(max=40), 1) if d0 is None else d0; d0 = still; left |= l & (torch.hypot(*v) * sc > 1.5) & (still > 2 * o["Tl"])
            g = at(s.Fb, X, Y) if v is V[0] else None
            if g is not None: gx, gy = -g[0], -g[1]
        moved = best > -1.; moved = box(moved.float(), 1) > .5 if o["med"] else moved; gone = left; left = left & ~moved & bool(o["vac"])
        if o.get("own2", 0): left &= M.fetch(P4.dil(moved, 2).float(), (X + sc * lx / 2 - .5).round(), (Y + sc * ly / 2 - .5).round()) > .5                 # the thing that left is drawn where it went
        if o.get("hid", 0): left &= M.fetch(P4.dil(gone, 2).float(), (X - sc * gx / 2 - .5).round(), (Y - sc * gy / 2 - .5).round()) > .5; left &= torch.hypot(gx - lx, gy - ly) > 3   # what comes in was hidden in A, and moves otherwise
        base = R.final(s.Q, sc, hold=(1., -2., 2)); u = lambda z: z.repeat_interleave(2, 0).repeat_interleave(2, 1); W, H = M.W, M.H
        A = M.cat(s.a, (M.X - sc * u(vx)).clamp(.5, W - .5), (M.Y - sc * u(vy)).clamp(.5, H - .5)); B = M.cat(s.b, (M.X + (1 - sc) * u(gx)).clamp(.5, W - .5), (M.Y + (1 - sc) * u(gy)).clamp(.5, H - .5)); z = torch.where(u(moved), A, torch.where(u(left), B, base)); return (z, dict(hold=~moved & ~left, carried=moved, left=left)) if parts else z
