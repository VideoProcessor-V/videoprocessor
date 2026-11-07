# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
# Builds the S-16 results markdown from td_bench raw CSV. Usage: python -I s16_report.py raw.csv out.md
import csv, sys

BW_L, BW_3090, FP_L, FP_3090 = 192.0, 936.0, 7.6, 35.6
S_BW, S_MID, S_LO, S_HI = BW_3090 / BW_L, 3.0, 1.5, FP_3090 / FP_L

rows = list(csv.DictReader(open(sys.argv[1])))
def get(res, fam, step="ALL"):
    for r in rows:
        if r["res"] == res and r["family"] == fam and r["step"] == step:
            return r
    raise KeyError((res, fam, step))
def ms(res, fam): return float(get(res, fam)["gpu_med_ms"])
def gbps(res, fam): return float(get(res, fam)["GBps"])
def nd(res, fam): return int(get(res, fam)["ndisp"])
GAP_US = {r["res"]: float(r["gpu_med_ms"]) for r in rows if r["step"] == "gpu_gap_us_per_dispatch"}

def scale(res, fam, t):
    """3090 estimate from laptop time t of family fam: fixed ramp unchanged, rest by bound class. Returns (best, lo, hi, cls)."""
    ramp = nd(res, fam) * GAP_US[res] / 1000.0
    ramp = min(ramp, t * 0.9)
    frac = gbps(res, fam) / BW_L
    if frac >= 0.5: s, cls = S_BW, "bandwidth"
    else: s, cls = S_MID, "latency/ALU (S=%.1f, range %.1f-%.1f)" % (S_MID, S_LO, S_HI)
    f = lambda S: ramp + (t - ramp) / S
    return f(s), f(S_LO if cls != "bandwidth" else S_BW * 0.7), f(S_HI if cls != "bandwidth" else S_BW), cls

# plan: (3090 1080, 3090 4K, laptop 1080, laptop 4K); ranges use midpoint
P = {
 "1 coding evidence+hash (fused extra)": (0.01, 0.03, 0.05, 0.15),
 "1s coding evidence+hash (standalone)": (0.03, 0.05, 0.08, 0.2),
 "3 TrailCompose": (0.01, 0.02, 0.03, 0.06),
 "4 Field-A verify + P3r": (0.03, 0.08, 0.08, 0.25),
 "5 Lighting fit": (0.01, 0.02, 0.03, 0.06),
 "8 Lighting layer+DECIDE+deltas": (0.03, 0.08, 0.06, 0.25),
 "10 Render apply fused w/ grain (extra)": (0.01, 0.03, 0.03, 0.1),
 "10s Render apply standalone": (0.03, 0.08, 0.1, 0.35),
 "11 Anchor deband filter-then-clamp": (0.1, 0.45, 0.4, 2.25),
 "13 CfL coefficients (fast GF)": (0.08, 0.3, 0.4, 1.5),
 "17 CfL carry apply": (0.01, 0.04, 0.04, 0.15),
}
# (label, measured fn(res)->(t, family for scaling))
def extra(fused, host):
    return lambda res: (ms(res, fused) - ms(res, host), fused)
def alone(fam): return lambda res: (ms(res, fam), fam)
M = {
 "1 coding evidence+hash (fused extra)": extra("P01_fused", "P01_host_only"),
 "1s coding evidence+hash (standalone)": alone("P01_standalone"),
 "3 TrailCompose": alone("P03_trail"),
 "4 Field-A verify + P3r": alone("P04_fieldA"),
 "5 Lighting fit": alone("P05_lighting"),
 "8 Lighting layer+DECIDE+deltas": alone("P08_delta"),
 "10 Render apply fused w/ grain (extra)": extra("P10_fused", "P10_host_grain"),
 "10s Render apply standalone": alone("P10_standalone"),
 "11 Anchor deband filter-then-clamp": alone("P11_deband"),
 "13 CfL coefficients (fast GF)": alone("P13_cfl_fit"),
 "17 CfL carry apply": alone("P17_cfl_apply"),
}
def verdict(r):
    if r > 2.0: return "NO (%.1fx over)" % r
    if r < 0.5: return "yes (cheaper, %.2fx)" % r
    return "yes"

