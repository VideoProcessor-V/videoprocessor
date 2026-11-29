# Copyright(C) 2026 VP-V contributors
# SPDX-License-Identifier: GPL-3.0-only
"""TD v2 Step 0 report: per stream x arm x region class, from the harness per-cell dumps + prep labels.

Run: python -I report.py <run_id> [stream ...] [--out file.md]
Metrics (design note s6): region-masked dB gain per frame (10 log10 SSE_recv / SSE_out over the class cells), mean over
true-valley frames (also all / starved frames); capture = gain / gain(OR_true); worsened (99c P6) = share of valid
cells whose SSE rose > 10%; worst 5% (99c P2); 0.5-4 Hz flicker ratio of cell-mean error (99c P5); HF (Laplacian)
energy ratio out/received and out/master; chroma (Cb+Cr) gain; per-cell blind-vs-oracle c statistics.
"""
import json
import math
import os
import sys

import numpy as np

STREAMS = r"D:\testclips\td-step0\streams"
RUNS = r"D:\testclips\td-step0\runs"
CLASSES = ["all", "dark", "flat", "texture", "edge", "face", "moving", "still", "chroma_edge", "smooth_bright", "defocus"]
ORACLE = "OR_true"


def kv(path):
    d = {}
    for line in open(path):
        line = line.strip()
        if "=" in line:
            k, v = line.split("=", 1)
            d.setdefault(k, []).append(v)
    return d


def arm_config_lines(run):
    """'arm: preset kappa estimator ... | inputs | carry' per arm from run.txt (owner rule 11-28: config next to every number)."""
    out = []
    cfgs = {}
    for v in run.get("armcfg", []):
        name, rest = v.split(" ", 1)
        cfg = rest.split("cfg=[", 1)[1].rstrip("]") if "cfg=[" in rest else ""
        kv_ = dict(x.split("=", 1) for x in cfg.split() if "=" in x)
        kind = rest.split("kind=", 1)[1].split(" ", 1)[0] if "kind=" in rest else "?"
        refs = rest.split("refs=", 1)[1].split(" ", 1)[0] if "refs=" in rest else "?"
        path = rest.split("path=", 1)[1].split(" ", 1)[0] if "path=" in rest else "?"
        orc = rest.split("oracle=[", 1)[1].split("]", 1)[0] if "oracle=[" in rest else ""
        short = "%s preset=%s kappa=%s est=%s pool=%s/%s eb=%s a2e=%s anchored=%s dpb=%s lmOnly=%s 4k60levers=%s refs=%s path=%s" % (
            kind, kv_.get("preset"), kv_.get("kappa"), kv_.get("estimator"), kv_.get("bandDepPool"), kv_.get("poolR"),
            kv_.get("eb"), kv_.get("a2e"), kv_.get("anchored"), kv_.get("dpb"), kv_.get("lmOnly"), kv_.get("bilinear"), refs, path)
        if kind.startswith("oracle"):
            short += " oracle[" + orc + "]"
        cfgs[name] = short
    inputs = dict(v.split(" ", 1) for v in run.get("arminputs", []) if " " in v)
    carry = dict(v.split(" ", 1) for v in run.get("carry", []) if " " in v)
    io = {"chroma", "cdiag", "gpu", "true", "adj", "box444", "box444u", "box422"}  # outputs / references, not config changes
    for name in sorted(cfgs):
        parts = name.split("+")
        mods = [x for x in parts[1:] if x not in io]
        if parts[0] == "Off":
            point = "baseline (TD off)"
        elif parts[0] == "P0_prod":
            point = "INTENDED POINT" if not mods else "intended point + %d change(s): %s" % (len(mods), ", ".join(mods))
        elif parts[0].startswith("ORP_"):
            point = "oracle at the intended point" + ((" + " + ", ".join(mods)) if mods else "")
        else:
            point = "VARIANT (legacy Reference-preset arm, not the shipping point)"
        out.append("- %s [%s]: %s | inputs %s | %s" % (name, point, cfgs[name], inputs.get(name, "?"), carry.get(name, "")))
    return out


