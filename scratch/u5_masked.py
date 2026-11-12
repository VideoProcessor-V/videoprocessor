# U5-MEASURE scratch scorer (not product code): per-zone psnr_Y / ssim_Y / lpips of each arm vs the master-derived reference.
# Zones (from the REFERENCE): edge = eval_metrics.near_edge_zone zone; texture = artefact_headroom.masks()["tex"]; whole = every pixel.
# Modes:  score   --work W --geom G [--variants a,b]    -> W/u5_masked.csv  (variant, pic, master, zone, metric, value)
#         verdict --work W --csv W/u5_masked.csv --cnn cnn_artcnn,cnn_fsrcnnx --classical c_l4s,...,h5a,h5b,h5c [--boot 10000]
import argparse, csv, json, os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tools", "eval"))
sys.path.insert(0, os.path.join(ROOT, "tools", "scaling_sweep"))
import numpy as np
from scipy import ndimage
import eval_metrics as em
import artefact_headroom as ah
import sweep as sw

PEAK = 1023.0

def ssim_map(a, b, k1=0.01, k2=0.03, sigma=1.5, win=11):
    """The harness's SSIM map (eval_metrics.ssim, same window/constants), with the 5-px border dropped by the caller."""
    L = PEAK; c1, c2 = (k1 * L) ** 2, (k2 * L) ** 2
    trunc = ((win - 1) / 2) / sigma
    g = lambda x: ndimage.gaussian_filter(x, sigma, truncate=trunc, mode="reflect")
    ma, mb = g(a), g(b)
    saa, sbb, sab = g(a * a) - ma * ma, g(b * b) - mb * mb, g(a * b) - ma * mb
    return ((2 * ma * mb + c1) * (2 * sab + c2)) / ((ma ** 2 + mb ** 2 + c1) * (saa + sbb + c2))

_NET = {}
def lpips_map(ref, out):
    import torch, lpips
    if "n" not in _NET:
        torch.set_num_threads(2)
        n = lpips.LPIPS(net="alex", verbose=False, spatial=True); n.eval(); _NET["n"] = n
    n = _NET["n"]
    def rgb(y):
        g = np.clip((y - 64.0) / 876.0, 0, 1) * 2 - 1
        return torch.from_numpy(np.ascontiguousarray(np.repeat(g[None], 3, 0))).float()[None]
    with torch.no_grad():
        m = n(rgb(ref), rgb(out), normalize=False)[0, 0].numpy()
    return m   # (H', W') at full resolution (lpips upsamples)

def zones(ref):
    edge, _ = em.near_edge_zone(ref, 10)
    return {"edge": edge, "texture": ah.masks(ref, 0.0)["tex"], "whole": np.ones(ref.shape, bool)}

def ref_frame(work, g, idx):
    w, h = g["out"]; fb = w * h * 3
    with open(os.path.join(work, "ref", g["id"] + ".yuv"), "rb") as f:
        f.seek(fb * idx)
        return np.frombuffer(f.read(w * h * 2), "<u2").reshape(h, w).astype(np.float64)

def score(a):
    plan = json.load(open(os.path.join(a.work, "plan.json")))
    g = next(x for x in plan["geoms"] if x["id"] == a.geom)
    variants = a.variants.split(",") if a.variants else sorted({j["variant"] for j in plan["jobs"] if j["geom"] == g["id"] and j["final"]})
    out = os.path.join(a.work, "u5_masked.csv")
    have = set()
    if os.path.exists(out):
        for r in csv.DictReader(open(out)): have.add((r["variant"], r["pic"]))
    new = not os.path.exists(out)
    f = open(out, "a", newline=""); wtr = csv.writer(f)
    if new: wtr.writerow(["variant", "pic", "master", "zone", "metric", "value", "n_px"])
    pad = 5
    for p in g["pics"]:
        ref = ref_frame(a.work, g, p["offset"]); zs = zones(ref)
        for v in variants:
            if (v, p["tag"]) in have: continue
            rows = {t: png for t, i, png in sw.result_rows(next(os.path.join(j["dir"], "result.txt") for j in plan["jobs"] if j["geom"] == g["id"] and j["variant"] == v and j["final"]))}
            if p["tag"] not in rows: print("MISSING", v, p["tag"]); continue
            c = sw.png_to_luma_codes(rows[p["tag"]]).astype(np.float64)
            e2 = (c - ref) ** 2
            sm = ssim_map(ref, c)[pad:-pad, pad:-pad]
            lm = lpips_map(ref, c)
            for z, m in zs.items():
                n = int(m.sum())
                if n == 0: continue
                mse = float(e2[m].mean())
                wtr.writerow([v, p["tag"], p["master"], z, "psnr_Y", 10 * np.log10(PEAK ** 2 / mse) if mse > 0 else 99.0, n])
                wtr.writerow([v, p["tag"], p["master"], z, "ssim_Y", float(sm[m[pad:-pad, pad:-pad]].mean()), n])
                wtr.writerow([v, p["tag"], p["master"], z, "lpips", float(lm[m].mean()) if lm.shape == m.shape else float("nan"), n])
            f.flush(); print("scored", v, p["tag"], flush=True)
    f.close()

