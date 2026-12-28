"""score3.py = score2.py on cases3 (round 3): score3.py <module> [case ...]: people-like things (several shades, low contrast, limbs) with exact truth. Runs <module>.draw(A, B, fwd, bwd, s).
removed = share of the judder removed (error against truth, compared with A unmoved)
holes   = share of the thing's pixels over 40 codes wrong, 2 px at every outline left out: flakes, wrong pieces
ghost   = share of the pixels around the thing (not covered by it in the truth) over 40 codes wrong: a second copy, old remains
pieces  = number of separate wrong patches of 12 px or more on or around the thing
today = the player's warp (current.py) under the same measures: python score3.py current"""
import sys, glob, os, time, importlib, numpy as np
D = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, D)
def grow(m, r):
    for _ in range(r):
        q = m.copy(); q[1:] |= m[:-1]; q[:-1] |= m[1:]; q[:, 1:] |= m[:, :-1]; q[:, :-1] |= m[:, 1:]; m = q
    return m
def patches(m, least=12):
    lab = np.where(m, np.arange(1, m.size + 1).reshape(m.shape), 0)
    while True:
        q = lab.copy(); q[1:] = np.maximum(q[1:], lab[:-1]); q[:-1] = np.maximum(q[:-1], lab[1:]); q[:, 1:] = np.maximum(q[:, 1:], lab[:, :-1]); q[:, :-1] = np.maximum(q[:, :-1], lab[:, 1:]); q[~m] = 0
        if (q == lab).all(): break
        lab = q
    return int((np.unique(lab[lab > 0], return_counts=True)[1] >= least).sum()) if m.any() else 0
def one(a):
    m, f = a; mod = importlib.import_module(m); z = np.load(f); A, B = z["A"].astype(np.float32), z["B"].astype(np.float32); out = []; b = 24
    for i, s in enumerate(z["shifts"]):
        t0 = time.time(); T = z["truth"][i].astype(np.float32); O = np.asarray(mod.draw(A, B, z["fwd"].astype(np.float32), z["bwd"].astype(np.float32), float(s)), np.float32); dt = time.time() - t0
        L = z["mask"][i]; edge = np.zeros(L.shape, bool); edge[1:] |= L[1:] != L[:-1]; edge[:, 1:] |= L[:, 1:] != L[:, :-1]; edge = grow(edge, 2); th = L > 0; e = np.abs(O - T); W = e > 40; cut = np.zeros_like(th); cut[b:-b, b:-b] = True
        ins = th & ~edge & cut; near = grow(th, 48) & ~th & ~edge & cut; rem = 100 * (1 - e[cut].sum() / np.abs(A - T)[cut].sum())
        out.append("%-16s %4.1f | %7.1f | %6.2f%% | %6.2f%% | %4d | %5.1f" % (os.path.basename(f)[:-4], s, rem, 100 * W[ins].mean(), 100 * W[near].mean(), patches(W & (ins | near)), dt))
    return out
if __name__ == "__main__":
    want = sys.argv[2:]; F = [f for f in sorted(glob.glob(D + "/cases3/*.npz")) if not want or any(w in f for w in want)]
    print("%-16s %4s | %7s | %7s | %7s | %4s | %5s" % ("case", "s", "removed", "holes", "ghost", "pcs", "sec"))
    for f in F: print("\n".join(one((sys.argv[1], f))), flush=True)
