"""Entry #41 GPU Runner — Items 1a & 1b:
  1. Exact picture comparison on Jockey_247 pair 0 .8 (`L12_repaired` M+T_v5 and N2+T2_v5 vs
     the repair agent's own frozen_M/L12/setL/plain.py reference).
  2. All 6 races at BOTH s=0.4 and s=0.8 (plus s=0.5 truth for spacing=2 25p races) for
     F, L12, and L12_repaired, printing OLD (hold_k = frame(k)) and NEW (nearest = frame(k/k+1))
     metrics side by side.

Run on GPU once the exclusive GPU lock is free:
  D:\\hfr\\venv\\Scripts\\python.exe -u -I -B D:\\codex\\reviews-scratch\\dj-base\\results\\entry41\\run_1a_1b_races.py --device cuda
"""
from __future__ import annotations

import argparse
import csv
import gc
import json
import os
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional, Tuple

import cv2
import numpy as np
import torch

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import datasets
import metrics
from settings import load_registry
from stations.pipeline import DejudderPipeline

OUT_DIR = os.path.dirname(os.path.abspath(__file__))
FROZEN_M_L12_ROOT = r"D:\codex\reviews-scratch\soft\repair\frozen_M\L12"


def _clear_cuda() -> None:
    gc.collect()
    if torch.cuda.is_available():
        torch.cuda.empty_cache()


def _race_spec(manifest: Dict[str, Any], race_id: str) -> Dict[str, Any]:
    for r in manifest["full"]["races"]:
        if r["id"] == race_id:
            return r
    raise KeyError(f"Unknown race id {race_id!r}")


