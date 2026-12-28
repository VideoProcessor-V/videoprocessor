"""proto10.py: proto9 with cheap labels: solved on the QUARTER-size pictures with few candidates and steps, then one or two small steps at half size."""
import torch, torch.nn.functional as Fn, proto as P, proto3 as P3, proto9 as P9, proto2 as P2, mirror as M
from proto import box, roll, err
O = dict(qsteps=(8, 4, 2, 1), hsteps=(1, 1), few=1)


def cands(F, Fb, h, w, b):
    up = lambda f: f.repeat_interleave(b, 0).repeat_interleave(b, 1)[:h, :w]; out = []
    for G, sg, N in ((F, 1., ((0, 0), (0, 1), (0, -1), (1, 0), (-1, 0))), (Fb, -1., ((0, 0),))):
        Q = Fn.pad(G[None, :2], (1, 1, 1, 1), mode="replicate")[0]
        for j, i in N: q = Q[:, 1 + j:1 + j + G.shape[1], 1 + i:1 + i + G.shape[2]]; out.append((up(q[0]) * sg, up(q[1]) * sg, abs(i) + abs(j)))
    z = torch.zeros((h, w), device=F.device); out.append((z, z, 3)); return out
def icm(ha, hb, vx, vy, c, o, steps, full=True):
    D = lambda x, y: err(ha, hb, x, y, o["r"]).clamp(max=o["cap"]); d = D(vx, vy); U = d > o["tau"]; s = box(ha, 1); N = [(j * r, i * r) for r in o["near"] for j in (-1, 0, 1) for i in (-1, 0, 1) if i or j]; W = [torch.exp(-(s - roll(s, *n)).abs() / o["sig"]) * roll(c, *n) for n in N]
    def price(x, y, u):
        t = 0.
        for n, wt in zip(N, W): ru = roll(U, *n); t = t + wt * (torch.where(u, ~ru, ru | (torch.hypot(roll(vx, *n) - x, roll(vy, *n) - y) > 2.5 * o["unit"]))).float()
        return o["lam"] * t
    no = torch.zeros_like(U)
    for q, st in enumerate(steps):
        best = torch.where(U, torch.full_like(d, o["tau"]), d) + price(vx, vy, U); bx, by, bu, bd = vx, vy, U, d; dirs = ((0, -st), (0, st), (-st, 0), (st, 0)) if q % 2 == 0 or o.get("alt", 0) == 0 else ((-st, -st), (st, st), (-st, st), (st, -st))
        if o.get("alt", 0) == 0: dirs = dirs + ((-st, -st), (st, st), (-st, st), (st, -st))
        for n in dirs: x, y = roll(vx, *n), roll(vy, *n); dn = D(x, y); E = dn + price(x, y, no); t = E < best - 1e-3; best = torch.where(t, E, best); bx, by, bd = torch.where(t, x, bx), torch.where(t, y, by), torch.where(t, dn, bd); bu = bu & ~t
        E = o["tau"] + price(vx, vy, ~no); t = E < best - 1e-3; vx, vy, U, d = bx, by, bu | t, bd
    return vx, vy, U, d
def solve(ha, hb, F, Fb, o):
    qz = lambda z: Fn.avg_pool2d(z[None, None], 2)[0, 0]; qa, qb = qz(ha), qz(hb); h, w = qa.shape; S = torch.tensor([.5, .5, 1., 1.], device=F.device)[:, None, None]; vx, vy, e, c, *_ = P.first(qa, qb, cands(F[:4] * S, Fb[:4] * S, h, w, 4)); c = (c / 6).clamp(0, 1) * .8 + .2; o1 = dict(o, unit=.5)
    vx, vy, U, d = icm(qa, qb, vx, vy, c, o1, o["qsteps"]); up = lambda z: z.repeat_interleave(2, 0).repeat_interleave(2, 1); vx, vy, U, d = icm(ha, hb, up(vx) * 2, up(vy) * 2, up(c), dict(o, unit=1.), o["hsteps"])
    q = P2.Side(); q.h = ha; q.K = ~U; q.vx, q.vy, q.e, q.c = vx, vy, d, up(c); q.nx, q.ny = P2.near(vx, vy, q.K) if q.K.any() else (vx * 0, vy * 0); return q


class New10(P9.New9):
    def __init__(s, a, b, F, Fb, pre=None, **k):
        k = {**O, **k}
        if pre is None: o = {**P9.O, **k}; ha, hb = M.half(a) / 4, M.half(b) / 4; pre = (solve(ha, hb, F, Fb, o), solve(hb, ha, Fb, F, o))
        P9.New9.__init__(s, a, b, F, Fb, pre, **k)
