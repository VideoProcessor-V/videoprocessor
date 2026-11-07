# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
# Builds the S-16a in-situ report. Usage: python -I s16a_report.py S16a-insitu.csv S16-microbench-raw.csv out.md
import csv, sys, math

BW, PEAK = 192.0, 7600.0   # laptop GB/s, GFLOPS
rows = []
adapter = "?"
for line in open(sys.argv[1]):
    if line.startswith("# adapter:"):
        adapter = line.split(":", 1)[1].strip()
ok_end = open(sys.argv[1]).read().rstrip().endswith("# END")
rows = list(csv.DictReader(l for l in open(sys.argv[1]) if not l.startswith("#")))
S16 = list(csv.DictReader(open(sys.argv[2])))

def cell(kernel, mode, n):
    for r in rows:
        if r["kernel"] == kernel and r["mode"] == mode and (r.get("n") or "").strip() == str(n):
            return r
    return None
def safe_div(a, b): return a / b if b else float("nan")

def f(r, k):
    try: return float(r[k]) if r else float("nan")
    except (ValueError, KeyError, TypeError): return float("nan")

out = []
w = out.append
w("# S-16a in-situ pass-overhead ladder (libplacebo pl_dispatch on the render-thread path)\n")
w("Adapter: %s. Test: PassOverheadLadderGpuTests (src/VP-V/tests), branch td/s0-bench. Each pass = pl_dispatch_begin + pl_shader_custom + pl_dispatch_compute "
  "(shader generation and cache lookup included in CPU wall), GPU time from pl_timer. 'tight' = bursts back to back; 'gap' = idle to a 41.7 ms period between bursts (4K24 clock-state emulation). "
  "Median of 60 (tight) / 30 (gap) bursts after 4 warm-up. Kernel: trivial R16F read+write ping-pong.\n" % adapter)
if not ok_end:
    w("**WARNING: the csv has no END marker - the run did not complete; numbers below are partial.**\n")

# 1 ladder
w("## 1. Ladder: per-pass cost vs N (4K frame: quarter 960x540, half 1920x1080, full 3840x2160)\n")
w("| res | N | CPU us/dispatch tight | CPU us/dispatch gap | GPU ms/pass tight | GPU ms/pass gap | gap/tight GPU | burst wall ms (gap) | timer results |")
w("|---|---|---|---|---|---|---|---|---|")
for res in ("tiny64", "quarter", "half", "full"):
    for n in (1, 4, 8, 16, 32):
        t, g = cell("trivial_" + res, "tight", n), cell("trivial_" + res, "gap", n)
        if not t or not g: continue
        w("| %s | %d | %.1f | %.1f | %.4f | %.4f | %.2f | %.3f | %s |" % (res, n, f(t, "cpu_us_per_dispatch_med"), f(g, "cpu_us_per_dispatch_med"),
            f(t, "gpu_ms_per_pass_med"), f(g, "gpu_ms_per_pass_med"), safe_div(f(g, "gpu_ms_per_pass_med"), f(t, "gpu_ms_per_pass_med")), f(g, "burst_wall_ms_med"), g["timer_results_med"]))
fq = cell("trivial_quarter", "tight", 1)
w("\nFirst call (shader generation + D3D11 compile, once per kernel): %.1f ms (quarter res trivial kernel), i.e. an fxc hitch per new pass variant.\n" % f(fq, "first_call_ms"))

# fixed per-pass numbers: intercept of a linear fit of per-pass GPU time vs pixel count (64x64 .. 4K), N=32 rungs
def fit_intercept(mode):
    pts = []
    for res, px in (("tiny64", 64 * 64), ("quarter", 960 * 540), ("half", 1920 * 1080), ("full", 3840 * 2160)):
        r = cell("trivial_" + res, mode, 32)
        if r and f(r, "gpu_ms_per_pass_med") == f(r, "gpu_ms_per_pass_med"):
            pts.append((px, f(r, "gpu_ms_per_pass_med")))
    if len(pts) < 2: return float("nan"), float("nan")
    n = len(pts); sx = sum(p[0] for p in pts); sy = sum(p[1] for p in pts)
    sxx = sum(p[0] * p[0] for p in pts); sxy = sum(p[0] * p[1] for p in pts)
    slope = (n * sxy - sx * sy) / (n * sxx - sx * sx)
    return (sy - slope * sx) / n, slope