def _run_frozen_m_agent_picture(
    clip_key: str,
    pair_k: int,
    j_shift: int,
    ftag: str,
    what: str,
    out_pt_path: str,
) -> Dict[str, Any]:
    """Run read-only soft\\repair\\frozen_M\\L12 in an isolated child Python process matching lay.py line-for-line."""
    clip_name, start_str = clip_key.rsplit("_", 1)
    key_tuple = (clip_name, int(start_str))
    code = f"""
import os, sys, torch
sys.dont_write_bytecode = True
os.environ["MAPS"] = "v5"
os.environ["FTAG"] = {ftag!r}
os.environ["WHAT"] = {what!r}
sys.path.insert(0, r"{FROZEN_M_L12_ROOT}\\setL")
import pair as PR, steps as ST, data as DT
key = {key_tuple!r}
k = {int(pair_k)}
j = {int(j_shift)}
R = PR.Run(key, "leanf")
b = DT.AT[key]
P = ST.Pic(ST.View(R, k, 1), k, 1)
s = j / float(R.sp)
info = {{}}
O, C = P.plain(s, {{}}, info)
O_c, C_c = O.detach().cpu(), C.detach().cpu()
T = R.truth(k, j)
sc_old = DT.score(O, R.frame(k)[0], T[0], b)
torch.save({{"O": O_c, "C": C_c, "agent_score_old": sc_old}}, r"{out_pt_path}")
"""
    env = dict(os.environ)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    proc = subprocess.run(
        [sys.executable, "-I", "-B", "-c", code],
        cwd=r"D:\codex\reviews-scratch\soft\repair",
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    loaded = torch.load(out_pt_path, map_location="cpu", weights_only=False)
    loaded["stdout"] = proc.stdout.strip()
    return loaded


def _diff_stats(O1: torch.Tensor, C1: torch.Tensor, O2: torch.Tensor, C2: torch.Tensor, box: Optional[Tuple[int, int, int, int]] = None) -> Dict[str, float]:
    y1, y2 = O1.float(), O2.float()
    c1, c2 = C1.float(), C2.float()
    if box is not None:
        x, y, cw, ch = box
        y1, y2 = y1[y : y + ch, x : x + cw], y2[y : y + ch, x : x + cw]
        c1, c2 = c1[:, y // 2 : (y + ch) // 2, x // 2 : (x + cw) // 2], c2[:, y // 2 : (y + ch) // 2, x // 2 : (x + cw) // 2]
    dy = (y1 - y2).abs()
    dc = (c1 - c2).abs()
    return {
        "max_abs_dY": round(float(dy.max().item()), 6),
        "mean_abs_dY": round(float(dy.mean().item()), 6),
        "pct_dY_gt_0p5": round(100.0 * float((dy > 0.5).float().mean().item()), 4),
        "max_abs_dC": round(float(dc.max().item()), 6),
        "mean_abs_dC": round(float(dc.mean().item()), 6),
        "bit_exact_Y": bool(torch.equal(O1, O2)),
        "bit_exact_C": bool(torch.equal(C1, C2)),
    }


def _annotate_panel(bgr: np.ndarray, title: str, target_w: int = 436) -> np.ndarray:
    h, w = bgr.shape[:2]
    scale = target_w / float(w)
    th = max(1, int(round(h * scale)))
    im = cv2.resize(bgr, (target_w, th), interpolation=cv2.INTER_AREA if scale < 1.0 else cv2.INTER_NEAREST)
    bar_h = 26
    out = np.full((th + bar_h, target_w, 3), 24, dtype=np.uint8)
    out[bar_h:, :] = im
    cv2.putText(out, title, (6, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.46, (240, 240, 240), 1, cv2.LINE_AA)
    return out


def _compose_sheet(rows_panels: List[List[np.ndarray]], gap: int = 8) -> np.ndarray:
    row_imgs = []
    for panels in rows_panels:
        rh = max(p.shape[0] for p in panels)
        rw = sum(p.shape[1] for p in panels) + gap * (len(panels) + 1)
        canvas = np.full((rh, rw, 3), 16, dtype=np.uint8)
        cx = gap
        for p in panels:
            canvas[: p.shape[0], cx : cx + p.shape[1]] = p
            cx += p.shape[1] + gap
        row_imgs.append(canvas)
    tot_w = max(r.shape[1] for r in row_imgs)
    tot_h = sum(r.shape[0] for r in row_imgs) + gap * (len(row_imgs) + 1)
    sheet = np.full((tot_h, tot_w, 3), 16, dtype=np.uint8)
    cy = gap
    for r in row_imgs:
        sheet[cy : cy + r.shape[0], : r.shape[1]] = r
        cy += r.shape[0] + gap
    assert sheet.shape[1] <= metrics.SHEET_MAX_W, f"Sheet width {sheet.shape[1]} > {metrics.SHEET_MAX_W}"
    return sheet


def run_part1_jockey247_parity(
    manifest: Dict[str, Any],
    registry: Any,
    device: torch.device,
) -> Dict[str, Any]:
    """Compare dj-base L12 / L12_repaired(M+T_v5) / L12_repaired(N2+T2_v5) vs repair agent's frozen_M/L12 on Jockey_247 k=0 s=0.8."""
    print("[1a-part1] Running Jockey_247 pair 0 s=0.8 parity check vs repair agent...", flush=True)
    spec = _race_spec(manifest, "Jockey_247")
    box = tuple(spec["crop"])
    k, j, s = 0, 4, 0.8

    pipe = DejudderPipeline(registry=registry, cache=None, device=device)
    src_m = datasets.RaceCutoutSource(spec, manifest, device, repair_tag="M")
    fk_y, fk_u = src_m.frame(k)[0].cpu(), src_m.frame(k)[1].cpu()
    fk1_y, fk1_u = src_m.frame(k + 1)[0].cpu(), src_m.frame(k + 1)[1].cpu()
    tr_y, tr_u = src_m.truth(k, j)
    tr_y, tr_u = tr_y.cpu(), tr_u.cpu()

    out_l12 = pipe.run(src_m, k, s, preset="L12", film_hz=float(spec["film_hz"]))
    O_l12, C_l12 = out_l12.O.detach().cpu(), out_l12.C.detach().cpu()
    del out_l12
    _clear_cuda()

    out_rep_m = pipe.run(
        src_m, k, s, preset="L12", overrides={"motion_source": "repaired"}, film_hz=float(spec["film_hz"])
    )
    O_rep_m, C_rep_m = out_rep_m.O.detach().cpu(), out_rep_m.C.detach().cpu()
    st_rep_m = {
        "repaired_bg_applied": bool(out_rep_m.diagnostics.get("bg", {}).get("repaired_bg_applied", False)),
        "repaired_unknown_pct": float(out_rep_m.unsure_breakdown.get("repaired_unknown_pct", 0.0)),
        "repair_tag": src_m.repair_tag,
        "thing_label_prefix": src_m.thing_label_prefix,
    }
    del out_rep_m
    src_m.clear_buffers()
    _clear_cuda()

    src_n2 = datasets.RaceCutoutSource(spec, manifest, device, repair_tag="N2")
    out_rep_n2 = pipe.run(
        src_n2, k, s, preset="L12", overrides={"motion_source": "repaired"}, film_hz=float(spec["film_hz"])
    )
    O_rep_n2, C_rep_n2 = out_rep_n2.O.detach().cpu(), out_rep_n2.C.detach().cpu()
    st_rep_n2 = {
        "repaired_bg_applied": bool(out_rep_n2.diagnostics.get("bg", {}).get("repaired_bg_applied", False)),
        "repaired_unknown_pct": float(out_rep_n2.unsure_breakdown.get("repaired_unknown_pct", 0.0)),
        "repair_tag": src_n2.repair_tag,
        "thing_label_prefix": src_n2.thing_label_prefix,
    }
    del out_rep_n2
    src_n2.clear_buffers()
    _clear_cuda()

    agent_results: Dict[str, Any] = {}
    with tempfile.TemporaryDirectory() as td:
        for tag_name, ftag, what in (
            ("agent_L12", "", "ma,ba"),
            ("agent_N2_maba", "N2", "ma,ba"),
            ("agent_N2_mabacut", "N2", "ma,ba,cut"),
        ):
            pt_p = os.path.join(td, f"{tag_name}.pt")
            _clear_cuda()
            res = _run_frozen_m_agent_picture("Jockey_247", k, j, ftag, what, pt_p)
            agent_results[tag_name] = res

    def _dual(O_: torch.Tensor, C_: torch.Tensor) -> Dict[str, Any]:
        return metrics.score_picture_dual_ref(
            O_, fk_y, fk1_y, tr_y, s, box=box, o_uv=C_, frame_k_uv=fk_u, frame_k1_uv=fk1_u, t_uv=tr_u
        )

    summary = {
        "case": "Jockey_247_k0_j4_s0.8",
        "dj_base_L12": _dual(O_l12, C_l12),
        "dj_base_L12_repaired_M_Tv5": {
            "scores": _dual(O_rep_m, C_rep_m),
            "repaired_status": st_rep_m,
        },
        "dj_base_L12_repaired_N2_T2v5": {
            "scores": _dual(O_rep_n2, C_rep_n2),
            "repaired_status": st_rep_n2,
        },
        "agent_L12": _dual(agent_results["agent_L12"]["O"], agent_results["agent_L12"]["C"]),
        "agent_N2_maba": _dual(agent_results["agent_N2_maba"]["O"], agent_results["agent_N2_maba"]["C"]),
        "agent_N2_mabacut": _dual(agent_results["agent_N2_mabacut"]["O"], agent_results["agent_N2_mabacut"]["C"]),
        "pixel_parity": {
            "dj_L12_vs_agent_L12": _diff_stats(O_l12, C_l12, agent_results["agent_L12"]["O"], agent_results["agent_L12"]["C"], box),
            "dj_N2_vs_agent_N2_maba": _diff_stats(O_rep_n2, C_rep_n2, agent_results["agent_N2_maba"]["O"], agent_results["agent_N2_maba"]["C"], box),
            "dj_M_vs_agent_N2_maba": _diff_stats(O_rep_m, C_rep_m, agent_results["agent_N2_maba"]["O"], agent_results["agent_N2_maba"]["C"], box),
            "dj_M_vs_agent_N2_mabacut": _diff_stats(O_rep_m, C_rep_m, agent_results["agent_N2_mabacut"]["O"], agent_results["agent_N2_mabacut"]["C"], box),
            "dj_M_vs_dj_L12": _diff_stats(O_rep_m, C_rep_m, O_l12, C_l12, box),
        },
    }

    # Build <=1800 px 4-panel visual comparison sheet (full crop + zoom around rider/horse worst area)
    real_bgr = metrics.yuv_to_bgr8(tr_y, tr_u, box=box)
    l12_bgr = metrics.yuv_to_bgr8(O_l12, C_l12, box=box)
    repm_bgr = metrics.yuv_to_bgr8(O_rep_m, C_rep_m, box=box)
    agn_bgr = metrics.yuv_to_bgr8(agent_results["agent_N2_mabacut"]["O"], agent_results["agent_N2_mabacut"]["C"], box=box)

    s_l12_hk = summary["dj_base_L12"]["hold_k"]
    s_rm_hk = summary["dj_base_L12_repaired_M_Tv5"]["scores"]["hold_k"]
    s_ag_hk = summary["agent_N2_mabacut"]["hold_k"]
    row1 = [
        _annotate_panel(real_bgr, "Real truth (Jockey_247 k0 s=0.8)"),
        _annotate_panel(l12_bgr, f"L12 (old {s_l12_hk['removed_pct']}/{s_l12_hk['damaged_pct']})"),
        _annotate_panel(repm_bgr, f"L12_rep M+Tv5 (old {s_rm_hk['removed_pct']}/{s_rm_hk['damaged_pct']})"),
        _annotate_panel(agn_bgr, f"Agent N2+cut (old {s_ag_hk['removed_pct']}/{s_ag_hk['damaged_pct']})"),
    ]
    # Zoom 320x320 crop on horse muzzle/sleeve/post area (crop-rel x=680, y=380)
    zx, zy, zw, zh = 680, 380, 320, 320
    row2 = [
        _annotate_panel(real_bgr[zy : zy + zh, zx : zx + zw], "Real zoom"),
        _annotate_panel(l12_bgr[zy : zy + zh, zx : zx + zw], "L12 zoom"),
        _annotate_panel(repm_bgr[zy : zy + zh, zx : zx + zw], "L12_rep M+Tv5 zoom"),
        _annotate_panel(agn_bgr[zy : zy + zh, zx : zx + zw], "Agent N2+cut zoom"),
    ]
    sheet = _compose_sheet([row1, row2])
    cv2.imwrite(os.path.join(OUT_DIR, "entry41_1a_jockey247_parity.png"), sheet)

    with open(os.path.join(OUT_DIR, "entry41_1a_jockey247_parity.json"), "w", encoding="utf-8") as fh:
        json.dump(summary, fh, indent=2)
    print(
        f"[1a-part1] Parity done: dj_L12 vs agent_L12 max_dY={summary['pixel_parity']['dj_L12_vs_agent_L12']['max_abs_dY']} | "
        f"dj_N2 vs agent_N2(ma,ba) max_dY={summary['pixel_parity']['dj_N2_vs_agent_N2_maba']['max_abs_dY']} | "
        f"dj_M(Tv5) old={s_rm_hk['removed_pct']}/{s_rm_hk['damaged_pct']} "
        f"new={summary['dj_base_L12_repaired_M_Tv5']['scores']['nearest']['removed_pct']}/{summary['dj_base_L12_repaired_M_Tv5']['scores']['nearest']['damaged_pct']}",
        flush=True,
    )
    return summary


def run_part2_all_six_races(
    manifest: Dict[str, Any],
    registry: Any,
    device: torch.device,
) -> List[Dict[str, Any]]:
    """Run all 6 races at BOTH s=0.4 and s=0.8 (plus s=0.5 for spacing=2 truth) for F, L12, L12_repaired with dual refs."""
    # Canonical pair per race matching handover A / manifest quick+full
    race_plan = [
        ("Jockey_247", 0, [(0.4, 2), (0.8, 4)]),
        ("ReadySetGo_362", 1, [(0.4, 2), (0.8, 4)]),
        ("YachtRide_247", 0, [(0.4, 2), (0.8, 4)]),
        ("Jockey_593", -1, [(0.4, 2), (0.8, 4)]),
        ("crowd_run_203", 0, [(0.4, None), (0.5, 1), (0.8, None)]),
        ("park_joy_300", 0, [(0.4, None), (0.5, 1), (0.8, None)]),
    ]
    presets = [
        ("F", "frozen_plain", "F", {}),
        ("L12", "dj_base", "L12", {}),
        ("L12_repaired", "dj_base", "L12", {"motion_source": "repaired"}),
    ]

    pipe = DejudderPipeline(registry=registry, cache=None, device=device)
    rows: List[Dict[str, Any]] = []
    worst_sheet_rows: List[List[np.ndarray]] = []

    for race_id, k, shifts in race_plan:
        spec = _race_spec(manifest, race_id)
        box = tuple(spec["crop"])
        src = datasets.RaceCutoutSource(spec, manifest, device, repair_tag="M")
        fk_y, fk_u = src.frame(k)[0].cpu(), src.frame(k)[1].cpu()
        fk1_y, fk1_u = src.frame(k + 1)[0].cpu(), src.frame(k + 1)[1].cpu()

        for s_val, j_truth in shifts:
            tr_y = tr_u = None
            if j_truth is not None:
                tr_y, tr_u = src.truth(k, j_truth)
                tr_y, tr_u = tr_y.cpu(), tr_u.cpu()

            rendered: Dict[str, Tuple[torch.Tensor, torch.Tensor]] = {}
            for lbl, eng, preset_nm, ov in presets:
                t0 = time.perf_counter()
                out = pipe.run(
                    src,
                    k,
                    s_val,
                    preset=preset_nm,
                    overrides=ov if ov else None,
                    engine=eng,
                    film_hz=float(spec["film_hz"]),
                )
                O_c, C_c = out.O.detach().cpu(), out.C.detach().cpu()
                fb_pct = round(float(out.would_need_fallback_pct), 4)
                rep_bg_applied = bool(out.diagnostics.get("bg", {}).get("repaired_bg_applied", False)) if eng == "dj_base" else False
                rep_unk_pct = round(float(out.unsure_breakdown.get("repaired_unknown_pct", 0.0)), 4) if eng == "dj_base" else 0.0
                ms = round((time.perf_counter() - t0) * 1000.0, 1)
                del out
                _clear_cuda()
                rendered[lbl] = (O_c, C_c)

                rec: Dict[str, Any] = {
                    "race": race_id,
                    "pair_k": k,
                    "s": s_val,
                    "mirrored": bool(s_val > 0.5),
                    "has_truth": j_truth is not None,
                    "label": lbl,
                    "would_need_fallback_pct": fb_pct,
                    "repaired_bg_applied": rep_bg_applied,
                    "repaired_unknown_pct": rep_unk_pct,
                    "wall_ms": ms,
                }
                if tr_y is not None:
                    dual = metrics.score_picture_dual_ref(
                        O_c,
                        fk_y,
                        fk1_y,
                        tr_y,
                        s_val,
                        box=box,
                        o_uv=C_c,
                        frame_k_uv=fk_u,
                        frame_k1_uv=fk1_u,
                        t_uv=tr_u,
                    )
                    hk, nr = dual["hold_k"], dual["nearest"]
                    rec.update(
                        {
                            "old_hold_k_removed_pct": hk["removed_pct"],
                            "old_hold_k_damaged_pct": hk["damaged_pct"],
                            "old_hold_k_small_pct": hk["small_pct"],
                            "old_hold_k_held_pct": hk["held_pct"],
                            "old_hold_k_colour_removed_pct": hk.get("colour_removed_pct"),
                            "old_hold_k_colour_damaged_pct": hk.get("colour_damaged_pct"),
                            "new_nearest_removed_pct": nr["removed_pct"],
                            "new_nearest_damaged_pct": nr["damaged_pct"],
                            "new_nearest_small_pct": nr["small_pct"],
                            "new_nearest_held_pct": nr["held_pct"],
                            "new_nearest_colour_removed_pct": nr.get("colour_removed_pct"),
                            "new_nearest_colour_damaged_pct": nr.get("colour_damaged_pct"),
                            "worst_1pct": nr["worst_1pct"],
                            "worst_5pct": nr["worst_5pct"],
                            "soft_tiles_pct": nr["soft_tiles_pct"],
                            "colour_worst_1pct": nr.get("colour_worst_1pct"),
                            "colour_mae_8bit": nr.get("colour_mae_8bit"),
                        }
                    )
                else:
                    rec.update(
                        {
                            "old_hold_k_removed_pct": None,
                            "old_hold_k_damaged_pct": None,
                            "new_nearest_removed_pct": None,
                            "new_nearest_damaged_pct": None,
                            "worst_1pct": None,
                        }
                    )
                if lbl == "L12_repaired" and "L12" in rendered:
                    ds = _diff_stats(O_c, C_c, rendered["L12"][0], rendered["L12"][1], box=box)
                    rec["vs_L12_max_dY"] = ds["max_abs_dY"]
                    rec["vs_L12_mean_dY"] = ds["mean_abs_dY"]
                    rec["vs_L12_pct_gt_0p5"] = ds["pct_dY_gt_0p5"]
                rows.append(rec)
                print(
                    f"[1a/1b] {race_id} k={k} s={s_val} {lbl:12s} | "
                    f"OLD(hold_k)={rec.get('old_hold_k_removed_pct')}/{rec.get('old_hold_k_damaged_pct')} | "
                    f"NEW(nearest)={rec.get('new_nearest_removed_pct')}/{rec.get('new_nearest_damaged_pct')} | "
                    f"w1={rec.get('worst_1pct')} fb={fb_pct:.2f}% ({ms}ms)",
                    flush=True,
                )

            # Worst-crop visual panel for s=0.8 truth cases (proving mirrored L12_repaired is clean!)
            if s_val == 0.8 and tr_y is not None:
                real_bgr = metrics.yuv_to_bgr8(tr_y, tr_u, box=box)
                f_bgr = metrics.yuv_to_bgr8(rendered["F"][0], rendered["F"][1], box=box)
                l12_bgr = metrics.yuv_to_bgr8(rendered["L12"][0], rendered["L12"][1], box=box)
                rep_bgr = metrics.yuv_to_bgr8(rendered["L12_repaired"][0], rendered["L12_repaired"][1], box=box)
                cx, cy = metrics.find_worst_crop(rep_bgr, real_bgr, crop_w=256, crop_h=256)
                worst_sheet_rows.append(
                    [
                        _annotate_panel(real_bgr[cy : cy + 256, cx : cx + 256], f"{race_id} s=.8 Real ({cx},{cy})"),
                        _annotate_panel(f_bgr[cy : cy + 256, cx : cx + 256], "F"),
                        _annotate_panel(l12_bgr[cy : cy + 256, cx : cx + 256], "L12"),
                        _annotate_panel(rep_bgr[cy : cy + 256, cx : cx + 256], "L12_repaired (M+Tv5)"),
                    ]
                )
            rendered.clear()
            _clear_cuda()

        src.clear_buffers()
        _clear_cuda()

    if worst_sheet_rows:
        cv2.imwrite(os.path.join(OUT_DIR, "entry41_1a_races_s08_worst.png"), _compose_sheet(worst_sheet_rows))

    with open(os.path.join(OUT_DIR, "entry41_1a_1b_races_table.json"), "w", encoding="utf-8") as fh:
        json.dump(rows, fh, indent=2)

    if rows:
        fieldnames = sorted({k_ for r in rows for k_ in r.keys()})
        with open(os.path.join(OUT_DIR, "entry41_1a_1b_races_table.csv"), "w", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=fieldnames)
            w.writeheader()
            w.writerows(rows)

    md_lines = [
        "# Entry #41 Items 1a & 1b — All 6 Races (s=0.4 & s=0.8, OLD `hold_k` vs NEW `nearest`)",
        "",
        "| Race | k | s | Mirrored | Preset | OLD `hold_k` rem/dmg | NEW `nearest` rem/dmg | Worst 1% | Fallback % | vs L12 max dY |",
        "|---|---:|---:|:---:|---|---:|---:|---:|---:|---:|",
    ]
    for r in rows:
        old_s = f"{r['old_hold_k_removed_pct']}/{r['old_hold_k_damaged_pct']}" if r["has_truth"] else "N/A(sp=2)"
        new_s = f"{r['new_nearest_removed_pct']}/{r['new_nearest_damaged_pct']}" if r["has_truth"] else "N/A(sp=2)"
        w1_s = f"{r['worst_1pct']}" if r["has_truth"] else "-"
        vd_s = f"{r.get('vs_L12_max_dY', '-')}"
        md_lines.append(
            f"| {r['race']} | {r['pair_k']} | {r['s']} | {'Y' if r['mirrored'] else 'N'} | {r['label']} | "
            f"{old_s} | {new_s} | {w1_s} | {r['would_need_fallback_pct']:.2f} | {vd_s} |"
        )
    with open(os.path.join(OUT_DIR, "entry41_1a_1b_races_summary.md"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(md_lines) + "\n")

    return rows


def main() -> None:
    ap = argparse.ArgumentParser(description="Entry #41 Items 1a & 1b GPU runner")
    ap.add_argument("--device", default="cuda")
    ap.add_argument("--skip-part1", action="store_true")
    ap.add_argument("--skip-part2", action="store_true")
    args = ap.parse_args()

    device = torch.device(args.device)
    manifest = datasets.load_manifest()
    registry = load_registry()
    os.makedirs(OUT_DIR, exist_ok=True)

    if not args.skip_part1:
        run_part1_jockey247_parity(manifest, registry, device)
    if not args.skip_part2:
        run_part2_all_six_races(manifest, registry, device)
    print("[entry41_1a_1b] ALL DONE.", flush=True)


if __name__ == "__main__":
    main()