def role_lines(S, lab):
    """Role precision / recall vs the true peaks and reference availability per role source (blind_roles.csv of the run)."""
    path = os.path.join(S["rd"], "blind_roles.csv")
    if not os.path.exists(path):
        return []
    roles = {}
    for i, line in enumerate(open(path)):
        if i == 0:
            continue
        c = line.strip().split(",")
        if len(c) >= 2:
            roles[int(c[0])] = int(c[1])
    frames = lab["frames"]
    start, n = S["start"], S["nf"]
    true_pk = lambda t: 0 <= t < len(frames) and bool(frames[t]["true_peak"])
    blind_pk = lambda t: roles.get(t, 0) == 1
    ref_pk = lambda t: roles.get(t, 0) in (1, 2)
    out = []
    win = range(start, start + n)
    for name, pk in (("blind Peak roles (P0)", blind_pk), ("blind Peak + Reference roles (refsAll)", ref_pk), ("true peaks (oracle roles)", true_pk)):
        sel = [t for t in win if pk(t)]
        tp_ = sum(1 for t in sel if true_pk(t))
        tot_true = sum(1 for t in win if true_pk(t))
        two = one = none = 0
        for t in win:
            if pk(t):
                continue
            a = any(pk(j) for j in range(t - 1, t - 9, -1))
            b = any(pk(j) for j in range(t + 1, t + 7))
            two += a and b
            one += (a != b)
            none += not (a or b)
        out.append("%s: %d marked, precision %s, recall %s vs true peaks; non-marked frames: two-sided %d, one-sided %d, no reference %d" % (
            name, len(sel), ("%.0f%%" % (100.0 * tp_ / len(sel))) if sel else "-", ("%.0f%%" % (100.0 * tp_ / tot_true)) if tot_true else "-",
            two, one, none))
    return out