def load(csv_path):
    d = {}
    for r in csv.DictReader(open(csv_path)):
        d.setdefault((r["variant"], r["zone"], r["metric"]), {})[r["pic"]] = (r["master"], float(r["value"]))
    return d

def verdict(a):
    d = load(a.csv)
    rng = np.random.default_rng(1)
    sign = {"psnr_Y": +1, "ssim_Y": +1, "lpips": -1}   # + = higher is better; lpips lower is better
    out = []
    summ = sw.summarise
    def best(vs, z, m):
        sc = {v: np.mean([x for _, x in d[(v, z, m)].values()]) for v in vs if (v, z, m) in d}
        return max(sc, key=lambda v: sign[m] * sc[v]) if sc else None
    cnn, cls = a.cnn.split(","), a.classical.split(",")
    lines = []
    for z in ("edge", "texture", "whole"):
        for m in ("psnr_Y", "ssim_Y", "lpips"):
            c, k = best(cnn, z, m), best(cls, z, m)
            if not c or not k: continue
            pc, pk = d[(c, z, m)], d[(k, z, m)]
            tags = sorted(pc)
            dv = np.array([sign[m] * (pc[t][1] - pk[t][1]) for t in tags])   # + = CNN better
            boots = np.array([dv[rng.integers(0, len(dv), len(dv))].mean() for _ in range(a.boot)])
            lo, hi = np.percentile(boots, [2.5, 97.5])
            masters = sorted({pc[t][0] for t in tags})
            per = {mm: float(np.mean([dv[i] for i, t in enumerate(tags) if pc[t][0] == mm])) for mm in masters}
            aa = None
            if ("ctrl_ewa", z, m) in d and ("aa_ewa", z, m) in d:
                aa = abs(np.mean([x for _, x in d[("ctrl_ewa", z, m)].values()]) - np.mean([x for _, x in d[("aa_ewa", z, m)].values()]))
            same = all(np.sign(v) == np.sign(dv.mean()) for v in per.values())
            lines.append((z, m, c, k, float(dv.mean()), float(lo), float(hi), per, aa, same, bool(abs(dv.mean()) > (aa if aa is not None else 0)), bool(lo > 0 or hi < 0)))
    print("zone | metric | best CNN | best classical | delta (+=CNN better) | boot95 lo | hi | per master | A/A | same sign | > A/A | CI excludes 0")
    for l in lines:
        print(" | ".join(f"{x:.5g}" if isinstance(x, float) else (json.dumps({k: round(v, 5) for k, v in x.items()}) if isinstance(x, dict) else str(x)) for x in l))

if __name__ == "__main__":
    ap = argparse.ArgumentParser(); ap.add_argument("mode", choices=["score", "verdict"])
    ap.add_argument("--work", default=r"D:\codex\scaling-sweep-u5"); ap.add_argument("--geom", default="s2_up_1920x1080_3840x2160")
    ap.add_argument("--variants", default=""); ap.add_argument("--csv", default="")
    ap.add_argument("--cnn", default="cnn_artcnn,cnn_fsrcnnx"); ap.add_argument("--classical", default="c_l4s,c_ewalanczos,c_lanczos,c_catmull,h5a,h5b,h5c,ctrl_ewa")
    ap.add_argument("--boot", type=int, default=10000)
    a = ap.parse_args()
    score(a) if a.mode == "score" else verdict(a)