(icpt_t, slope_t), (icpt_g, slope_g) = fit_intercept("tight"), fit_intercept("gap")
q32t, q32g = cell("trivial_quarter", "tight", 32), cell("trivial_quarter", "gap", 32)
t64t, t64g = cell("trivial_tiny64", "tight", 32), cell("trivial_tiny64", "gap", 32)
cpu_fixed_t, cpu_fixed_g = f(t64t, "cpu_us_per_dispatch_med"), f(t64g, "cpu_us_per_dispatch_med")
gpu_fixed_t, gpu_fixed_g = icpt_t, icpt_g
w("## 2. Fixed cost per pass (N=32)\n")
w("| | tight | gap |\n|---|---|---|")
w("| CPU wall per pass (us, render thread: shader gen + dispatch; 64x64 rung) | %.1f | %.1f |" % (cpu_fixed_t, cpu_fixed_g))
w("| GPU fixed per pass: intercept of linear fit over 64x64..4K (us) | %.1f | %.1f |" % (gpu_fixed_t * 1000, gpu_fixed_g * 1000))
w("| GPU measured at 64x64 (us) | %.1f | %.1f |" % (f(t64t, "gpu_ms_per_pass_med") * 1000, f(t64g, "gpu_ms_per_pass_med") * 1000))
w("| GPU time per trivial quarter-res pass (us) | %.1f | %.1f |" % (f(q32t, "gpu_ms_per_pass_med") * 1000, f(q32g, "gpu_ms_per_pass_med") * 1000))
w("| fit slope (ns per megapixel) | %.0f | %.0f |" % (slope_t * 1e12, slope_g * 1e12))
w("| B.5 planned per-pass overhead (us) | 30 laptop / 15 3090 | |")
w("| S-16 standalone D3D11 (us): GPU gap / CPU enqueue | 2.2 / 2.2 | |\n")

# 3 calibration
w("## 3. Gather efficiency and calibration constants\n")
ft, fg = cell("trivial_full", "tight", 1), cell("trivial_full", "gap", 1)
def bw_eff(r, bytes_per_px, px):
    ms = f(r, "gpu_ms_per_pass_med")
    gbps = safe_div(bytes_per_px * px, ms * 1e-3) / 1e9
    return gbps, gbps / BW
W4K = 3840 * 2160
cp_t, cp_g = bw_eff(ft, 4, W4K), bw_eff(fg, 4, W4K)
w("| kernel | mode | GPU ms | achieved | fraction of laptop peak |\n|---|---|---|---|---|")
w("| copy R16F read+write, 4K (BW constant) | tight | %.4f | %.0f GB/s | %.2f x BW |" % (f(ft, "gpu_ms_per_pass_med"), cp_t[0], cp_t[1]))
w("| copy R16F read+write, 4K | gap | %.4f | %.0f GB/s | %.2f x BW |" % (f(fg, "gpu_ms_per_pass_med"), cp_g[0], cp_g[1]))
at, ag = cell("alu2048flop_1080p", "tight", 1), cell("alu2048flop_1080p", "gap", 1)
def alu_eff(r):
    ms = f(r, "gpu_ms_per_pass_med")
    g = safe_div(2048.0 * 1920 * 1080, ms * 1e-3) / 1e9
    return g, g / PEAK