out = []
w = out.append
w("# S-16 stage-0 GPU microbenchmark results\n")
w("Laptop = RTX 3050 Ti Laptop GPU (D3D11 compute, timestamp queries, median of 300 iterations after 60 warm-up, 3-slot input ring, mains power). "
  "3090 numbers are **[estimate]** scaled from the measured laptop number: a fixed per-dispatch ramp (measured, %.1f us) stays, the rest is divided by 4.9 (bandwidth-bound: achieved >= 50%% of 192 GB/s) or by 3.0 (latency/ALU-bound; range 1.5-4.7). "
  "Plan value = doc 71 B.5 (range midpoints used for pass 11). Ratio = measured laptop / planned laptop; 'within 2x' = ratio <= 2 (cheaper than plan counts as yes).\n" % GAP_US["1920x1080"])
w("| Pass | Laptop 1080p ms | Laptop 4K ms | 3090 1080p [estimate] | 3090 4K [estimate] | B.5 laptop 1080p / 4K | B.5 3090 1080p / 4K | ratio 1080p / 4K | within 2x |")
w("|---|---|---|---|---|---|---|---|---|")
res_l = ("1920x1080", "3840x2160")
meas, est = {}, {}
for k in P:
    ms_l, e3 = [], []
    for res in res_l:
        t, fam = M[k](res); ms_l.append(t)
        b, lo, hi, cls = scale(res, fam, t) if t > 0 else (0, 0, 0, "")
        e3.append((b, lo, hi))
    meas[k], est[k] = ms_l, e3
    p = P[k]; r1, r2 = ms_l[0] / p[2], ms_l[1] / p[3]
    w("| %s | %.3f | %.3f | %.3f (%.3f-%.3f) | %.3f (%.3f-%.3f) | %.2f / %.2f | %.2f / %.2f | %.2f / %.2f | %s / %s |" % (
        k, ms_l[0], ms_l[1], e3[0][0], min(e3[0][1:]), max(e3[0][1:]), e3[1][0], min(e3[1][1:]), max(e3[1][1:]),
        p[2], p[3], p[0], p[1], r1, r2, verdict(r1), verdict(r2)))
w("")
w("3090 within-2x of B.5 (estimate): " + "; ".join(
    "%s: %s/%s" % (k.split(" ")[0], verdict(est[k][0][0] / P[k][0]).split(" ")[0], verdict(est[k][1][0] / P[k][1]).split(" ")[0]) for k in P) + "\n")

# overheads
w("## Dispatch overhead\n")
w("| | 1080p | 4K | B.5 plan |\n|---|---|---|---|")
w("| GPU gap per added dependent dispatch (us) | %.2f | %.2f | 30 laptop / 15 3090 |" % (GAP_US["1920x1080"], GAP_US["3840x2160"]))
w("| single 1-group dispatch incl. timestamp ramp (ms) | %s | %s | |" % (get("1920x1080", "OVH", "nop1")["gpu_med_ms"], get("3840x2160", "OVH", "nop1")["gpu_med_ms"]))
cm = {r["res"]: r["gpu_med_ms"] for r in rows if r["step"] == "cpu_minimal_binding_us"}
c128 = {r["res"]: r["cpu_us_per_dispatch"] for r in rows if r["step"] == "nop128"}
w("| CPU cost per D3D11 dispatch, minimal binding (us) | %s | %s | (libplacebo/render-thread overhead NOT included) |" % (cm["1920x1080"], cm["3840x2160"]))
w("| CPU cost per D3D11 dispatch, full 21 SRV/8 UAV rebinding, queued (us) | %s | %s | |" % (c128["1920x1080"], c128["3840x2160"]))
nstage = 12
w("\nStage-0 chain has %d dispatches here: GPU gap total about %.3f ms laptop (%.3f ms 3090 [estimate], gap assumed unchanged) vs B.5 12 x 30 us = 0.36 ms laptop; CPU submit about %.3f ms at 2.3 us each.\n" % (
    nstage, nstage * GAP_US["3840x2160"] / 1000, nstage * GAP_US["3840x2160"] / 1000, nstage * 2.3 / 1000))

