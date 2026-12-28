"""proto9.py: proto8 with a better answer to "what was behind?": a pixel that is not found (or found without the other side agreeing, in a textured place) takes, among the found motions around it,
the nearest one under which its place in the other frame is hidden by a found thing. Only such explained pixels (or flat ones) may fill a vacated place."""
import torch, proto2 as P2, proto3 as P3, proto4 as P4, proto5 as P5, proto7 as P7, proto8 as P8, mirror as M, repairs as R
from proto import box, roll
O = dict(P8.O, qt=.7, qv=.85, oth=0, own=1, rem=4., reach=(4, 8, 16, 32, 64))


def explain(s, t, o):
    two = P4.back(s, t, o.get("fb", 2.5)); flat = P5.grad(s.h) < 4.; s.two = two; s.K2 = s.K & (two | flat); t2 = P4.back(t, s, o.get("fb", 2.5)); s.lx, s.ly = torch.where(s.K, s.vx, s.nx), torch.where(s.K, s.vy, s.ny); done = s.K2.clone(); s.cov = torch.zeros_like(done)
    for r in o["reach"]:
        for n in ((0, -r), (0, r), (-r, 0), (r, 0), (-r, -r), (r, r), (-r, r), (r, -r)):
            k, vx, vy = roll(two, *n), roll(s.vx, *n), roll(s.vy, *n); x, y = P4.land(s, vx, vy); hid = ~done & k & t2[y, x] & (torch.hypot(t.vx[y, x] + vx, t.vy[y, x] + vy) > 2.5); s.lx, s.ly = torch.where(hid, vx, s.lx), torch.where(hid, vy, s.ly); s.cov |= hid; done |= hid
    s.rough = P4.dil((P5.grad(s.h) > o.get('gl', 8.)) & ~P4.dil(two, 2), 2); s.K_, s.held = s.K, torch.zeros_like(done); s.sh = P2.share(s.lx, s.ly); return s


class New9(P8.New8):
    def __init__(s, a, b, F, Fb, pre=None, **k):
        s.o = {**O, **k}; s.a, s.b = a, b; s.ha, s.hb = M.half(a) / 4, M.half(b) / 4; s.pre = pre or (P3.solve(s.ha, s.hb, F, Fb, s.o), P3.solve(s.hb, s.ha, Fb, F, s.o)); s.A, s.B = s.pre
        for q in s.pre: q.nx, q.ny = P2.near(q.vx, q.vy, q.K) if q.K.any() else (q.vx * 0, q.vy * 0)
        P7.side(s.A, s.B), P7.side(s.B, s.A); s.two = P4.back(s.A, s.B, s.o.get("fb", 2.5)); tb = P4.back(s.B, s.A, s.o.get("fb", 2.5)); s.q = s.qA = P7.sure(s.A, s.B, s.two, s.o); s.qB = P7.sure(s.B, s.A, tb, s.o); s.gone = s.two
        class V: pass
        s.F_ = V(); s.F_.__dict__.update(s.B.__dict__); s.G_ = V(); s.G_.__dict__.update(s.A.__dict__); explain(s.F_, s.G_, s.o); q = R.Pair.__new__(R.Pair); q.__dict__.update(a=a, b=b, F=F, ha=s.ha, hb=s.hb, c=None, n=0, cache={}, masks={}); s.Q = q; s.F_.K = s.F_.K2; s.F_.K = s.F_.K & ~s.F_.rough; s.F_.cov = s.F_.cov & ~s.F_.rough
    def draw(s, sc, parts=False):
        o = s.o; ax, ay, ar, ah = P7.splat(s.A, sc); bx, by, br, bh = P7.splat(s.B, 1 - sc); fx, fy, fr, fh = P7.splat(s.F_, 1 - sc); h, w = ax.shape; X, Y = torch.arange(w, device=ax.device) + .5, torch.arange(h, device=ax.device)[:, None] + .5
        pa, pb = (X - sc * ax / 2, Y - sc * ay / 2), (X - (1 - sc) * bx / 2, Y - (1 - sc) * by / 2); C = lambda t: (t[0].clamp(.5, w - .5), t[1].clamp(.5, h - .5)); za, zb = M.lin(s.ha, *C(pa)), M.lin(s.hb, *C(pb)); I = lambda z, t: M.fetch(z, (t[0] - .5).round(), (t[1] - .5).round())
        same = box((za - zb).abs(), o["w"]) < o["T"]; carried = (ar >= 4) & (br >= 4) & same & (I(s.qA, pa) > o["qt"]) & (I(s.qB, pb) > o["qt"]); left = s.two & (s.qA > o["qv"]) & (torch.hypot(s.A.vx, s.A.vy) * sc > 1.) & ~carried & fh & (fr >= 2)
        if o["own"]: tx = (X + sc * s.A.vx / 2 - .5).round(), (Y + sc * s.A.vy / 2 - .5).round(); cv = M.fetch(P4.dil(carried, o.get('od', 2)).float(), *tx); left = left & (cv > .5)
        if o.get('grow', 1): left = P4.dil(left, o.get('grow', 1)) & ~carried & fh & (fr >= 2)
        base = R.final(s.Q, sc, hold=(1., -2., 2)); u = lambda z: z.repeat_interleave(2, 0).repeat_interleave(2, 1); X, Y, W, H = M.X, M.Y, M.W, M.H
        if o["rem"]: left = left & (box((M.half(base) / 4 - s.ha).abs(), 1) < o["rem"])
        A = M.cat(s.a, (X - sc * u(ax)).clamp(.5, W - .5), (Y - sc * u(ay)).clamp(.5, H - .5)); B = M.cat(s.b, (X - (1 - sc) * u(fx)).clamp(.5, W - .5), (Y - (1 - sc) * u(fy)).clamp(.5, H - .5)); z = torch.where(u(carried), A, torch.where(u(left), B, base))
        if o.get("nob"):                                    # no finished B: copy the first place BEHIND the thing that is not vacated (as the fast-object path takes a neighbour)
            L = torch.hypot(s.A.vx, s.A.vy).clamp(min=1e-3); dx, dy = s.A.vx / L, s.A.vy / L; sx, sy, todo = X[::2, ::2] * 0, X[::2, ::2] * 0, left.clone(); hx, hy = torch.arange(w, device=ax.device)[None] * 1., torch.arange(h, device=ax.device)[:, None] * 1.
            for k in range(1, 49):
                px, py = (hx - k * dx).round(), (hy - k * dy).round(); free = todo & (M.fetch(left.float(), px, py) < .5); sx, sy = torch.where(free, -k * dx, sx), torch.where(free, -k * dy, sy); todo &= ~free
            keep = torch.where(u(carried), A, base); z = torch.where(u(left & ~todo), M.fetch(keep, (X - .5 + 2 * u(sx)).round(), (Y - .5 + 2 * u(sy)).round()), keep)
        return (z, dict(hold=~carried & ~left, carried=carried, left=left)) if parts else z