a_t, a_g = alu_eff(at), alu_eff(ag)
w("| ALU kernel 8 independent FMA chains, 2048 flop/px, 1080p (peak constant) | tight | %.4f | %.0f GFLOPS | %.2f x peak |" % (f(at, "gpu_ms_per_pass_med"), a_t[0], a_t[1]))
w("| ALU kernel | gap | %.4f | %.0f GFLOPS | %.2f x peak |" % (f(ag, "gpu_ms_per_pass_med"), a_g[0], a_g[1]))
gt_, gg_ = cell("gather16_50pct_full", "tight", 1), cell("gather16_50pct_full", "gap", 1)
gb_t, gb_g = bw_eff(gt_, 4, W4K / 2), bw_eff(gg_, 4, W4K / 2)
gfl_t = safe_div(16 * 4 * W4K / 2, f(gt_, "gpu_ms_per_pass_med") * 1e-3) / 1e9
w("| gather 16-tap R16F, 50%% tiles, 4K (ideal 4 B/px traffic) | tight | %.4f | %.0f GB/s (+%.0f GFLOPS tap math) | %.2f x BW; %.2f of the copy kernel |" % (f(gt_, "gpu_ms_per_pass_med"), gb_t[0], gfl_t, gb_t[1], gb_t[0] / cp_t[0]))
w("| gather | gap | %.4f | %.0f GB/s | %.2f x BW; %.2f of the copy kernel |" % (f(gg_, "gpu_ms_per_pass_med"), gb_g[0], gb_g[1], gb_g[0] / cp_g[0]))
ut, ug = cell("VP_GpuRgbUnpack_R210_4k", "tight", 1), cell("VP_GpuRgbUnpack_R210_4k", "gap", 1)
ub_t, ub_g = bw_eff(ut, 14, W4K), bw_eff(ug, 14, W4K)
w("| existing VP pass GpuRgbUnpack R210 4K (ideal 14 B/px) | tight | %.4f | %.0f GB/s | %.2f x BW |" % (f(ut, "gpu_ms_per_pass_med"), ub_t[0], ub_t[1]))
w("| existing VP pass GpuRgbUnpack | gap | %.4f | %.0f GB/s | %.2f x BW; CPU wall %.0f us/call |" % (f(ug, "gpu_ms_per_pass_med"), ub_g[0], ub_g[1], f(ug, "cpu_us_per_dispatch_med")))
w("\nCalibration constants measured here: bandwidth-bound kernels reach about %.2f x BW (tight) / %.2f x BW (gap) of the 192 GB/s peak; ALU-bound about %.2f x peak (tight) / %.2f x peak (gap). "
  "The planner's 0.6 x BW / 0.25 x peak are %s.\n" % (cp_t[1], cp_g[1], a_t[1], a_g[1],
  "consistent" if 0.4 <= cp_g[1] <= 0.8 and 0.15 <= a_g[1] <= 0.4 else "NOT consistent - revisit"))

# NaN guard: any missing/NaN headline value makes the report say so instead of printing garbage
missing = [k for k, v in (("cpu_fixed", cpu_fixed_g), ("gpu_fixed", gpu_fixed_g), ("copy_bw", cp_t[1]), ("alu", a_t[1]), ("gather", gb_t[1])) if v != v]
if missing:
    w("**WARNING: missing/NaN values: %s - affected rows are unreliable.**\n" % ", ".join(missing))
# 4 multipliers
w("## 4. Multipliers versus the standalone table (S-16)\n")
clock = [safe_div(f(fg, "gpu_ms_per_pass_med"), f(ft, "gpu_ms_per_pass_med")), safe_div(f(gg_, "gpu_ms_per_pass_med"), f(gt_, "gpu_ms_per_pass_med")), safe_div(f(ag, "gpu_ms_per_pass_med"), f(at, "gpu_ms_per_pass_med"))]
clock = [c for c in clock if c == c and c > 0]
clock_mult = math.exp(sum(math.log(c) for c in clock) / len(clock)) if clock else float("nan")
w("- Clock-state multiplier (gap / tight GPU time; copy 4K, gather, ALU): %s; geometric mean %.2f. Applies to every standalone GPU number measured tight." % (", ".join("%.2f" % c for c in clock), clock_mult))
w("- Fixed GPU per pass in situ: %.1f us tight / %.1f us gap versus 2.2 us standalone gap (x%.1f / x%.1f)." % (gpu_fixed_t * 1000, gpu_fixed_g * 1000, gpu_fixed_t * 1000 / 2.2, gpu_fixed_g * 1000 / 2.2))
w("- CPU wall per pass in situ: %.1f us tight / %.1f us gap versus 2.2 us standalone D3D11 enqueue (x%.0f / x%.0f); B.5 allowed 15-30 us." % (cpu_fixed_t, cpu_fixed_g, cpu_fixed_t / 2.2, cpu_fixed_g / 2.2))
w("")