def load_stream(run_id, sid):
    rd = os.path.join(RUNS, run_id, sid)
    lab = json.load(open(os.path.join(STREAMS, sid, "labels.json")))
    cfg = {k: v[0] for k, v in kv(os.path.join(rd, "harness.cfg")).items()}
    start, n = int(cfg["window_start"]), int(cfg["window_len"])
    cw, ch = lab["cells_w"], lab["cells_h"]
    cls_all = np.fromfile(os.path.join(STREAMS, sid, "classes.u8"), np.uint8).reshape(-1, ch, cw)
    cls = cls_all[:n]
    frames = lab["frames"]
    tp = np.array([bool(frames[start + i]["true_peak"]) for i in range(n)])
    starved = np.array([bool(frames[start + i]["starved"]) for i in range(n)])
    ftype = [frames[start + i]["type"] for i in range(n)]
    rec = np.fromfile(os.path.join(rd, "recv.cells.f32"), np.float32)
    nf = rec.size // (ch * cw * 5)
    rec = rec[: nf * ch * cw * 5].reshape(nf, ch, cw, 5)
    arms = {}
    for fn in sorted(os.listdir(rd)):
        if fn.endswith(".cells.f32") and fn != "recv.cells.f32":
            a = np.fromfile(os.path.join(rd, fn), np.float32)
            m = a.size // (ch * cw * 4)
            arms[fn[:-len(".cells.f32")]] = a[: m * ch * cw * 4].reshape(m, ch, cw, 4)
    nf = min([nf] + [v.shape[0] for v in arms.values()])
    boxkind = {}
    rp = os.path.join(rd, "run.txt")
    if os.path.exists(rp):
        for line in open(rp):
            if line.startswith("arm=") and " box=" in line:
                name = line.split()[0][4:]
                bx = line.strip().split(" box=")[1]
                if bx not in ("0", "0u"):
                    boxkind[name] = bx
    bits = lab["class_bits"]
    masks = {}
    dpath = os.path.join(STREAMS, sid, "defocus.u8")
    dfc = None
    if os.path.exists(dpath):
        d = np.fromfile(dpath, np.uint8)
        if d.size >= nf * ch * cw:
            dfc = d[: (d.size // (ch * cw)) * ch * cw].reshape(-1, ch, cw)[:nf] > 0
    for c in CLASSES:
        if c == "all":
            masks[c] = np.ones((nf, ch, cw), bool)
        elif c == "still":
            masks[c] = (cls[:nf] & bits["moving"]) == 0
        elif c == "defocus":
            masks[c] = dfc if dfc is not None else np.zeros((nf, ch, cw), bool)
        else:
            masks[c] = (cls[:nf] & bits[c]) > 0
    return dict(lab=lab, cfg=cfg, rd=rd, start=start, nf=nf, boxkind=boxkind, rec=rec[:nf], arms={k: v[:nf] for k, v in arms.items()},
                masks=masks, tp=tp[:nf], starved=starved[:nf], ftype=ftype[:nf], fps=float(cfg["fps"]), has_defocus=dfc is not None)


def masked_gain(sr, so, m, frames):
    g = []
    for i in frames:
        a, b = sr[i][m[i]].sum(), so[i][m[i]].sum()
        if a > 0 and b > 0 and m[i].sum() > 0:
            g.append(10 * math.log10(a / b))
    return (float(np.mean(g)), len(g)) if g else (float("nan"), 0)


def flicker_ratio(rec_me, arm_me, fps):
    T = rec_me.shape[0]
    if T < 16:
        return float("nan")
    f = np.fft.rfftfreq(T, 1.0 / fps)
    band = (f >= 0.5) & (f <= 4.0)
    if not band.any():
        return float("nan")
    R = np.abs(np.fft.rfft(rec_me, axis=0)) ** 2
    A = np.abs(np.fft.rfft(arm_me, axis=0)) ** 2
    return float(A[band].sum() / max(R[band].sum(), 1e-12))


def box_metrics(S, arm):
    a, masks = S["arms"][arm], S["masks"]
    valley = [i for i in range(S["nf"]) if not S["tp"][i]]
    out = {}
    out["dBc_box_all"], _ = masked_gain(a[..., 3], a[..., 2], masks["all"], valley)
    for c in ("dark", "flat", "texture", "edge", "moving", "chroma_edge"):
        out["dBc_box_" + c], _ = masked_gain(a[..., 3], a[..., 2], masks[c], valley)
    return out


def arm_metrics(S, arm):
    rec, a, masks = S["rec"], S["arms"][arm], S["masks"]
    nf = S["nf"]
    valley = [i for i in range(nf) if not S["tp"][i]]
    allf = list(range(nf))
    starved = [i for i in valley if S["starved"][i]]
    sr, so = rec[..., 0], a[..., 0]
    out = {}
    for c in CLASSES:
        out["dB_" + c], out["n_" + c] = masked_gain(sr, so, masks[c], valley)
    out["dB_allframes"], _ = masked_gain(sr, so, masks["all"], allf)
    out["dB_starved"], out["n_starved"] = masked_gain(sr, so, masks["all"], starved)
    out["area_" + "dark"] = float(masks["dark"].mean())
    # chroma
    out["dBc_all"], _ = masked_gain(rec[..., 2], a[..., 2], masks["all"], valley)
    out["dBc_chroma_edge"], _ = masked_gain(rec[..., 2], a[..., 2], masks["chroma_edge"], valley)
    # P6 worsened (cells, valley frames)
    v = np.array(valley, int)
    if v.size:
        r, o = sr[v], so[v]
        valid = r > 1e-6
        out["worsened_pct"] = float(100.0 * ((o > 1.10 * r) & valid).sum() / max(valid.sum(), 1))
        # P2 worst 5% cells by received error per frame
        g = []
        for i in valley:
            flat = sr[i].ravel()
            k = max(1, int(0.05 * flat.size))
            idx = np.argpartition(flat, -k)[-k:]
            g.append(10 * math.log10(flat[idx].sum() / max(so[i].ravel()[idx].sum(), 1e-12)))
        out["dB_worst5"] = float(np.mean(g))
        out["hf_out_recv"] = float(a[v][..., 3].sum() / max(rec[v][..., 3].sum(), 1e-12))
        out["hf_out_master"] = float(a[v][..., 3].sum() / max(rec[v][..., 4].sum(), 1e-12))
        for c in ("defocus", "flat", "texture"):
            m = masks[c][v]
            if m.any():
                lo, lr, lm = a[v][..., 3][m], rec[v][..., 3][m], rec[v][..., 4][m]
                out["hf_master_" + c] = float(lo.sum() / max(lm.sum(), 1e-12))     # output HF / master HF
                out["hf_recv_master_" + c] = float(lr.sum() / max(lm.sum(), 1e-12))  # received HF / master HF
                # share of cells whose output HF exceeds the master's by > 10% (energy beyond the master)
                out["hf_excess_cells_" + c] = float(np.mean(lo > 1.10 * np.maximum(lm, 1e-9)))
    out["flicker_ratio"] = flicker_ratio(rec[..., 1].reshape(nf, -1), a[..., 1].reshape(nf, -1), S["fps"])
    # Gating evidence (Q-F): how concentrated is the SSE reduction over (cell, valley frame) pairs?
    if v.size:
        red = np.maximum(sr[v] - so[v], 0.0).ravel()
        tot = red.sum()
        if tot > 0:
            srt = np.sort(red)[::-1]
            cum = np.cumsum(srt) / tot
            n = srt.size
            out["gate_share_cells_for_90pct"] = float(np.searchsorted(cum, 0.90) + 1) / n
            out["gate_share_cells_for_50pct"] = float(np.searchsorted(cum, 0.50) + 1) / n
            # "dormant" = cells whose own SSE reduction is under 1% of their received SSE
            r = sr[v].ravel()
            out["gate_dormant_share"] = float(np.mean(red < 0.01 * np.maximum(r, 1e-9)))
    return out


def cdiag_stats(S, arm):
    p = os.path.join(S["rd"], arm + ".cdiag.f32")
    if not os.path.exists(p) or os.path.getsize(p) == 0:
        return None
    raw = np.fromfile(p, np.uint8)
    off, res = 0, {b: dict(cb=[], co=[], ck=[]) for b in range(3)}
    cw, ch = S["lab"]["cells_w"], S["lab"]["cells_h"]
    cidx = np.arange(cw * ch)
    interior = ((cidx % cw) > 0) & ((cidx % cw) < cw - 1) & ((cidx // cw) > 0) & ((cidx // cw) < ch - 1)
    while off + 16 <= raw.size:
        t, n, nb, nk = np.frombuffer(raw[off:off + 16].tobytes(), np.int32)
        off += 16
        if off + nb * nk * n * 16 > raw.size:
            break  # a record still being written (run in progress)
        blk = np.frombuffer(raw[off:off + nb * nk * n * 16].tobytes(), np.float32).reshape(nb, nk, n, 4)
        off += nb * nk * n * 16
        for b in range(nb):
            for k in range(nk):
                cb, co, ce, chh = blk[b, k, :, 0], blk[b, k, :, 1], blk[b, k, :, 2], blk[b, k, :, 3]
                # interior cells only: the frame-border ring is warped differently by the engine (own C_kk self-check:
                # 395 of 407 mismatching cells on the smoke run were border cells); ce > 0 = reference active in the engine
                ok = np.isfinite(cb) & np.isfinite(co) & np.isfinite(ce) & (ce > 0) & interior
                res[b]["cb"].append(cb[ok]); res[b]["co"].append(co[ok]); res[b]["ck"].append(ce[ok])
    out = {}
    for b in range(3):
        if not res[b]["cb"]:
            continue
        cb, co, ck = (np.concatenate(res[b][x]).astype(np.float64) for x in ("cb", "co", "ck"))
        if cb.size < 10:
            continue
        rb = np.argsort(np.argsort(cb)); ro = np.argsort(np.argsort(co))
        sp = float(np.corrcoef(rb, ro)[0, 1]) if cb.std() > 0 and co.std() > 0 else float("nan")
        slope = float((cb * co).sum() / max((co * co).sum(), 1e-12))
        pos = co > 0
        miss = float(np.mean(cb[pos] <= 0)) if pos.any() else float("nan")
        false_pos = float(np.mean(cb[~pos] > 0)) if (~pos).any() else float("nan")
        wb = np.clip(cb / ck, 0, 1); wo = np.clip(co / ck, 0, 1)
        out["band%d" % b] = dict(n=int(cb.size), spearman=sp, slope_blind_on_oracle=slope, oracle_pos_share=float(pos.mean()),
                                 blind_zero_where_oracle_pos=miss, blind_pos_where_oracle_nonpos=false_pos,
                                 w_blind_mean=float(wb.mean()), w_oracle_mean=float(wo.mean()), w_mad=float(np.abs(wb - wo).mean()))
    return out


def fmt(x, p="%+.3f"):
    return "-" if x is None or (isinstance(x, float) and not math.isfinite(x)) else (p % x)


def main():
    args = sys.argv[1:]
    outp = None
    if "--out" in args:
        i = args.index("--out"); outp = args[i + 1]; del args[i:i + 2]
    run_id = args[0]
    sids = args[1:] or sorted(d for d in os.listdir(os.path.join(RUNS, run_id)) if os.path.isdir(os.path.join(RUNS, run_id, d)))
    lines, allrows = [], []
    for sid in sids:
        try:
            S = load_stream(run_id, sid)
        except Exception as e:  # noqa: BLE001
            lines.append("\n### %s: not reportable (%s)\n" % (sid, e))
            continue
        lab = S["lab"]
        run = kv(os.path.join(S["rd"], "run.txt")) if os.path.exists(os.path.join(S["rd"], "run.txt")) else {}
        lines.append("\n### %s (%s; %s; set %s) - window %d-%d (%d scored, %d true valleys)\n" % (
            sid, lab["codec"], lab["content"], lab["set"], S["start"], S["start"] + S["nf"] - 1, S["nf"], int((~S["tp"]).sum())))
        if run:
            lines.append("C_kk self-check: %s values, %s mismatches (max rel %s)\n" % (
                run.get("cdiag_checked", ["-"])[0], run.get("cdiag_mismatch", ["-"])[0], run.get("cdiag_max_rel", ["-"])[0]))
        mets = {arm: arm_metrics(S, arm) for arm in S["arms"] if arm not in S["boxkind"]}
        cfg_lines = arm_config_lines(run)
        orc = mets.get(ORACLE, {})
        hdr = "| arm | valley dB | capture | dark | flat | texture | edge | moving | chroma-edge | worst5% | starved | worsened | flicker | HF out/recv | chroma dB |"
        if cfg_lines:
            lines.append("configuration of every arm (the numbers below were measured at exactly these):")
            lines.extend(cfg_lines)
            lines.append("")
        lines.append(hdr)
        lines.append("|" + "---|" * (hdr.count("|") - 1))
        area = {c: float(S["masks"][c].mean()) for c in CLASSES}
        for arm, m in sorted(mets.items()):
            cap = (m["dB_all"] / orc["dB_all"]) if orc and orc.get("dB_all", 0) and abs(orc["dB_all"]) >= 0.01 else float("nan")
            lines.append("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                arm, fmt(m["dB_all"]), fmt(100 * cap, "%.0f%%"), fmt(m["dB_dark"]), fmt(m["dB_flat"]), fmt(m["dB_texture"]),
                fmt(m["dB_edge"]), fmt(m["dB_moving"]), fmt(m["dB_chroma_edge"]), fmt(m.get("dB_worst5")), fmt(m["dB_starved"]),
                fmt(m.get("worsened_pct"), "%.1f%%"), fmt(m["flicker_ratio"], "%.3f"), fmt(m.get("hf_out_recv"), "%.3f"), fmt(m["dBc_all"])))
            row = dict(stream=sid, arm=arm, set=lab["set"], codec=lab["codec"], **m)
            allrows.append(row)
        if S["boxkind"]:
            lines.append("\nchroma on BOX-UPSAMPLED delivery (Catmull-Rom, left siting; truth = master boxed the same way), Cb+Cr dB, true valleys:")
            lines.append("| arm | delivered | all | dark | flat | texture | edge | moving | chroma-edge |")
            lines.append("|---|---|---|---|---|---|---|---|---|")
            for arm, bx in sorted(S["boxkind"].items()):
                m = box_metrics(S, arm)
                lines.append("| %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (arm, bx, fmt(m["dBc_box_all"]), fmt(m["dBc_box_dark"]), fmt(m["dBc_box_flat"]),
                             fmt(m["dBc_box_texture"]), fmt(m["dBc_box_edge"]), fmt(m["dBc_box_moving"]), fmt(m["dBc_box_chroma_edge"])))
                allrows.append(dict(stream=sid, arm=arm, set=lab["set"], codec=lab["codec"], box=bx, **m))
        gl = []
        for arm, m in sorted(mets.items()):
            if "gate_share_cells_for_90pct" in m and arm.startswith(("OR_", "LS_")):
                gl.append("%s: 90%% of the SSE reduction in %.0f%% of cell-frames, 50%% in %.0f%%; dormant (< 1%% of own SSE) %.0f%%" % (
                    arm, 100 * m["gate_share_cells_for_90pct"], 100 * m["gate_share_cells_for_50pct"], 100 * m["gate_dormant_share"]))
        if gl:
            lines.append("\ngating evidence (oracle SSE reduction concentration, true valleys):")
            lines += ["- " + g for g in gl]
        if S.get("has_defocus"):
            lines.append("\ndefocus / bokeh cells (master + engine focus law, flat cells excluded by the structure floor): %.1f%% of cells" % (
                100.0 * float(S["masks"]["defocus"].mean())))
            lines.append("| arm | valley dB on defocus cells | HF out / master (defocus) | HF recv / master (defocus) | cells with HF > 1.1 x master |")
            lines.append("|---|---|---|---|---|")
            for arm, m in sorted(mets.items()):
                if "hf_master_defocus" in m:
                    lines.append("| %s | %s | %.3f | %.3f | %.1f%% |" % (arm, fmt(m.get("dB_defocus")), m["hf_master_defocus"],
                                                                     m["hf_recv_master_defocus"], 100.0 * m["hf_excess_cells_defocus"]))
        rl = role_lines(S, lab)
        if rl:
            lines.append("\nrole detection (window frames; production detector Peak roles without forced peaks vs true peaks):")
            lines += ["- " + x for x in rl]
        lines.append("\nclass area share: " + ", ".join("%s %.0f%%" % (c, 100 * area[c]) for c in CLASSES if c != "all") +
                     ("" if lab.get("face_measured") else " (face NOT measured)"))
        for arm in S["arms"]:
            cs = cdiag_stats(S, arm)
            if cs:
                lines.append("\nper-cell c, %s (blind vs own-cell oracle c, same warps):" % arm)
                for b, d in sorted(cs.items()):
                    lines.append("- %s: n=%d spearman %.3f, slope %.3f, oracle c>0 in %.0f%%, blind=0 where oracle>0 %.0f%%, blind>0 where oracle<=0 %.0f%%, mean w blind %.3f vs oracle %.3f (MAD %.3f)" % (
                        b, d["n"], d["spearman"], d["slope_blind_on_oracle"], 100 * d["oracle_pos_share"], 100 * d["blind_zero_where_oracle_pos"],
                        100 * d["blind_pos_where_oracle_nonpos"], d["w_blind_mean"], d["w_oracle_mean"], d["w_mad"]))
    # cross-stream headline: ceilings (oracle family) and current blind estimators, true-valley frames
    heads = ["OR_true_ungated", "OR_adj_ungated", "OR_blind_ungated", "OR_same", "OR_true", "LS_adj_cv", "LS_true_cv",
             "B1_default_k1", "B2_default_k2+chroma+cdiag", "B2_default_k2", "B9_1x1_k2", "B17_dpb_k2", "B18_rt_lm_k2",
             "B2_default_k2+true", "B2_default_k2+adj"]
    by = {}
    for r in allrows:
        by.setdefault(r["stream"], {})[r["arm"]] = r
    present = [h for h in heads if any(h in v for v in by.values())]
    if by and present:
        summ = ["## Headline (valley dB, true valleys; region dB in the per-stream sections)", "",
                "| stream | set | " + " | ".join(present) + " | chroma direct | chroma box444 |",
                "|" + "---|" * (len(present) + 4)]
        for sid, arms in by.items():
            row = [sid, arms[next(iter(arms))].get("set", "-")]
            for h in present:
                row.append(fmt(arms[h]["dB_all"]) if h in arms and "dB_all" in arms[h] else "-")
            cd = next((arms[a]["dBc_all"] for a in arms if "+chroma" in a and "dBc_all" in arms[a]), float("nan"))
            cb = next((arms[a]["dBc_box_all"] for a in arms if "dBc_box_all" in arms[a] and arms[a].get("box") == "444"), float("nan"))
            row += [fmt(cd), fmt(cb)]
            summ.append("| " + " | ".join(row) + " |")
        lines = summ + [""] + lines
    text = "\n".join(lines)
    print(text)
    if outp:
        with open(outp, "w") as f:
            f.write(text + "\n")
        with open(os.path.splitext(outp)[0] + ".json", "w") as f:
            json.dump(allrows, f, indent=0)


if __name__ == "__main__":
    main()
