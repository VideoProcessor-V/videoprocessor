"""score.py <module> [case ...]: runs <module>.draw(A, B, fwd, bwd, s) on every case and measures against the exact picture. Example: python score.py current
edge   = mean misplacement of the bright thing's edges in px (area of wrong pixels / edge length); 95% and worst over the lines that cross it
broken = share of lines whose number of bright runs is not that of the truth (a strip, a gap, a piece)
still  = the same distance measured against A unmoved: for a thin thing, "edge" OR "still" near 0 on ALL lines is good (moved whole, or whole unmoved); both large = in pieces
mixed  = share of pixels that are neither A's nor B's grain alone (grain cases): variance of the grain layer against one frame's
back   = mean error of the background away from the thing, 10-bit codes"""
import sys, glob, os, time, importlib, numpy as np
D = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, D)
def lines(P, up): b = P > 540; b = b.T if up else b; return b
def runs(b): return (b[:, 1:] & ~b[:, :-1]).sum(1) + b[:, 0]
def measure(O, T, A, up, thing):
    t, o, a = lines(T, up), lines(O, up), lines(A, up); use = t.any(1); use &= runs(t) > 0; dist = lambda q: (o[use] != q[use]).sum(1) / (2. * np.maximum(runs(t)[use], 1)); e, st = dist(t), dist(a)
    far = ~(np.abs(T - A) > 60) & (T < 400) & (O < 540); return e.mean(), np.percentile(e, 95), e.max(), (runs(o)[use] != runs(t)[use]).mean(), np.minimum(e, st).max(), np.abs(O - T)[far].mean()
def one(a):
    m, f = a; mod = importlib.import_module(m); z = np.load(f); A, B = z["A"].astype(np.float32), z["B"].astype(np.float32); out = []
    for s, T in zip(z["shifts"], z["truth"]):
        t0 = time.time(); O = np.asarray(mod.draw(A, B, z["fwd"].astype(np.float32), z["bwd"].astype(np.float32), float(s)), np.float32); r = measure(O, T.astype(np.float32), A, bool(z["up"]), None)
        out.append("%-22s %5.1f | %6.2f %6.2f %6.2f | %5.0f%% | %7.2f | %5.1f | %5.1f" % (os.path.basename(f)[:-4], s, r[0], r[1], r[2], 100 * r[3], r[4], r[5], time.time() - t0))
    return out
if __name__ == "__main__":
    from multiprocessing import Pool
    want = sys.argv[2:]; F = [f for f in sorted(glob.glob(D + "/cases/*.npz")) if not want or any(w in f for w in want)]
    print("%-22s %5s | %6s %6s %6s | %6s | %7s | %5s | %5s" % ("case", "shift", "edge", "95%", "worst", "broken", "in piec", "back", "s"))
    with Pool(3) as p:
        for r in p.imap(one, [(sys.argv[1], f) for f in F]): print("\n".join(r), flush=True)