# 5 revised totals
def s16(res, fam):
    for r in S16:
        if r["res"] == res and r["family"] == fam and r["step"] == "ALL":
            return float(r["gpu_med_ms"])
    return float("nan")
base = {}
for res in ("1920x1080", "3840x2160"):
    chain = s16(res, "CHAIN_stage0_fused") - s16(res, "CHAIN_hosts_only")
    anch = (s16(res, "P11_deband") + s16(res, "P13_cfl_fit")) / 48.0
    base[res] = chain + anch
ratio3090 = {"1920x1080": 0.164 / 0.452, "3840x2160": 0.709 / 1.775}   # S16 3090 [estimate] / laptop, chain + anchor amortised
NP = 12
# The S-16 chain was timed as one interval and already contains a ~2.2 us dispatch gap per pass, so only the excess is added.
add_gpu = NP * max(0.0, gpu_fixed_g * 1000 - 2.2) / 1000.0 if gpu_fixed_g == gpu_fixed_g else float("nan")
cpu_add = NP * cpu_fixed_g / 1000.0
w("## 5. Revised stage-0 totals per source frame (ms)\n")
w("Revised GPU = standalone chain (S-16, incl. anchor 11+13 / 48) x clock multiplier %.2f + %d passes x (in-situ fixed GPU %.1f us - 2.2 us). Render-thread CPU for the %d dispatches is separate: %.2f ms (gap-mode CPU wall, %.1f us x %d). 3090 = S-16 [estimate] ratio applied to the same method, fixed per-pass costs unchanged [estimate].\n" % (clock_mult, NP, gpu_fixed_g * 1000, NP, cpu_add, cpu_fixed_g, NP))
w("| | Laptop 1080p | Laptop 4K | 3090 1080p [estimate] | 3090 4K [estimate] |\n|---|---|---|---|---|")
rv = {k: base[k] * clock_mult + add_gpu for k in base}
r3 = {k: base[k] * ratio3090[k] * clock_mult + add_gpu for k in base}
w("| standalone S-16 (chain + anchor/48) | %.3f | %.3f | %.3f | %.3f |" % (base["1920x1080"], base["3840x2160"], base["1920x1080"] * ratio3090["1920x1080"], base["3840x2160"] * ratio3090["3840x2160"]))
w("| revised GPU in situ | %.3f | %.3f | %.3f | %.3f |" % (rv["1920x1080"], rv["3840x2160"], r3["1920x1080"], r3["3840x2160"]))
w("| revised GPU + render-thread CPU wall | %.3f | %.3f | %.3f | %.3f |" % (rv["1920x1080"] + cpu_add, rv["3840x2160"] + cpu_add, r3["1920x1080"] + cpu_add, r3["3840x2160"] + cpu_add))
w("| B.6 cap | ~1.0 | 1.5 | 3.0 | 3.0 |")
w("")
w("## 6. Not measurable here\n")
w("- Route (c), an in-session measurement inside a running VP 4K24 session: BLOCKED on the render-thread GPU-work hook (R-a, doc 70 wave 3); no existing VP-V hook or env diagnostic hosts GPU passes on the render thread without editing Bill files. The gap-mode emulation above (41.7 ms period, Sleep between bursts) replaces it. A real session also has libplacebo's own passes, the swapchain present and other GPU clients interleaved, which this test does not.")
w("- The 3090 (cinema PC) is not reachable: every 3090 figure is an [estimate] from the laptop numbers (fixed per-pass costs assumed unchanged).")
w("- The 'known-cost P10 split' pass does not exist as a callable VP pass in the test build; GpuRgbUnpack (R210, 4K) is the existing VP pass used instead, with ideal-traffic bandwidth as its yardstick.")
w("- pl_timer results are per-pass GPU time (the 'timer results' column should equal N); fxc compile hitches are reported only as the first-call time.")
w("")
w("<!-- S16A-END -->")
open(sys.argv[3], "w", encoding="utf-8").write("\n".join(out) + "\n")
print("\n".join(out))
