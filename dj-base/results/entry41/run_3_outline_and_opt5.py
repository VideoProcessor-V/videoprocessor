"""Entry #41 GPU Runner — Item 3A (Option 5 ReadySetGo_362 sliver fix) & Item 3B (Outline-cut ablation):
  Part 3A: Re-run fixed `stations/opt5_rim.py` on the 6 Option 5 places (Jockey_247, ReadySetGo_362,
           Jockey_593, O15, O10, O04) + ReadySetGo_362 before/after sliver check + updated <=1800 px eye zoom.
  Part 3B: Outline-cut ablation (`F`, `L12`, `no_outline_pull`, `no_outline_smoothing`, `no_fullsize_cut`,
           `all_three_off`) on O15 (ear + hand), O10 (coat hem), O04 (dark line at ear), and Jockey_247
           (rider helmet rim) -> ONE clean <=1800 px comparison contact sheet with `F` beside it!

Run on GPU once the exclusive GPU lock is free:
  D:\\hfr\\venv\\Scripts\\python.exe -u -I -B D:\\codex\\reviews-scratch\\dj-base\\results\\entry41\\run_3_outline_and_opt5.py --device cuda
"""
from __future__ import annotations

import argparse
import gc
import importlib.util
import json
import os
import sys
import time
from typing import Any, Dict, List, Optional, Tuple

import cv2
import numpy as np
import torch

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import datasets
import ext_modules
import metrics
from settings import load_registry
from stations.pipeline import DejudderPipeline
from stations.station1_time import run_station1_time
from stations.station2_motion_in import run_station2_motion_in
from stations.station3_things_order import run_station3_things_order
from stations.station4_thing_motion import run_station4_thing_motion
from stations.station5_background import run_station5_background
from stations.station6_drawing import run_station6_drawing
from stations.station7_limits_checks import run_station7_limits_checks

OUT_DIR = os.path.dirname(os.path.abspath(__file__))
PREFIX_OPT5_PATH = r"D:\codex\reviews-scratch\layers-options\setL_v5c\opt5_rim.py"


def _clear_cuda() -> None:
    gc.collect()
    if torch.cuda.is_available():
        torch.cuda.empty_cache()


def _spec_by_id(manifest: Dict[str, Any], group: str, item_id: str) -> Dict[str, Any]:
    for item in manifest["full"][group]:
        if item["id"] == item_id:
            return item
    raise KeyError(f"{group}/{item_id} not found in manifest")


def _make_source(group: str, spec: Dict[str, Any], manifest: Dict[str, Any], device: torch.device):
    if group == "races":
        return datasets.RaceCutoutSource(spec, manifest, device, repair_tag="M")
    if group == "film_places":
        return datasets.FilmPlaceSource(spec, manifest, device)
    raise ValueError(f"Unsupported group {group!r}")


def _crop_bgr(bgr: np.ndarray, x: int, y: int, w: int, h: int) -> np.ndarray:
    H, W = bgr.shape[:2]
    x0 = max(0, min(W - w, int(x)))
    y0 = max(0, min(H - h, int(y)))
    return bgr[y0 : y0 + h, x0 : x0 + w]


def _annotate(bgr: np.ndarray, label: str, panel_w: int, panel_h: int) -> np.ndarray:
    im = cv2.resize(bgr, (panel_w, panel_h), interpolation=cv2.INTER_NEAREST if panel_w >= bgr.shape[1] else cv2.INTER_AREA)
    bar = 24
    out = np.full((panel_h + bar, panel_w, 3), 24, dtype=np.uint8)
    out[bar:, :] = im
    cv2.putText(out, label, (5, 17), cv2.FONT_HERSHEY_SIMPLEX, 0.44, (240, 240, 240), 1, cv2.LINE_AA)
    return out


def _stack_sheet(rows_panels: List[List[np.ndarray]], gap: int = 8) -> np.ndarray:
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


def _run_st1_to_st5(src: Any, k: int, s: float, sw_l12: Dict[str, Any], film_hz: float, device: torch.device):
    t0 = time.perf_counter()
    st1, eff = run_station1_time(src, k, s, sw_l12, film_hz=film_hz)
    st2 = run_station2_motion_in(eff, st1, sw_l12, device)
    st3 = run_station3_things_order(eff, st1, st2, sw_l12, device)
    st4 = run_station4_thing_motion(eff, st1, st2, st3, sw_l12, device)
    st5 = run_station5_background(eff, st1, st2, st3, sw_l12, device)
    ms = round((time.perf_counter() - t0) * 1000.0, 1)
    return st1, eff, st2, st3, st4, st5, ms