# stage 0 totals
w("## Stage-0 totals per source frame\n")
w("Stage 0 = passes 1 (fused extra), 3, 4, 5, 8, 10 (fused extra), 17, plus anchor passes 11 + 13 amortised over one I per 48 frames (24p, I every ~2 s). "
  "'Sum' adds the per-pass medians (each includes its own timestamp ramp); 'Chain' times the whole fused sequence in one interval minus the host-only passes (natural overlap/barrier behaviour).\n")
w("| | Laptop 1080p | Laptop 4K | 3090 1080p [estimate] | 3090 4K [estimate] |\n|---|---|---|---|---|")
stage_keys = ["1 coding evidence+hash (fused extra)", "3 TrailCompose", "4 Field-A verify + P3r", "5 Lighting fit",
              "8 Lighting layer+DECIDE+deltas", "10 Render apply fused w/ grain (extra)", "17 CfL carry apply"]
def tot(idx, src):
    return sum(src[k][idx] if src is meas else src[k][idx][0] for k in stage_keys)
anch = lambda src, idx: (src["11 Anchor deband filter-then-clamp"][idx] + src["13 CfL coefficients (fast GF)"][idx]) if src is meas else \
    (src["11 Anchor deband filter-then-clamp"][idx][0] + src["13 CfL coefficients (fast GF)"][idx][0])
sum_l = [tot(0, meas), tot(1, meas)]
am_l = [anch(meas, 0) / 48, anch(meas, 1) / 48]
sum_e = [tot(0, est), tot(1, est)]
am_e = [anch(est, 0) / 48, anch(est, 1) / 48]
chain_l = [ms(r, "CHAIN_stage0_fused") - ms(r, "CHAIN_hosts_only") for r in res_l]
chain_s = [ms(r, "CHAIN_stage0_standalone") for r in res_l]
chain_e = [scale(r, "CHAIN_stage0_fused", ms(r, "CHAIN_stage0_fused"))[0] - scale(r, "CHAIN_hosts_only", ms(r, "CHAIN_hosts_only"))[0] for r in res_l]
w("| Sum of passes (no anchor) | %.3f | %.3f | %.3f | %.3f |" % (sum_l[0], sum_l[1], sum_e[0], sum_e[1]))
w("| + anchor 11+13 amortised /48 | %.3f | %.3f | %.3f | %.3f |" % (sum_l[0] + am_l[0], sum_l[1] + am_l[1], sum_e[0] + am_e[0], sum_e[1] + am_e[1]))
w("| Chain, fused (minus hosts) | %.3f | %.3f | %.3f | %.3f |" % (chain_l[0], chain_l[1], chain_e[0], chain_e[1]))
w("| + anchor amortised | %.3f | %.3f | %.3f | %.3f |" % (chain_l[0] + am_l[0], chain_l[1] + am_l[1], chain_e[0] + am_e[0], chain_e[1] + am_e[1]))
w("| Chain, all-standalone passes (no fusion, hosts excluded) | %.3f | %.3f | - | - |" % tuple(chain_s))
w("| Anchor window peak (chain + 11 + 13 in one frame) | %.3f | %.3f | %.3f | %.3f |" % (chain_l[0] + anch(meas, 0), chain_l[1] + anch(meas, 1), chain_e[0] + anch(est, 0), chain_e[1] + anch(est, 1)))
w("| B.5 stage-0 total (planned) | ~0.7 (peak ~0.9) | ~1.4 (peak ~2.5) | ~0.35 | ~0.6 (0.5-1.2) |")
w("| B.6 cap | ~1.0 (true-res 1080p) | 1.5 | 3.0 at 4K | 3.0 |")
w("")
w("Raw per-step rows: S16-microbench-raw.csv (columns: gpu median/p10/p90, CPU enqueue us per dispatch, ideal bytes MB, achieved GB/s).")
open(sys.argv[2], "w", encoding="utf-8").write("\n".join(out) + "\n")
print("\n".join(out))