def run_part3a_opt5_sliver_recheck(
    manifest: Dict[str, Any],
    registry: Any,
    device: torch.device,
) -> List[Dict[str, Any]]:
    """Re-run fixed Option 5 (`stations/opt5_rim.py`) on the 6 Option 5 places + ReadySetGo_362 sliver zoom."""
    print(f"[3a] Option 5 module path = {ext_modules.opt5_module_path()}", flush=True)
    _, sw_l12 = registry.resolve_preset("L12")
    _, sw_opt5 = registry.resolve_preset("L12", overrides={"opt5_rim_limits": True})

    # Exact 6 Option 5 places matching results/option5/option5_stats.json + exact eye-zoom crop centers (4K abs x, y)
    places = [
        ("races", "Jockey_247", 0, 4, 0.8, (1940, 620)),       # horse ear/mane/rider rim
        ("races", "ReadySetGo_362", 1, 2, 0.4, (866, 1356)),   # exact horse-back bright sliver zone (962,1452)!
        ("races", "Jockey_593", -1, 2, 0.4, (760, 440)),       # horse muzzle/rein rim
        ("film_places", "O15", 4, 2, 0.4, (2372, 1117)),       # hand specks
        ("film_places", "O10", 2, 2, 0.4, (1318, 1737)),       # coat hem
        ("film_places", "O04", 2, 1, 0.5, (1607, 1017)),       # ear dark line
    ]

    stats_rows: List[Dict[str, Any]] = []
    sheet_rows: List[List[np.ndarray]] = []

    for grp, item_id, k, j, s_val, (zx, zy) in places:
        spec = _spec_by_id(manifest, grp, item_id)
        src = _make_source(grp, spec, manifest, device)
        box = tuple(spec["crop"]) if (grp == "races" and spec.get("crop") is not None) else None
        hdr = bool(getattr(src, "hdr", False))
        film_hz = float(spec.get("film_hz", 24000.0 / 1001.0))

        st1, eff, st2, st3, st4, st5, st15_ms = _run_st1_to_st5(src, k, s_val, sw_l12, film_hz, device)

        t0 = time.perf_counter()
        st6_l12 = run_station6_drawing(eff, st1, st2, st3, st4, st5, sw_l12, device)
        st6_l12_ms = round((time.perf_counter() - t0) * 1000.0, 1)
        st7_l12 = run_station7_limits_checks(eff, st1, st3, st4, st5, st6_l12, sw_l12, device, motion_in=st2)
        O_l12, C_l12 = st7_l12.O.detach().cpu(), st7_l12.C.detach().cpu()
        fb_l12 = round(float(st7_l12.would_need_fallback_pct), 4)
        del st6_l12, st7_l12
        _clear_cuda()

        t0 = time.perf_counter()
        st6_o5 = run_station6_drawing(eff, st1, st2, st3, st4, st5, sw_opt5, device)
        st6_o5_ms = round((time.perf_counter() - t0) * 1000.0, 1)
        st7_o5 = run_station7_limits_checks(eff, st1, st3, st4, st5, st6_o5, sw_opt5, device, motion_in=st2)
        O_o5, C_o5 = st7_o5.O.detach().cpu(), st7_o5.C.detach().cpu()
        fb_o5 = round(float(st7_o5.would_need_fallback_pct), 4)
        del st6_o5, st7_o5
        _clear_cuda()

        # On ReadySetGo_362, ALSO compare against read-only pre-fix opt5_rim.py on the exact same st1..st5!
        prefix_max_dy = None
        fixed_vs_prefix_max_dy = None
        O_pre_bgr = None
        if item_id == "ReadySetGo_362" and os.path.isfile(PREFIX_OPT5_PATH):
            old_cached = ext_modules._LOADED.pop("dj_ext_opt5_rim", None)
            try:
                spec_p = importlib.util.spec_from_file_location("_entry41_ro_prefix_opt5", PREFIX_OPT5_PATH)
                mod_p = importlib.util.module_from_spec(spec_p)
                spec_p.loader.exec_module(mod_p)
                ext_modules._LOADED["dj_ext_opt5_rim"] = mod_p
                st6_pre = run_station6_drawing(eff, st1, st2, st3, st4, st5, sw_opt5, device)
                O_pre, C_pre = st6_pre.O.detach().cpu(), st6_pre.C.detach().cpu()
                prefix_max_dy = round(float((O_pre - O_l12).abs().max().item()), 2)
                fixed_vs_prefix_max_dy = round(float((O_o5 - O_pre).abs().max().item()), 2)
                O_pre_bgr = metrics.yuv_to_bgr8(O_pre, C_pre, hdr=hdr)
                del st6_pre, O_pre, C_pre
            finally:
                ext_modules._LOADED.pop("dj_ext_opt5_rim", None)
                if old_cached is not None:
                    ext_modules._LOADED["dj_ext_opt5_rim"] = old_cached
            _clear_cuda()

        del st1, eff, st2, st3, st4, st5
        _clear_cuda()

        dy = (O_o5 - O_l12).abs()
        dc = (C_o5 - C_l12).abs()
        rec: Dict[str, Any] = {
            "id": item_id,
            "group": grp,
            "pair_k": k,
            "s": s_val,
            "st15_ms": st15_ms,
            "st6_l12_ms": st6_l12_ms,
            "st6_opt5_fixed_ms": st6_o5_ms,
            "px_changed_gt0p5_pct": round(100.0 * float((dy > 0.5).float().mean().item()), 4),
            "max_abs_dY_10bit": round(float(dy.max().item()), 2),
            "max_abs_dC_10bit": round(float(dc.max().item()), 2),
            "fb_l12_pct": fb_l12,
            "fb_opt5_fixed_pct": fb_o5,
        }
        if prefix_max_dy is not None:
            rec["prefix_opt5_max_abs_dY_10bit"] = prefix_max_dy
            rec["opt5_fixed_vs_prefix_max_abs_dY_10bit"] = fixed_vs_prefix_max_dy

        has_truth = (grp == "races") or bool(spec.get("has_truth", False))
        tr_y = tr_u = None
        if has_truth:
            tr = src.truth(k, j)
            if tr is not None:
                tr_y, tr_u = tr[0].cpu(), tr[1].cpu()

        fk_y, fk_u = src.frame(k)[0].cpu(), src.frame(k)[1].cpu()
        fk1_y, fk1_u = src.frame(k + 1)[0].cpu(), src.frame(k + 1)[1].cpu()
        if tr_y is not None:
            d_l12 = metrics.score_picture_dual_ref(
                O_l12, fk_y, fk1_y, tr_y, s_val, box=box, o_uv=C_l12, frame_k_uv=fk_u, frame_k1_uv=fk1_u, t_uv=tr_u
            )
            d_o5 = metrics.score_picture_dual_ref(
                O_o5, fk_y, fk1_y, tr_y, s_val, box=box, o_uv=C_o5, frame_k_uv=fk_u, frame_k1_uv=fk1_u, t_uv=tr_u
            )
            cmp = metrics.compare_area_vs_reference(O_o5, O_l12, tr_y, box=box, cand_uv=C_o5, ref_uv=C_l12, truth_uv=tr_u)
            rec.update(
                {
                    "l12_old_rem": d_l12["hold_k"]["removed_pct"],
                    "l12_old_dmg": d_l12["hold_k"]["damaged_pct"],
                    "l12_new_rem": d_l12["nearest"]["removed_pct"],
                    "l12_new_dmg": d_l12["nearest"]["damaged_pct"],
                    "opt5_old_rem": d_o5["hold_k"]["removed_pct"],
                    "opt5_old_dmg": d_o5["hold_k"]["damaged_pct"],
                    "opt5_new_rem": d_o5["nearest"]["removed_pct"],
                    "opt5_new_dmg": d_o5["nearest"]["damaged_pct"],
                    "y_better_vs_L12_pct": cmp["area_better_pct"],
                    "y_worse_vs_L12_pct": cmp["area_worse_pct"],
                    "c_better_vs_L12_pct": cmp.get("colour_area_better_pct"),
                    "c_worse_vs_L12_pct": cmp.get("colour_area_worse_pct"),
                }
            )
        stats_rows.append(rec)
        print(
            f"[3a] {item_id:15s} max_dY={rec['max_abs_dY_10bit']:6.2f} (pre={prefix_max_dy}) "
            f"max_dC={rec['max_abs_dC_10bit']:6.2f} chg={rec['px_changed_gt0p5_pct']:.3f}% "
            f"new_rem={rec.get('l12_new_rem')}->{rec.get('opt5_new_rem')}",
            flush=True,
        )

        # Eye-zoom crops (192x192 displayed at 436x280? Use 192x192 scaled 2x -> 384x384, 4 cols = 1576 px <= 1800 px)
        l12_bgr = metrics.yuv_to_bgr8(O_l12, C_l12, hdr=hdr)
        o5_bgr = metrics.yuv_to_bgr8(O_o5, C_o5, hdr=hdr)
        ref_bgr = metrics.yuv_to_bgr8(tr_y, tr_u, hdr=hdr) if tr_y is not None else metrics.yuv_to_bgr8(fk_y, fk_u, hdr=hdr)
        ref_lbl = "Real truth" if tr_y is not None else "Film frame A"
        diff_vis = np.clip(np.abs(o5_bgr.astype(np.int16) - l12_bgr.astype(np.int16)) * 4, 0, 255).astype(np.uint8)

        cw_z = 192
        c_ref = _crop_bgr(ref_bgr, zx, zy, cw_z, cw_z)
        c_l12 = _crop_bgr(l12_bgr, zx, zy, cw_z, cw_z)
        c_o5 = _crop_bgr(o5_bgr, zx, zy, cw_z, cw_z)
        c_p4 = _crop_bgr(O_pre_bgr, zx, zy, cw_z, cw_z) if O_pre_bgr is not None else _crop_bgr(diff_vis, zx, zy, cw_z, cw_z)
        p4_lbl = f"Pre-fix opt5 (max dY={prefix_max_dy})" if O_pre_bgr is not None else f"|opt5_fix - L12| x4 (max={rec['max_abs_dY_10bit']})"
        sheet_rows.append(
            [
                _annotate(c_ref, f"{item_id} {ref_lbl} ({zx},{zy})", 384, 384),
                _annotate(c_l12, f"{item_id} L12", 384, 384),
                _annotate(c_o5, f"{item_id} opt5_fixed (max dY={rec['max_abs_dY_10bit']})", 384, 384),
                _annotate(c_p4, p4_lbl, 384, 384),
            ]
        )
        src.clear_buffers()
        _clear_cuda()

    cv2.imwrite(os.path.join(OUT_DIR, "entry41_3a_opt5_eye_zoom.png"), _stack_sheet(sheet_rows))
    with open(os.path.join(OUT_DIR, "entry41_3a_opt5_stats.json"), "w", encoding="utf-8") as fh:
        json.dump(stats_rows, fh, indent=2)

    md_lines = [
        "# Entry #41 Item 3A — Fixed Option 5 (`stations/opt5_rim.py`) Across 6 Places",
        "",
        "| Place | max dY (10b) | Pre-fix max dY | max dC (10b) | Changed % | L12 -> opt5_fix (NEW rem/dmg) | Y better/worse vs L12 % |",
        "|---|---:|---:|---:|---:|---|---|",
    ]
    for r in stats_rows:
        pre_s = str(r.get("prefix_opt5_max_abs_dY_10bit", "-"))
        sc_s = f"{r['l12_new_rem']}/{r['l12_new_dmg']} -> {r['opt5_new_rem']}/{r['opt5_new_dmg']}" if "l12_new_rem" in r else "N/A(24p)"
        bw_s = f"+{r['y_better_vs_L12_pct']} / -{r['y_worse_vs_L12_pct']}" if "y_better_vs_L12_pct" in r else "-"
        md_lines.append(
            f"| {r['id']} | {r['max_abs_dY_10bit']} | {pre_s} | {r['max_abs_dC_10bit']} | "
            f"{r['px_changed_gt0p5_pct']:.3f} | {sc_s} | {bw_s} |"
        )
    with open(os.path.join(OUT_DIR, "entry41_3a_opt5_summary.md"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(md_lines) + "\n")
    return stats_rows


def run_part3b_outline_ablation(
    manifest: Dict[str, Any],
    registry: Any,
    device: torch.device,
) -> List[Dict[str, Any]]:
    """Run separate outline-cut ablation (`F`, `L12`, `no_pull`, `no_smooth`, `no_fullcut`, `all_3_off`) on O15, O10, O04, Jockey_247."""
    _, sw_l12 = registry.resolve_preset("L12")
    pipe = DejudderPipeline(registry=registry, cache=None, device=device)

    ablation_places = [
        {
            "group": "film_places",
            "id": "O15",
            "k": 4,
            "j": 2,
            "s": 0.4,
            "crops": [
                ("O15 ear cut", 347, 772, 192),
                ("O15 hand specks", 2372, 1117, 192),
            ],
        },
        {
            "group": "film_places",
            "id": "O10",
            "k": 2,
            "j": 2,
            "s": 0.4,
            "crops": [
                ("O10 coat hem", 1318, 1737, 192),
            ],
        },
        {
            "group": "film_places",
            "id": "O04",
            "k": 2,
            "j": 1,
            "s": 0.5,
            "crops": [
                ("O04 ear dark line", 1607, 1017, 192),
            ],
        },
        {
            "group": "races",
            "id": "Jockey_247",
            "k": 0,
            "j": 4,
            "s": 0.8,
            "crops": [
                ("Jockey_247 helmet", 2048, 224, 224),
            ],
        },
    ]

    variants = [
        ("L12", True, True, False),
        ("no_pull", False, True, False),
        ("no_smooth", True, False, False),
        ("no_fullcut", True, True, True),
        ("all_3_off", False, False, True),
    ]

    all_stats: List[Dict[str, Any]] = []
    sheet_rows: List[List[np.ndarray]] = []
    # 6 columns x 288 px + 7 * 8 gap = 1784 px <= 1800 px!
    PANEL_W = 288

    for pl in ablation_places:
        grp, item_id, k, j, s_val = pl["group"], pl["id"], pl["k"], pl["j"], pl["s"]
        spec = _spec_by_id(manifest, grp, item_id)
        src = _make_source(grp, spec, manifest, device)
        box = tuple(spec["crop"]) if (grp == "races" and spec.get("crop") is not None) else None
        hdr = bool(getattr(src, "hdr", False))
        film_hz = float(spec.get("film_hz", 24000.0 / 1001.0))

        # 1. Preset F (reference beside ablation)
        out_f = pipe.run(src, k, s_val, preset="F", engine="frozen_plain", film_hz=film_hz)
        O_f, C_f = out_f.O.detach().cpu(), out_f.C.detach().cpu()
        del out_f
        _clear_cuda()

        # 2. Stations 1..5 ONCE (100% identical across all 5 Station 6 outline toggles!)
        st1, eff, st2, st3, st4, st5, st15_ms = _run_st1_to_st5(src, k, s_val, sw_l12, film_hz, device)

        renders: Dict[str, Tuple[torch.Tensor, torch.Tensor]] = {"F": (O_f, C_f)}
        bgrs: Dict[str, np.ndarray] = {"F": metrics.yuv_to_bgr8(O_f, C_f, hdr=hdr)}

        for vname, pull, smooth, no_full in variants:
            sw_v = dict(sw_l12)
            sw_v["outline_pull"] = pull
            sw_v["outline_smoothing"] = smooth
            st6_v = run_station6_drawing(
                eff, st1, st2, st3, st4, st5, sw_v, device, ablate_no_fullsize_cut=no_full
            )
            st7_v = run_station7_limits_checks(eff, st1, st3, st4, st5, st6_v, sw_v, device, motion_in=st2)
            O_v, C_v = st7_v.O.detach().cpu(), st7_v.C.detach().cpu()
            del st6_v, st7_v
            _clear_cuda()
            renders[vname] = (O_v, C_v)
            bgrs[vname] = metrics.yuv_to_bgr8(O_v, C_v, hdr=hdr)

        del st1, eff, st2, st3, st4, st5
        _clear_cuda()

        has_truth = (grp == "races") or bool(spec.get("has_truth", False))
        tr_y = tr_u = None
        if has_truth:
            tr = src.truth(k, j)
            if tr is not None:
                tr_y, tr_u = tr[0].cpu(), tr[1].cpu()
        fk_y, fk_u = src.frame(k)[0].cpu(), src.frame(k)[1].cpu()
        fk1_y, fk1_u = src.frame(k + 1)[0].cpu(), src.frame(k + 1)[1].cpu()

        place_stat: Dict[str, Any] = {"id": item_id, "group": grp, "pair_k": k, "s": s_val, "variants": {}}
        O_l12_ref = renders["L12"][0]
        for cname in ("F", "L12", "no_pull", "no_smooth", "no_fullcut", "all_3_off"):
            O_v, C_v = renders[cname]
            v_info: Dict[str, Any] = {
                "vs_L12_max_dY": round(float((O_v - O_l12_ref).abs().max().item()), 2),
                "vs_L12_pct_gt_0p5": round(100.0 * float(((O_v - O_l12_ref).abs() > 0.5).float().mean().item()), 4),
            }
            if tr_y is not None:
                dual = metrics.score_picture_dual_ref(
                    O_v, fk_y, fk1_y, tr_y, s_val, box=box, o_uv=C_v, frame_k_uv=fk_u, frame_k1_uv=fk1_u, t_uv=tr_u
                )
                v_info["old_hold_k_rem"] = dual["hold_k"]["removed_pct"]
                v_info["old_hold_k_dmg"] = dual["hold_k"]["damaged_pct"]
                v_info["new_nearest_rem"] = dual["nearest"]["removed_pct"]
                v_info["new_nearest_dmg"] = dual["nearest"]["damaged_pct"]
                v_info["worst_1pct"] = dual["nearest"]["worst_1pct"]
            place_stat["variants"][cname] = v_info
            print(
                f"[3b] {item_id:10s} {cname:10s} vs_L12_max_dY={v_info['vs_L12_max_dY']:6.2f} "
                f"chg={v_info['vs_L12_pct_gt_0p5']:.3f}% "
                f"new={v_info.get('new_nearest_rem')}/{v_info.get('new_nearest_dmg')}",
                flush=True,
            )

        for crop_title, cx, cy, csz in pl["crops"]:
            row_panels = []
            for cname in ("F", "L12", "no_pull", "no_smooth", "no_fullcut", "all_3_off"):
                crop_im = _crop_bgr(bgrs[cname], cx, cy, csz, csz)
                lbl = f"{crop_title} | F" if cname == "F" else cname
                row_panels.append(_annotate(crop_im, lbl, PANEL_W, PANEL_W))
            sheet_rows.append(row_panels)

        all_stats.append(place_stat)
        renders.clear()
        bgrs.clear()
        src.clear_buffers()
        _clear_cuda()

    cv2.imwrite(os.path.join(OUT_DIR, "entry41_3b_outline_ablation.png"), _stack_sheet(sheet_rows))
    with open(os.path.join(OUT_DIR, "entry41_3b_outline_ablation_stats.json"), "w", encoding="utf-8") as fh:
        json.dump(all_stats, fh, indent=2)

    md_lines = [
        "# Entry #41 Item 3B — Outline-Cut Ablation (`O15`, `O10`, `O04` ear, `Jockey_247` helmet)",
        "",
        "| Place | Variant | vs L12 max dY | vs L12 chg % | OLD `hold_k` rem/dmg | NEW `nearest` rem/dmg | Worst 1% |",
        "|---|---|---:|---:|---:|---:|---:|",
    ]
    for ps in all_stats:
        for vn, vi in ps["variants"].items():
            old_s = f"{vi['old_hold_k_rem']}/{vi['old_hold_k_dmg']}" if "old_hold_k_rem" in vi else "N/A(24p)"
            new_s = f"{vi['new_nearest_rem']}/{vi['new_nearest_dmg']}" if "new_nearest_rem" in vi else "N/A(24p)"
            w1_s = f"{vi['worst_1pct']}" if "worst_1pct" in vi else "-"
            md_lines.append(
                f"| {ps['id']} | {vn} | {vi['vs_L12_max_dY']} | {vi['vs_L12_pct_gt_0p5']:.3f} | "
                f"{old_s} | {new_s} | {w1_s} |"
            )
    with open(os.path.join(OUT_DIR, "entry41_3b_outline_ablation_summary.md"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(md_lines) + "\n")
    return all_stats


def main() -> None:
    ap = argparse.ArgumentParser(description="Entry #41 Item 3A (Option 5 fix) & Item 3B (Outline ablation) GPU runner")
    ap.add_argument("--device", default="cuda")
    ap.add_argument("--skip-3a", action="store_true")
    ap.add_argument("--skip-3b", action="store_true")
    args = ap.parse_args()

    device = torch.device(args.device)
    manifest = datasets.load_manifest()
    registry = load_registry()
    os.makedirs(OUT_DIR, exist_ok=True)

    if not args.skip_3a:
        run_part3a_opt5_sliver_recheck(manifest, registry, device)
    if not args.skip_3b:
        run_part3b_outline_ablation(manifest, registry, device)
    print("[entry41_3] ALL DONE.", flush=True)


if __name__ == "__main__":
    main()
