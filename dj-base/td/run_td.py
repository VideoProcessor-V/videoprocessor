"""run_td.py: Unified CLI runner for the TD skeleton inside dj-base (`OFF`, `CORE`, `ENGINE`).

Follows `dj-base/run.py` conventions:
  - Reuses `dj-base`'s `StageCache` (`cache.py`) under `dj-base/td/cache`.
  - Runs `OFF`, `CORE`, or `ENGINE` across BOTH Part 2a (exact motion) and Part 2b (real motion
    races with real `.nvf` vectors + 6 ordinary film places).
  - Never silently substitutes motion sources (MUST-FIX #3): `motion_source_actual` is recorded in
    every table row and contact sheet title.
  - Scores real-vs-invented detail strictly on clean planes (MUST-FIX #5: zero grain-stripping bias).
  - Outputs unified Markdown/CSV/JSON tables + eye-first contact sheets (`spoiled / OFF / CORE /
    plain sharpen / original`) + 10-shown-picture color steadiness rows.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys
from typing import Any, Dict, List, Optional, Sequence, Tuple

import torch

_TD_DIR = os.path.dirname(os.path.abspath(__file__))
_DJ_ROOT = os.path.dirname(_TD_DIR)
for _p in (_DJ_ROOT, os.path.dirname(_DJ_ROOT)):
    if _p not in sys.path and os.path.isfile(os.path.join(_p, "contracts.py")):
        sys.path.insert(0, _p)
if _DJ_ROOT not in sys.path:
    sys.path.insert(0, _DJ_ROOT)

from cache import StageCache
from contracts import FRAME_FETCH_THING_BG, FrameFetchVisibility
import ops
from stations.frame_fetch import fetch_frame_place
from td.contracts_td import (
    IllegalMidSceneToggleError,
    ShownPictureSample,
    TdFinalOutput,
    TdFrameSource,
)
from td.inputs_td import (
    VPV_MULTIFRAME_SEPARATOR_COMMIT,
    VPV_MULTIFRAME_SEPARATOR_NAME,
    VPV_MULTIFRAME_SPLIT_LAW_TAG,
    assert_multiframe_grain_split,
    assert_not_single_frame_grain_split,
)
from td.material import (
    MaterialTdSource,
    RealClipTdSource,
    ShiftedExactMotionSource,
    SpoiledSequenceBundle,
    build_part2b_spoiled_bundle,
    generate_banding_gradient_sequence,
    generate_exact_motion_sequence,
    load_td_material_manifest,
    scan_local_soft_candidates,
    spoil_banding_sequence,
    spoil_exact_sequence,
    validate_build_fresh_disjoint,
)
from td.metrics_td import (
    MOTION_ERROR_SHIFT_PX,
    _highpass_fine,
    build_banding_contact_sheet,
    build_keyframe_row_sheet,
    build_prepared_debander_comparison_schema,
    build_prepared_pulse_comparison_schema,
    build_td_contact_sheet,
    build_ten_frame_row_sheet,
    measure_banding_metrics,
    measure_colour_apart,
    measure_edge_and_occlusion_harm,
    measure_grain_kept,
    measure_keyframe_pulsing,
    measure_real_vs_invented_detail,
    measure_real_vs_invented_per_band,
    measure_temporal_flicker,
    measure_temporal_flicker_per_band,
    plain_sharpen_matched_strength,
    write_td_report,
)
from td.pipeline_td import TdPipeline
from td.settings_td import load_td_registry, parse_td_set_args
from td.slots_td import validate_band_max
from td.t2_align import _make_default_open_cut, _to_half_res_flow


def _default_six_regions(H4: int, W4: int) -> Dict[str, Tuple[int, int, int, int]]:
    zw, zh = W4 // 3, H4 // 2
    return {
        "skin": (0, 0, zw, zh),
        "hair": (zw, 0, zw, zh),
        "cloth": (2 * zw, 0, W4 - 2 * zw, zh),
        "lettering": (0, zh, zw, H4 - zh),
        "moving_edge": (zw, zh, zw, H4 - zh),
        "plain_wall": (2 * zw, zh, W4 - 2 * zw, H4 - zh),
    }


def _extract_chosen_donors(out: Any) -> List[Any]:
    if getattr(out, "chosen_donors", None):
        return list(out.chosen_donors)
    diag = getattr(out, "diagnostics", None) or {}
    if diag.get("chosen_donors"):
        return list(diag["chosen_donors"])
    return []


def _grain_column_label_from_split(sp: Any) -> str:
    tag_low = str(getattr(sp, "separator_tag", "") or "").lower()
    law_low = str(getattr(sp, "split_law", "") or "").lower()
    if (
        law_low == VPV_MULTIFRAME_SPLIT_LAW_TAG.lower()
        or "vpv_multiframe" in tag_low
        or "multi_frame_8back_4ahead" in tag_low
    ):
        return "vpv_multiframe"
    return "grain known"


def _assert_not_standin_in_handover(
    ms_actual: str,
    *,
    forbid_standin_in_handover: bool,
    context: str = "",
) -> None:
    if forbid_standin_in_handover and "standin" in str(ms_actual or "").lower():
        raise ValueError(
            f"Stand-in motion {ms_actual!r} is forbidden in handed-over tables (Owner Change #16)"
            + (f" [{context}]" if context else "")
            + "!"
        )


# ==============================================================================
# Entry #19: Motion-Error Tolerance Curve Runner
# ==============================================================================
def measure_motion_error_curve(
    bundle: SpoiledSequenceBundle,
    cur_idx: int,
    *,
    preset: str = "CORE",
    overrides: Optional[Dict[str, Any]] = None,
    shifts_px: Sequence[float] = MOTION_ERROR_SHIFT_PX,
    device: torch.device = torch.device("cpu"),
    cache: Optional[StageCache] = None,
) -> Dict[str, Any]:
    """Evaluate per-band (`H`, `M`, `L`) quality at `shift = 0.0` plus every shift in `shifts_px`
    (`0.1, 0.25, 0.5, 1.0, 2.0` 4K px) using `ShiftedExactMotionSource`."""
    registry = load_td_registry()
    pipe = TdPipeline(registry=registry, cache=cache, device=device)
    base_src = MaterialTdSource(bundle, device=device)

    cur = int(cur_idx)
    orig_y = bundle.seq.orig_frames[cur][0].to(device)
    sp_split = base_src.grain_split(cur)
    assert sp_split is not None

    eff_ov = dict(overrides or {})
    eff_ov["motion_source"] = "exact"
    # Entry #19 / B7: un-gated physical motion-error tolerance curve defaults to weight_mode="mean"
    # (unless caller explicitly overrides weight_mode) so donor weights do not shut down via fbZeroPx.
    eff_ov.setdefault("weight_mode", "mean")
    eng, sw = registry.resolve_preset(preset, overrides=eff_ov)

    shift_list = [0.0] + [float(s) for s in shifts_px]
    points: List[Dict[str, Any]] = []

    for s_px in shift_list:
        src_s: Any = base_src if s_px == 0.0 else ShiftedExactMotionSource(base_src, cur_idx=cur, shift_px=s_px)
        out = pipe.run(src_s, cur, preset=preset, switches=sw, engine=eng)
        cand_clean = out.clean_out_y if out.clean_out_y is not None else sp_split.clean_y
        pb = measure_real_vs_invented_per_band(cand_clean, sp_split.clean_y, orig_y)
        ms_act = str(out.diagnostics.get("motion_source_actual", src_s.motion_source_actual("exact")))
        mean_w_sum = (
            float(out.t3.weights_band.sum(dim=1).mean())
            if (out.t3 is not None and out.t3.weights_band.numel() > 0)
            else 0.0
        )
        points.append(
            {
                "shift_px": float(s_px),
                "motion_source_actual": ms_act,
                "mean_donor_weight_sum": round(mean_w_sum, 6),
                "bands": {
                    b: {
                        "real_recovered_share": pb[b]["real_recovered_share"],
                        "real_share_of_added": pb[b]["real_share_of_added"],
                        "invented_share_of_added": pb[b]["invented_share_of_added"],
                        "net_mae_gain_vs_spoiled": pb[b]["net_mae_gain_vs_spoiled"],
                        "band_mae_cand": pb[b]["band_mae_cand"],
                        "band_mae_spoiled": pb[b]["band_mae_spoiled"],
                    }
                    for b in ("H", "M", "L")
                },
                "total": pb["total"],
            }
        )

    # First tested shift in `shifts_px` where each band loses (net_mae_gain_vs_spoiled <= 0 or invented > real)
    band_loss_threshold_px: Dict[str, Optional[float]] = {"H": None, "M": None, "L": None}
    for b in ("H", "M", "L"):
        for pt in points[1:]:
            bd = pt["bands"][b]
            if bd["net_mae_gain_vs_spoiled"] <= 0.0 or bd["invented_share_of_added"] > bd["real_share_of_added"]:
                band_loss_threshold_px[b] = float(pt["shift_px"])
                break

    return {
        "scene_id": str(bundle.seq.scene_id),
        "cur_idx": cur,
        "preset": str(preset),
        "weight_mode": str(sw["weight_mode"]),
        "shifts_px": shift_list,
        "points": points,
        "band_loss_threshold_px": band_loss_threshold_px,
    }


def _infer_keyframe_indices(
    explicit_kfs: Optional[Sequence[int]] = None,
    item: Optional[Dict[str, Any]] = None,
    bundle: Any = None,
) -> List[int]:
    if explicit_kfs is not None:
        return sorted({int(k) for k in explicit_kfs})
    if item is not None and item.get("keyframe_indices") is not None:
        return sorted({int(k) for k in item["keyframe_indices"]})
    if bundle is not None:
        bk = getattr(bundle, "keyframe_indices", None)
        if bk is not None:
            return sorted({int(k) for k in bk})
        notes = getattr(bundle, "notes", None)
        if isinstance(notes, dict) and notes.get("keyframe_indices") is not None:
            return sorted({int(k) for k in notes["keyframe_indices"]})
    return []


def _compute_kf_pulsing_fields(
    frames_y: Sequence[torch.Tensor],
    *,
    frame_indices_global: Sequence[int],
    keyframe_indices: Sequence[int],
    orig_frames_y: Optional[Sequence[torch.Tensor]] = None,
) -> Tuple[Dict[str, Any], Optional[Dict[str, Any]], List[int]]:
    """Compute H1 keyframe pulsing row fields with exact contract keys."""
    idx_map = {int(g): pos for pos, g in enumerate(frame_indices_global)}
    local_kfs = sorted({idx_map[int(k)] for k in keyframe_indices if int(k) in idx_map})
    interior_kfs = [k for k in local_kfs if 0 < k < len(frames_y)]
    if len(local_kfs) >= 2 or len(interior_kfs) > 0:
        kp = measure_keyframe_pulsing(
            frames_y,
            keyframe_indices=local_kfs,
            orig_frames_y=orig_frames_y,
        )
        def _opt_float(v: Any) -> Optional[float]:
            return None if v is None else float(v)

        base_status = str(kp.get("status", "measured"))
        flat_bands = [b for b in ("H", "M", "L") if kp.get(b, {}).get("status") == "undefined (flat ref)"]
        if len(flat_bands) == 3:
            kf_status = "undefined (flat ref)"
        elif flat_bands:
            kf_status = f"{base_status} (flat ref: {','.join(flat_bands)})"
        else:
            kf_status = base_status

        fields: Dict[str, Any] = {
            "kf_pulsing_status": kf_status,
            "kf_jump_H_pct": _opt_float(kp["H"]["keyframe_jump_pct"]),
            "kf_jump_M_pct": _opt_float(kp["M"]["keyframe_jump_pct"]),
            "kf_jump_L_pct": _opt_float(kp["L"]["keyframe_jump_pct"]),
            "kf_abs_jump_H_pct": _opt_float(kp["H"]["mean_abs_jump_pct"]),
            "kf_abs_jump_M_pct": _opt_float(kp["M"]["mean_abs_jump_pct"]),
            "kf_abs_jump_L_pct": _opt_float(kp["L"]["mean_abs_jump_pct"]),
            "kf_slope_H_pct": _opt_float(kp["H"]["inter_kf_slope_pct_per_frame"]),
            "kf_slope_M_pct": _opt_float(kp["M"]["inter_kf_slope_pct_per_frame"]),
            "kf_slope_L_pct": _opt_float(kp["L"]["inter_kf_slope_pct_per_frame"]),
        }
        return fields, kp, local_kfs

    na_fields: Dict[str, Any] = {
        "kf_pulsing_status": "N/A (<2 keyframes)",
        "kf_jump_H_pct": None,
        "kf_jump_M_pct": None,
        "kf_jump_L_pct": None,
        "kf_abs_jump_H_pct": None,
        "kf_abs_jump_M_pct": None,
        "kf_abs_jump_L_pct": None,
        "kf_slope_H_pct": None,
        "kf_slope_M_pct": None,
        "kf_slope_L_pct": None,
    }
    return na_fields, None, local_kfs


def _pick_kf_sheet_local_idx(local_kfs: Sequence[int], n_frames: int) -> Optional[int]:
    if not local_kfs or n_frames <= 0:
        return None
    interior = [k for k in local_kfs if 0 < k < n_frames]
    if interior:
        return int(interior[0])
    return int(local_kfs[0])


def _is_schedule_entry_effective_off(preset_name: str, overrides: Dict[str, Any]) -> bool:
    """M16: Classify explicit OFF preset AND override-based effective OFF states."""
    if preset_name.upper() == "OFF":
        return True
    if overrides.get("detail_apply") is False:
        return True
    if "neighbour_n" in overrides:
        nn = overrides["neighbour_n"]
        if not isinstance(nn, bool) and int(nn) == 0:
            return True
    if "band_max" in overrides and overrides["band_max"] is not None:
        try:
            bm = validate_band_max(overrides["band_max"])
            if bm["H"] == 0.0 and bm["M"] == 0.0 and bm["L"] == 0.0:
                return True
        except ValueError:
            pass
    if str(overrides.get("weight_mode", "")).strip() == "engine":
        es = overrides.get("engine_strength")
        if es is not None and not isinstance(es, bool) and float(es) == 0.0:
            return True
    return False


# ==============================================================================
# Entries #29 & #30 (B6 / P0-5): Cut-Only Toggle Guard & Mid-Scene Tier Step
# ==============================================================================
def validate_td_scene_toggle_schedule(
    frame_indices: Sequence[int],
    schedule: Sequence[Any],
    *,
    cuts: Sequence[int] = (),
) -> List[Tuple[str, Dict[str, Any]]]:
    """Validate that ON/OFF TD preset toggles occur ONLY at declared scene cuts (Entry #30).

    Active-to-active tier transitions (e.g. Full 8+4 -> Lean 3, both active presets) are ALWAYS
    permitted mid-scene without a cut (Entry #29). Any adjacent `OFF <-> active` transition at a
    frame index not present in `cuts` raises `IllegalMidSceneToggleError`.
    """
    f_list = [int(fi) for fi in frame_indices]
    s_list = list(schedule)
    if len(f_list) != len(s_list):
        raise ValueError(
            f"frame_indices length ({len(f_list)}) must match schedule length ({len(s_list)})"
        )

    normalized: List[Tuple[str, Dict[str, Any]]] = []
    for item in s_list:
        if isinstance(item, str):
            normalized.append((str(item).strip(), {}))
        elif isinstance(item, (tuple, list)) and len(item) >= 1:
            p_name = str(item[0]).strip()
            ov = dict(item[1]) if (len(item) >= 2 and item[1] is not None) else {}
            normalized.append((p_name, ov))
        else:
            raise TypeError(
                f"Schedule entries must be (preset_name, overrides_dict) or preset_name str, got {type(item).__name__}"
            )

    cuts_set = {int(c) for c in cuts}
    for i in range(1, len(f_list)):
        prev_off = _is_schedule_entry_effective_off(normalized[i - 1][0], normalized[i - 1][1])
        cur_off = _is_schedule_entry_effective_off(normalized[i][0], normalized[i][1])
        if cur_off != prev_off and f_list[i] not in cuts_set:
            raise IllegalMidSceneToggleError(
                f"Illegal mid-scene TD ON/OFF toggle between frame {f_list[i - 1]} ({normalized[i - 1][0]!r}) "
                f"and frame {f_list[i]} ({normalized[i][0]!r}) without a scene cut at frame {f_list[i]} "
                f"(cuts={sorted(cuts_set)}). Use mid-scene tier-stepping (Full -> Lean) instead!"
            )
    return normalized


def run_td_sequence_schedule(
    source: TdFrameSource,
    frame_indices: Sequence[int],
    schedule: Sequence[Any],
    *,
    device: torch.device = torch.device("cpu"),
    pipeline: Optional[TdPipeline] = None,
    respect_cuts: bool = True,
) -> List[TdFinalOutput]:
    """Run a per-frame TD preset/override schedule after enforcing Entry #30 cut-only ON/OFF toggle guard."""
    cuts = tuple(getattr(source, "cuts", ())) if respect_cuts else ()
    normalized = validate_td_scene_toggle_schedule(frame_indices, schedule, cuts=cuts)
    pipe = pipeline if pipeline is not None else TdPipeline(device=device)
    outputs: List[TdFinalOutput] = []
    for fi, (preset_name, ov) in zip(frame_indices, normalized):
        outputs.append(pipe.run(source, int(fi), preset=preset_name, overrides=ov))
    return outputs


def evaluate_mid_scene_tier_step(
    source: TdFrameSource,
    frame_indices: Sequence[int],
    *,
    step_at_pos: int = 5,
    full_overrides: Optional[Dict[str, Any]] = None,
    lean_overrides: Optional[Dict[str, Any]] = None,
    device: torch.device = torch.device("cpu"),
    pipeline: Optional[TdPipeline] = None,
) -> Dict[str, Any]:
    """Evaluate Entry #29 mid-scene tier-step from Full (`8 back + 4 ahead`, `neighbour_n=12`)
    on `[:step_at_pos]` to Lean (`neighbour_n=3`) on `[step_at_pos:]` via `run_td_sequence_schedule`."""
    f_list = [int(fi) for fi in frame_indices]
    n = len(f_list)
    step = int(step_at_pos)
    if not (1 <= step < n):
        raise ValueError(f"step_at_pos={step} must satisfy 1 <= step_at_pos < len(frame_indices) ({n})")

    # CORE defaults to weight_mode="engine", which caps K_UNIFIED_MAX_DONORS=3 and would
    # silently truncate Full (8+4 = 12 donors) down to the same 3 donors as Lean (3).
    # Defaulting evaluate_mid_scene_tier_step to weight_mode="mean" matches mean_12 -> mean_3
    # in build_first_table_configs() so all 12 donors genuinely contribute on Full frames and
    # step down cleanly to 3 donors on Lean frames.
    full_ov: Dict[str, Any] = {"weight_mode": "mean", "neighbour_n": 12, "max_back": 8, "max_ahead": 4}
    if full_overrides:
        full_ov.update(full_overrides)
    lean_ov: Dict[str, Any] = {"weight_mode": "mean", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}
    if lean_overrides:
        lean_ov.update(lean_overrides)

    schedule: List[Tuple[str, Dict[str, Any]]] = (
        [("CORE", dict(full_ov)) for _ in range(step)]
        + [("CORE", dict(lean_ov)) for _ in range(n - step)]
    )
    outputs = run_td_sequence_schedule(
        source,
        f_list,
        schedule,
        device=device,
        pipeline=pipeline,
        respect_cuts=True,
    )
    frames_used_per_frame = [len(o.selected_donors) for o in outputs]
    hf_rms_per_frame = [float(torch.sqrt((_highpass_fine(o.out_y) ** 2).mean())) for o in outputs]
    mean_hf = max(1e-6, 0.5 * (hf_rms_per_frame[step - 1] + hf_rms_per_frame[step]))
    jump_rel = abs(hf_rms_per_frame[step] - hf_rms_per_frame[step - 1]) / mean_hf
    jump_pct = 100.0 * jump_rel

    clean_hf_rms_per_frame = [
        float(torch.sqrt((_highpass_fine(o.clean_out_y if o.clean_out_y is not None else o.out_y) ** 2).mean()))
        for o in outputs
    ]
    clean_mean_hf = max(1e-6, 0.5 * (clean_hf_rms_per_frame[step - 1] + clean_hf_rms_per_frame[step]))
    clean_jump_rel = abs(clean_hf_rms_per_frame[step] - clean_hf_rms_per_frame[step - 1]) / clean_mean_hf
    clean_jump_pct = 100.0 * clean_jump_rel

    return {
        "frame_indices": f_list,
        "step_at_pos": step,
        "frames_used_per_frame": frames_used_per_frame,
        "hf_rms_per_frame": [round(v, 6) for v in hf_rms_per_frame],
        "boundary_hf_jump_rel": round(jump_rel, 6),
        "boundary_hf_jump_pct": round(jump_pct, 4),
        "clean_hf_rms_per_frame": [round(v, 6) for v in clean_hf_rms_per_frame],
        "clean_boundary_hf_jump_rel": round(clean_jump_rel, 6),
        "clean_boundary_hf_jump_pct": round(clean_jump_pct, 4),
        "outputs": outputs,
    }


# ==============================================================================
# Entry #13 (B5 / P1-3): Real TdPipeline -> dj-base fetch_frame_place 10-Shown Row
# ==============================================================================
def build_ten_shown_pictures_td_to_dejudder(
    source: TdFrameSource,
    *,
    film_indices: Optional[Sequence[int]] = None,
    preset: str = "CORE",
    overrides: Optional[Dict[str, Any]] = None,
    pipeline: Optional[TdPipeline] = None,
    device: torch.device = torch.device("cpu"),
) -> List[ShownPictureSample]:
    """Build 10 SHOWN pictures (5 TD film frames interleaved with 5 midpoint `moment=0.5` pictures
    drawn via REAL `stations.frame_fetch.fetch_frame_place`) with cumulative tracked `thing_offset_xy`."""
    lo, hi = int(source.lo), int(source.hi)
    if film_indices is None:
        max_start = max(lo, hi - 5)
        start = min(max(lo, lo + 1), max_start)
        f_list = [start + i for i in range(5) if (start + i + 1) <= hi]
    else:
        f_list = [int(fi) for fi in film_indices]
    if not f_list:
        raise ValueError(f"Cannot build TD->de-judder shown row on source [{lo}, {hi}]")
    for fi in f_list:
        if not (lo <= fi < hi):
            raise ValueError(
                f"Each film index {fi} must satisfy source.lo ({lo}) <= fi < source.hi ({hi}) to draw midpoint!"
            )

    pipe = pipeline if pipeline is not None else TdPipeline(device=device)
    eng, sw = pipe.registry.resolve_preset(preset, overrides=overrides)
    ms_used = str(sw.get("motion_source", "ours"))

    needed_frames = sorted({fi for fi in f_list} | {fi + 1 for fi in f_list})
    td_outs: Dict[int, TdFinalOutput] = {}
    for fi in needed_frames:
        td_outs[fi] = pipe.run(source, fi, preset=preset, switches=sw, engine=eng)

    first_y = td_outs[f_list[0]].out_y
    H4, W4 = int(first_y.shape[-2]), int(first_y.shape[-1])
    H, W = H4 // 2, W4 // 2
    grid = ops.get_grid(H, W, device)

    shown: List[ShownPictureSample] = []
    off_x, off_y = 0.0, 0.0
    for idx_i, f_i in enumerate(f_list):
        out_a = td_outs[f_i]
        out_b = td_outs[f_i + 1]
        shown.append(
            ShownPictureSample(
                shown_idx=2 * idx_i,
                luma=out_a.out_y,
                chroma=out_a.out_uv,
                is_film_frame=True,
                film_idx=f_i,
                moment=0.0,
                thing_offset_xy=(off_x, off_y),
                label=f"film_{f_i}",
            )
        )

        mp = source.motion_pair(f_i, ms_used, thing=FRAME_FETCH_THING_BG)
        if mp is None:
            raise ValueError(f"Missing motion_pair(k={f_i}, motion_source={ms_used!r}) for midpoint fetch!")
        fwd_h = _to_half_res_flow(mp[0], H, W, device)
        bwd_h = _to_half_res_flow(mp[1], H, W, device)

        step_x = 2.0 * float(fwd_h[0, H // 2, W // 2])
        step_y = 2.0 * float(fwd_h[1, H // 2, W // 2])

        cut_a = source.cut_state(f_i) or _make_default_open_cut(H, W, device, f_i)
        cut_b = source.cut_state(f_i + 1) or _make_default_open_cut(H, W, device, f_i + 1)
        fwd_map = {f_i: fwd_h}
        bwd_map = {f_i + 1: bwd_h}

        res_a = fetch_frame_place(
            f_i,
            anchor_frame_idx=f_i,
            moment=0.5,
            thing=FRAME_FETCH_THING_BG,
            fwd_motion=fwd_map,
            bwd_motion=bwd_map,
            target_frame_yu=(out_a.out_y, out_a.out_uv),
            target_cut=cut_a,
            grid=grid,
            device=device,
            part_pixel=True,
            fetch_picture=True,
        )
        res_b = fetch_frame_place(
            f_i + 1,
            anchor_frame_idx=f_i,
            moment=0.5,
            thing=FRAME_FETCH_THING_BG,
            fwd_motion=fwd_map,
            bwd_motion=bwd_map,
            target_frame_yu=(out_b.out_y, out_b.out_uv),
            target_cut=cut_b,
            grid=grid,
            device=device,
            part_pixel=True,
            fetch_picture=True,
        )

        assert res_a.luma is not None and res_b.luma is not None
        assert res_a.chroma is not None and res_b.chroma is not None
        # BH5-2 / Entry #13: Midpoint NEVER 50/50 A+B blends — strict single-frame selection.
        H4_m, W4_m = out_a.out_y.shape[-2:]
        Hc_m, Wc_m = out_a.out_uv.shape[-2:]
        res_a_y = res_a.luma[:H4_m, :W4_m]
        res_b_y = res_b.luma[:H4_m, :W4_m]
        res_a_uv = res_a.chroma[:, :Hc_m, :Wc_m]
        res_b_uv = res_b.chroma[:, :Hc_m, :Wc_m]
        va = res_a.visibility[:H4_m, :W4_m] == int(FrameFetchVisibility.VISIBLE)
        vb = res_b.visibility[:H4_m, :W4_m] == int(FrameFetchVisibility.VISIBLE)
        drawn_y = torch.where(va, res_a_y, torch.where(vb, res_b_y, out_a.out_y))
        va_h = va[::2, ::2][:Hc_m, :Wc_m]
        vb_h = vb[::2, ::2][:Hc_m, :Wc_m]
        drawn_uv = torch.where(va_h[None], res_a_uv, torch.where(vb_h[None], res_b_uv, out_a.out_uv))
        # L6: Visibly count midpoint fallback pixels (neither A nor B visible)
        fallback_px = int((~(va | vb)).sum().item())
        drawn_lbl = f"drawn_{f_i}_mid" + (f" [fallback_px={fallback_px}]" if fallback_px > 0 else "")
        shown.append(
            ShownPictureSample(
                shown_idx=2 * idx_i + 1,
                luma=drawn_y,
                chroma=drawn_uv,
                is_film_frame=False,
                film_idx=f_i,
                moment=0.5,
                thing_offset_xy=(off_x + 0.5 * step_x, off_y + 0.5 * step_y),
                label=drawn_lbl,
            )
        )
        off_x += step_x
        off_y += step_y

    return shown


# ==============================================================================
# Entry #20: Single-Slot Leave-One-Out Ablation Runner
# ==============================================================================
def run_single_slot_ablation(
    source: TdFrameSource,
    cur_idx: int,
    base_switches: Dict[str, Any],
    *,
    orig_y: Optional[torch.Tensor] = None,
    orig_uv: Optional[torch.Tensor] = None,
    base_label: str = "BASE",
    device: torch.device = torch.device("cpu"),
    cache: Optional[StageCache] = None,
) -> Dict[str, Any]:
    """Run BASE plus every single-slot-off ablation from `registry.ablation_configs_for_switches`."""
    registry = load_td_registry()
    sw_base = registry.validate_switches(base_switches)
    ablation_specs = registry.ablation_configs_for_switches(sw_base, base_label=base_label)
    pipe = TdPipeline(registry=registry, cache=cache, device=device)

    cur = int(cur_idx)
    sp_split = source.grain_split(cur)
    orig_y_dev = orig_y.to(device) if orig_y is not None else None
    orig_uv_dev = orig_uv.to(device) if orig_uv is not None else None

    base_out = pipe.run(source, cur, preset=base_label, switches=sw_base, engine="td_core")

    def _summarize(label: str, slot_name: Optional[str], station_k: Optional[int], out: Any) -> Dict[str, Any]:
        diff_y = (out.out_y.float() - base_out.out_y.float()).abs()
        entry: Dict[str, Any] = {
            "label": label,
            "ablated_slot": slot_name,
            "station": station_k,
            "slot_time_ms": {str(k): round(float(v), 4) for k, v in dict(out.slot_time_ms).items()},
            "station_time_ms": {int(k): round(float(v), 4) for k, v in dict(out.station_time_ms).items()},
            "total_ms": round(sum(float(v) for v in out.station_time_ms.values()), 4),
            "mean_abs_diff_vs_base": round(float(diff_y.mean()), 6),
            "max_abs_diff_vs_base": round(float(diff_y.max()), 6),
            "frames_used": len(out.selected_donors),
            "frames_used_indices": list(out.selected_donors),
        }
        if orig_y_dev is not None and sp_split is not None and sp_split.clean_y is not None:
            cand_clean = out.clean_out_y if out.clean_out_y is not None else sp_split.clean_y
            pb = measure_real_vs_invented_per_band(cand_clean, sp_split.clean_y, orig_y_dev)
            gr = measure_grain_kept(out.out_y, cand_clean, sp_split.grain_y)
            entry["real_recovered_share"] = pb["total"]["real_recovered_share"]
            entry["invented_share_of_added"] = pb["total"]["invented_share_of_added"]
            entry["real_rec_H"] = pb["H"]["real_recovered_share"]
            entry["real_rec_M"] = pb["M"]["real_recovered_share"]
            entry["real_rec_L"] = pb["L"]["real_recovered_share"]
            entry["inv_H"] = pb["H"]["invented_share_of_added"]
            entry["inv_M"] = pb["M"]["invented_share_of_added"]
            entry["inv_L"] = pb["L"]["invented_share_of_added"]
            entry["grain_proj_pct"] = gr["grain_proj_pct"]
        if orig_uv_dev is not None and sp_split is not None:
            col = measure_colour_apart(out.out_uv, sp_split.film_uv.to(device), orig_uv_dev)
            entry["chroma_U_mae"] = col["U"]["mae"]
            entry["chroma_V_mae"] = col["V"]["mae"]
        return entry

    base_entry = _summarize(base_label, None, None, base_out)
    ablation_entries: List[Dict[str, Any]] = []
    for ab_label, slot_or_sw, station_k, ab_sw in ablation_specs:
        ab_out = pipe.run(source, cur, preset=ab_label, switches=ab_sw, engine="td_core")
        ablation_entries.append(_summarize(ab_label, slot_or_sw, station_k, ab_out))

    return {
        "base_label": base_label,
        "cur_idx": cur,
        "source_id": str(source.source_id),
        "ablation_count": len(ablation_entries),
        "base": base_entry,
        "ablations": ablation_entries,
        "rows": [base_entry] + ablation_entries,
    }


# ==============================================================================
# Entries #16, #17, #18, #19: First-Table Generator
# ==============================================================================
def build_first_table_configs() -> List[Tuple[str, str, Dict[str, Any]]]:
    """Return the 9 canonical first-table method columns (Entries #16-#19 + Entry #28 look-ahead sweep):
      - `mean_3`, `mean_12`, `engine_3`, unmodified `ENGINE` (8 back, 6 ahead, up to 14 donors)
      - Entry #28 look-ahead value sweep (`mean_8b_4a`, `mean_8b_3a`, `mean_8b_2a`, `mean_8b_1a`, `mean_8b_0a`).
    """
    return [
        ("mean_3", "CORE", {"weight_mode": "mean", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
        ("mean_12", "CORE", {"weight_mode": "mean", "neighbour_n": 12, "max_back": 8, "max_ahead": 4}),
        ("engine_3", "CORE", {"weight_mode": "engine", "neighbour_n": 3, "max_back": 8, "max_ahead": 4}),
        ("ENGINE", "ENGINE", {"max_back": 8, "max_ahead": 6, "neighbour_n": 14}),
        ("mean_8b_4a", "CORE", {"weight_mode": "mean", "neighbour_n": 12, "max_back": 8, "max_ahead": 4}),
        ("mean_8b_3a", "CORE", {"weight_mode": "mean", "neighbour_n": 11, "max_back": 8, "max_ahead": 3}),
        ("mean_8b_2a", "CORE", {"weight_mode": "mean", "neighbour_n": 10, "max_back": 8, "max_ahead": 2}),
        ("mean_8b_1a", "CORE", {"weight_mode": "mean", "neighbour_n": 9, "max_back": 8, "max_ahead": 1}),
        ("mean_8b_0a", "CORE", {"weight_mode": "mean", "neighbour_n": 8, "max_back": 8, "max_ahead": 0}),
    ]


def _normalize_first_table_item(item: Any, device: torch.device) -> Dict[str, Any]:
    """Accept either a descriptor dict or a raw `TdFrameSource` (e.g. `MaterialTdSource` / `RealClipTdSource`)."""
    if isinstance(item, dict):
        src = item["source"]
        cur_idx = int(item.get("cur_idx", (src.lo + src.hi) // 2))
        scene_id = str(item.get("scene_id", getattr(src, "source_id", "scene")))
        split = str(item.get("split", "build"))
        part = str(item.get("part", "2a"))
        orig_y = item.get("orig_y")
        orig_uv = item.get("orig_uv")
        edge_mask = item.get("edge_mask")
        occ_mask = item.get("occluded_mask")
        bundle = item.get("bundle")
        category = str(item.get("category", ""))
        is_banding = bool(item.get("is_banding", False))
        orig_frames_map = item.get("orig_frames_y")
        regions = item.get("regions")
        keyframe_indices = item.get("keyframe_indices")
    else:
        src = item
        cur_idx = int((src.lo + src.hi) // 2)
        scene_id = str(getattr(src, "source_id", "scene"))
        split = "build"
        part = "2a"
        orig_y = orig_uv = edge_mask = occ_mask = bundle = orig_frames_map = regions = keyframe_indices = None
        category = ""
        is_banding = False

    if bundle is None and hasattr(src, "bundle"):
        b = getattr(src, "bundle")
        if hasattr(b, "seq"):
            bundle = b
            scene_id = str(getattr(b.seq, "scene_id", scene_id))
            split = str(b.grain_provenance.get("split", split))
            if str(getattr(b.seq, "motion_kind", "")).startswith("banding_"):
                is_banding = True
                part = "2d_banding"
                category = category or str(b.seq.motion_kind)[len("banding_") :]
            if orig_y is None or orig_uv is None:
                orig_y, orig_uv = b.seq.orig_frames[cur_idx]
            if edge_mask is None:
                edge_mask = b.seq.edge_masks[cur_idx]
            if occ_mask is None:
                occ_mask = b.seq.occluded_masks[cur_idx]
            if regions is None:
                regions = b.seq.regions
            if orig_frames_map is None:
                orig_frames_map = {fi: b.seq.orig_frames[fi][0] for fi in range(b.seq.n_frames)}
        elif hasattr(b, "orig_frames"):
            scene_id = str(getattr(b, "clip_id", scene_id))
            split = str(getattr(b, "split", split))
            part = "2b"
            if orig_y is None or orig_uv is None:
                orig_y, orig_uv = b.orig_frames[cur_idx]
            if orig_frames_map is None:
                orig_frames_map = {fi: b.orig_frames[fi][0] for fi in b.frame_indices}

    if orig_y is None or orig_uv is None:
        sp = src.grain_split(cur_idx)
        assert sp is not None
        orig_y = sp.clean_y
        orig_uv = sp.clean_uv if sp.clean_uv is not None else sp.film_uv

    orig_y_d = orig_y.to(device)
    orig_uv_d = orig_uv.to(device)
    H4, W4 = orig_y_d.shape[-2:]
    if edge_mask is None:
        gx = torch.zeros_like(orig_y_d)
        gy = torch.zeros_like(orig_y_d)
        gx[:, 1:-1] = 0.5 * (orig_y_d[:, 2:] - orig_y_d[:, :-2])
        gy[1:-1, :] = 0.5 * (orig_y_d[2:, :] - orig_y_d[:-2, :])
        gmag = torch.hypot(gx, gy)
        edge_mask = gmag > torch.quantile(gmag.reshape(-1), 0.90)
    else:
        edge_mask = edge_mask.to(device)
    if occ_mask is None:
        occ_mask = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    else:
        occ_mask = occ_mask.to(device)
    if regions is None:
        regions = _default_six_regions(H4, W4)

    return {
        "source": src,
        "cur_idx": cur_idx,
        "scene_id": scene_id,
        "split": split,
        "part": part,
        "orig_y": orig_y_d,
        "orig_uv": orig_uv_d,
        "edge_mask": edge_mask,
        "occluded_mask": occ_mask,
        "bundle": bundle,
        "category": category,
        "is_banding": is_banding,
        "orig_frames_y": orig_frames_map,
        "regions": regions,
        "keyframe_indices": keyframe_indices,
    }


def run_first_table(
    sources_by_grain_column: Dict[str, Any],
    *,
    motion_sources: Sequence[str] = ("exact", "ours", "raw_nvidia"),
    forbid_standin_in_handover: bool = True,
    allow_standin_motion: bool = False,
    include_motion_curve: bool = True,
    keyframe_indices: Optional[Sequence[int]] = None,
    out_dir: str = os.path.join(_TD_DIR, "results"),
    run_tag: str = "td_first_table",
    device: torch.device = torch.device("cpu"),
    make_sheets: bool = False,
    use_cache: bool = True,
    cache_dir: Optional[str] = None,
) -> Dict[str, Any]:
    """Generate the Entries #16-#19 first table comparing `mean_3`, `mean_12`, `engine_3`, `ENGINE`,
    and `plain_sharpen_matched_strength` across motion sources and grain columns.

    HARD GUARDS:
      - Entry #16: Stand-in motion (`allow_standin_motion=True` or any row whose `motion_source_actual`
        contains `'standin'`) raises `ValueError` whenever `forbid_standin_in_handover=True`.
      - Entry #18:
          * MAIN column (`'vpv_multiframe'`): every frame MUST pass `assert_multiframe_grain_split(sp)`
            (fails loudly with `MissingSharedProductError` if missing, `known_paired_*`, or `single_frame`),
            and stamps every row & report header with `VPV_MULTIFRAME_SEPARATOR_NAME` and commit `985feb71c`.
          * SIDE column (`'grain_known'`): explicitly labeled `grain_column='grain known'` and validated
            with `assert_not_single_frame_grain_split(sp)` (single-frame NEVER allowed!).
    """
    if forbid_standin_in_handover and allow_standin_motion:
        raise ValueError(
            "Stand-in motion (--allow-standin-motion) is forbidden in handed-over tables (Owner Change #16)!"
        )

    registry = load_td_registry()
    eff_cache_dir = cache_dir or os.path.join(_TD_DIR, "cache")
    cache = StageCache(registry, cache_dir=eff_cache_dir, enable_disk=True) if use_cache else None
    pipe = TdPipeline(registry=registry, cache=cache, device=device)

    method_configs = build_first_table_configs()
    rows: List[Dict[str, Any]] = []
    method_rows: List[Dict[str, Any]] = []
    plain_sharpen_rows: List[Dict[str, Any]] = []
    banding_rows: List[Dict[str, Any]] = []
    motion_curves: List[Dict[str, Any]] = []
    sheet_paths: Dict[str, str] = {}
    keyframe_sheet_paths: Dict[str, str] = {}
    grain_cols_seen: List[str] = []
    curved_scenes: set = set()

    for gcol_key, raw_items in sources_by_grain_column.items():
        gcol = str(gcol_key).strip()
        if gcol not in ("vpv_multiframe", "grain_known"):
            raise ValueError(
                f"Unknown grain column {gcol!r} in sources_by_grain_column; expected 'vpv_multiframe' (MAIN) or 'grain_known' (SIDE)."
            )
        items_list = raw_items if isinstance(raw_items, (list, tuple)) else [raw_items]
        disp_gcol = "vpv_multiframe" if gcol == "vpv_multiframe" else "grain known"
        if disp_gcol not in grain_cols_seen:
            grain_cols_seen.append(disp_gcol)

        for raw_item in items_list:
            item = _normalize_first_table_item(raw_item, device=device)
            src = item["source"]
            cur_idx = int(item["cur_idx"])
            scene_id = item["scene_id"]
            orig_y = item["orig_y"]
            orig_uv = item["orig_uv"]
            source_bits = int(getattr(src, "source_bits", 10))
            peak_code = float((1 << source_bits) - 1)

            # HARD GUARD (Entry #18): validate EVERY frame's grain split strictly before running TD!
            for fi in range(int(src.lo), int(src.hi) + 1):
                sp_fi = src.grain_split(fi)
                if gcol == "vpv_multiframe":
                    assert_multiframe_grain_split(sp_fi, frame_idx=fi)
                else:
                    assert_not_single_frame_grain_split(sp_fi, frame_idx=fi)

            cur_split = src.grain_split(cur_idx)
            assert cur_split is not None
            sp_y, sp_uv = cur_split.film_y.to(device), cur_split.film_uv.to(device)
            sp_clean_y = cur_split.clean_y.to(device)
            sp_grain_y = cur_split.grain_y.to(device)

            if gcol == "vpv_multiframe":
                sep_name = VPV_MULTIFRAME_SEPARATOR_NAME
                sep_commit = VPV_MULTIFRAME_SEPARATOR_COMMIT
            else:
                sep_name = f"grain known (side column: {cur_split.separator_tag})"
                sep_commit = str(getattr(cur_split, "separator_commit", "") or "")

            off_res = pipe.run(src, cur_idx, preset="OFF") if make_sheets else None
            base_kfs_row = _infer_keyframe_indices(keyframe_indices, item=item, bundle=getattr(src, "bundle", None))
            if base_kfs_row:
                lo_r, hi_r = int(src.lo), int(src.hi)
                kf_win = set()
                for kf_i in base_kfs_row:
                    for fi_w in range(max(lo_r, int(kf_i) - 8), min(hi_r, int(kf_i) + 8) + 1):
                        kf_win.add(fi_w)
                row_frame_indices = sorted(kf_win) if kf_win else list(range(lo_r, min(hi_r + 1, lo_r + 10)))
            else:
                row_frame_indices = list(range(int(src.lo), min(int(src.hi) + 1, int(src.lo) + 10)))

            for ms_req in motion_sources:
                ms_s = str(ms_req)
                for method_lbl, preset_name, base_ov in method_configs:
                    ov = {**base_ov, "motion_source": ms_s}
                    eng, sw = registry.resolve_preset(preset_name, overrides=ov)
                    out = pipe.run(src, cur_idx, preset=preset_name, switches=sw, engine=eng)

                    ms_act = str(out.diagnostics.get("motion_source_actual", ms_s))
                    _assert_not_standin_in_handover(
                        ms_act,
                        forbid_standin_in_handover=forbid_standin_in_handover,
                        context=f"grain_col={disp_gcol}, scene={scene_id}, method={method_lbl}, motion={ms_s}",
                    )

                    cand_clean = out.clean_out_y if out.clean_out_y is not None else sp_clean_y
                    pb = measure_real_vs_invented_per_band(cand_clean, sp_clean_y, orig_y)
                    gr = measure_grain_kept(out.out_y, cand_clean, sp_grain_y)
                    harm = measure_edge_and_occlusion_harm(
                        cand_clean, sp_clean_y, orig_y, item["edge_mask"], item["occluded_mask"]
                    )
                    col = measure_colour_apart(out.out_uv, sp_uv, orig_uv)

                    cand_row_clean_y: List[torch.Tensor] = []
                    cand_row_full_y: List[torch.Tensor] = []
                    sharp_row_clean_y: List[torch.Tensor] = []
                    sharp_row_full_y: List[torch.Tensor] = []
                    orig_row_y: Optional[List[torch.Tensor]] = [] if item["orig_frames_y"] is not None else None
                    for fi in row_frame_indices:
                        r_fi = out if fi == cur_idx else pipe.run(src, fi, preset=preset_name, switches=sw, engine=eng)
                        sp_fi = src.grain_split(fi)
                        assert sp_fi is not None
                        sp_fi_film = sp_fi.film_y.to(device)
                        sp_fi_clean = sp_fi.clean_y.to(device)
                        sp_fi_grain = sp_fi.grain_y.to(device)
                        cand_clean_fi = r_fi.clean_out_y if r_fi.clean_out_y is not None else sp_fi_clean
                        cand_row_clean_y.append(cand_clean_fi)
                        cand_row_full_y.append(r_fi.out_y)
                        sh_fi, _ = plain_sharpen_matched_strength(sp_fi_film, r_fi.out_y, peak_code=peak_code)
                        sharp_row_full_y.append(sh_fi)
                        sharp_row_clean_y.append(sh_fi - sp_fi_grain)
                        if orig_row_y is not None:
                            of_map = item["orig_frames_y"]
                            of_t = of_map[fi] if isinstance(of_map, dict) else of_map[fi - int(src.lo)]
                            orig_row_y.append(of_t.to(device))
                    # Score per-band flicker strictly on clean planes (zero own-grain H-band contamination);
                    # record full grainy-frame flicker separately as `flicker_full_d1`.
                    fl_pb = measure_temporal_flicker_per_band(cand_row_clean_y, orig_row_y, source_bits=source_bits)
                    fl_full = measure_temporal_flicker(cand_row_full_y, orig_row_y, source_bits=source_bits)

                    # H1: Keyframe pulsing metrics wired directly into run_first_table
                    item_kfs = _infer_keyframe_indices(keyframe_indices, item=item, bundle=item.get("bundle"))
                    kf_fields_m, kp_res_m, local_kfs = _compute_kf_pulsing_fields(
                        cand_row_clean_y,
                        frame_indices_global=row_frame_indices,
                        keyframe_indices=item_kfs,
                        orig_frames_y=orig_row_y,
                    )

                    # Matched-strength plain sharpening right beside each method (with real multi-frame flicker!)
                    sharp_y, sharp_alpha = plain_sharpen_matched_strength(sp_y, out.out_y, peak_code=peak_code)
                    sharp_pb = measure_real_vs_invented_per_band(
                        sharp_y, sp_y, orig_y, own_grain_y=sp_grain_y, spoiled_clean_y=sp_clean_y
                    )
                    sharp_gr = measure_grain_kept(sharp_y, sp_clean_y, sp_grain_y)
                    sharp_harm = measure_edge_and_occlusion_harm(
                        sharp_y - sp_grain_y, sp_clean_y, orig_y, item["edge_mask"], item["occluded_mask"]
                    )
                    sharp_fl_pb = measure_temporal_flicker_per_band(sharp_row_clean_y, orig_row_y, source_bits=source_bits)
                    sharp_fl_full = measure_temporal_flicker(sharp_row_full_y, orig_row_y, source_bits=source_bits)
                    kf_fields_ps, _kp_res_ps, _ = _compute_kf_pulsing_fields(
                        sharp_row_clean_y,
                        frame_indices_global=row_frame_indices,
                        keyframe_indices=item_kfs,
                        orig_frames_y=orig_row_y,
                    )

                    chosen_donors = _extract_chosen_donors(out)
                    frames_used = len(out.selected_donors)
                    frames_used_indices = list(out.selected_donors)
                    slot_time_ms = {str(k): round(float(v), 4) for k, v in dict(out.slot_time_ms).items()}
                    total_ms = round(sum(float(v) for v in out.station_time_ms.values()), 2)

                    row_m: Dict[str, Any] = {
                        "label": method_lbl,
                        "part": item["part"],
                        "preset": preset_name,
                        "motion_source": ms_s,
                        "motion_source_actual": ms_act,
                        "weight_mode": sw.get("weight_mode", "-"),
                        "scene_id": scene_id,
                        "split": item["split"],
                        "grain_column": disp_gcol,
                        "separator_name": sep_name,
                        "separator_tag": cur_split.separator_tag,
                        "separator_commit": sep_commit,
                        "separator_mode": str(getattr(cur_split, "separator_mode", "") or ""),
                        "neighbours_used": int(getattr(cur_split, "neighbours_used", 0)),
                        "frames_used": frames_used,
                        "frames_used_indices": frames_used_indices,
                        "chosen_donors": chosen_donors,
                        "real_recovered_share": pb["total"]["real_recovered_share"],
                        "real_share_of_added": pb["total"]["real_share_of_added"],
                        "invented_share_of_added": pb["total"]["invented_share_of_added"],
                        "real_rec_H": pb["H"]["real_recovered_share"],
                        "real_rec_M": pb["M"]["real_recovered_share"],
                        "real_rec_L": pb["L"]["real_recovered_share"],
                        "inv_H": pb["H"]["invented_share_of_added"],
                        "inv_M": pb["M"]["invented_share_of_added"],
                        "inv_L": pb["L"]["invented_share_of_added"],
                        "grain_proj_pct": gr["grain_proj_pct"],
                        "flicker_d1": fl_pb["total"]["first_diff_mean"],
                        "flicker_H": fl_pb["H"]["first_diff_mean"],
                        "flicker_M": fl_pb["M"]["first_diff_mean"],
                        "flicker_L": fl_pb["L"]["first_diff_mean"],
                        "flicker_full_d1": fl_full["first_diff_mean"],
                        "edge_harm_delta": harm["moving_edge"]["harm_delta_mae"],
                        "occ_harm_delta": harm["covered_occluded"]["harm_delta_mae"],
                        "chroma_U_mae": col["U"]["mae"],
                        "chroma_V_mae": col["V"]["mae"],
                        "slot_time_ms": slot_time_ms,
                        "total_ms": total_ms,
                        "plain_sharpen_alpha": round(sharp_alpha, 6),
                        "plain_sharpen_real_recovered_share": sharp_pb["total"]["real_recovered_share"],
                        "plain_sharpen_invented_share_of_added": sharp_pb["total"]["invented_share_of_added"],
                        **kf_fields_m,
                    }
                    if kp_res_m is not None:
                        row_m["keyframe_pulsing"] = kp_res_m

                    if item["is_banding"]:
                        bm = measure_banding_metrics(cand_clean, sp_clean_y, orig_y, source_bits=source_bits)
                        row_m.update(bm)
                        banding_rows.append(
                            {
                                "scene_id": f"{scene_id} [{method_lbl}/{ms_s}]",
                                "category": item["category"],
                                "split": item["split"],
                                "source_bits": source_bits,
                                **bm,
                            }
                        )

                    row_ps: Dict[str, Any] = {
                        "label": f"{method_lbl}_plain_sharpen_matched",
                        "matched_to": method_lbl,
                        "part": item["part"],
                        "preset": "PLAIN_SHARPEN_MATCHED",
                        "motion_source": ms_s,
                        "motion_source_actual": ms_act,
                        "weight_mode": f"unsharp_alpha={sharp_alpha:.4f}",
                        "scene_id": scene_id,
                        "split": item["split"],
                        "grain_column": disp_gcol,
                        "separator_name": sep_name,
                        "separator_tag": cur_split.separator_tag,
                        "separator_commit": sep_commit,
                        "separator_mode": str(getattr(cur_split, "separator_mode", "") or ""),
                        "neighbours_used": int(getattr(cur_split, "neighbours_used", 0)),
                        "frames_used": 0,
                        "frames_used_indices": [],
                        "chosen_donors": [],
                        "real_recovered_share": sharp_pb["total"]["real_recovered_share"],
                        "real_share_of_added": sharp_pb["total"]["real_share_of_added"],
                        "invented_share_of_added": sharp_pb["total"]["invented_share_of_added"],
                        "real_rec_H": sharp_pb["H"]["real_recovered_share"],
                        "real_rec_M": sharp_pb["M"]["real_recovered_share"],
                        "real_rec_L": sharp_pb["L"]["real_recovered_share"],
                        "inv_H": sharp_pb["H"]["invented_share_of_added"],
                        "inv_M": sharp_pb["M"]["invented_share_of_added"],
                        "inv_L": sharp_pb["L"]["invented_share_of_added"],
                        "grain_proj_pct": sharp_gr["grain_proj_pct"],
                        "flicker_d1": sharp_fl_pb["total"]["first_diff_mean"],
                        "flicker_H": sharp_fl_pb["H"]["first_diff_mean"],
                        "flicker_M": sharp_fl_pb["M"]["first_diff_mean"],
                        "flicker_L": sharp_fl_pb["L"]["first_diff_mean"],
                        "flicker_full_d1": sharp_fl_full["first_diff_mean"],
                        "edge_harm_delta": sharp_harm["moving_edge"]["harm_delta_mae"],
                        "occ_harm_delta": sharp_harm["covered_occluded"]["harm_delta_mae"],
                        "chroma_U_mae": col["U"]["mae"],
                        "chroma_V_mae": col["V"]["mae"],
                        "slot_time_ms": {},
                        "total_ms": 0.0,
                        "sharp_alpha": round(sharp_alpha, 6),
                        **kf_fields_ps,
                    }

                    rows.append(row_m)
                    rows.append(row_ps)
                    method_rows.append(row_m)
                    plain_sharpen_rows.append(row_ps)

                    if make_sheets and off_res is not None:
                        sheets_dir = os.path.join(out_dir, "sheets")
                        sp_path = os.path.join(sheets_dir, f"{run_tag}_{gcol}_{method_lbl}_{ms_s}_{scene_id}_sheet.png")
                        cur_nb = int(getattr(cur_split, "neighbours_used", 0))
                        nb_suffix = f" nb={cur_nb}" if cur_nb > 0 else ""
                        hdr_tag = (
                            f"{VPV_MULTIFRAME_SEPARATOR_NAME} [{VPV_MULTIFRAME_SEPARATOR_COMMIT}{nb_suffix}]"
                            if gcol == "vpv_multiframe"
                            else f"grain known{nb_suffix}"
                        )
                        build_td_contact_sheet(
                            spoiled_yu=(sp_y, sp_uv),
                            off_yu=(off_res.out_y, off_res.out_uv),
                            core_yu=(out.out_y, out.out_uv),
                            plain_sharp_yu=(sharp_y, sp_uv),
                            orig_yu=(orig_y, orig_uv),
                            regions=item["regions"],
                            out_path=sp_path,
                            title=f"{method_lbl} [{ms_act}] | {hdr_tag} | {scene_id}",
                            sharp_alpha=sharp_alpha,
                            cand_label=method_lbl,
                        )
                        sheet_paths[f"{gcol}:{method_lbl}:{ms_s}:{scene_id}"] = sp_path
                        if item["is_banding"]:
                            bp_path = os.path.join(
                                sheets_dir, f"{run_tag}_{gcol}_{method_lbl}_{ms_s}_{scene_id}_banding_sheet.png"
                            )
                            build_banding_contact_sheet(
                                spoiled_yu=(sp_clean_y, sp_uv),
                                cand_yu=(cand_clean, out.out_uv),
                                orig_yu=(orig_y, orig_uv),
                                out_path=bp_path,
                                title=f"BANDING {method_lbl} [{ms_act}] | {hdr_tag} | {scene_id}",
                                source_bits=source_bits,
                            )
                            sheet_paths[f"{gcol}:{method_lbl}:{ms_s}:{scene_id}:banding"] = bp_path
                        pick_kf = _pick_kf_sheet_local_idx(local_kfs, len(cand_row_full_y))
                        if pick_kf is not None:
                            kf_path = os.path.join(
                                sheets_dir, f"{run_tag}_{gcol}_{method_lbl}_{ms_s}_{scene_id}_kf_row.png"
                            )
                            kf_crop = item["regions"].get("lettering") or next(iter(item["regions"].values()))
                            build_keyframe_row_sheet(
                                [(method_lbl, cand_row_full_y), ("plain_sharpen", sharp_row_full_y)],
                                keyframe_idx=pick_kf,
                                crop_box=kf_crop,
                                out_path=kf_path,
                                title=f"KF ROW {method_lbl} [{ms_act}] | {hdr_tag} | {scene_id}",
                                window=8,
                                source_bits=source_bits,
                            )
                            keyframe_sheet_paths[f"{gcol}:{method_lbl}:{ms_s}:{scene_id}:kf_row"] = kf_path
                            sheet_paths[f"{gcol}:{method_lbl}:{ms_s}:{scene_id}:kf_row"] = kf_path

            if include_motion_curve and item["bundle"] is not None and scene_id not in curved_scenes:
                motion_curves.append(
                    measure_motion_error_curve(
                        item["bundle"],
                        cur_idx,
                        preset="CORE",
                        device=device,
                        cache=cache,
                    )
                )
                curved_scenes.add(scene_id)

    prepared_debander_schema = build_prepared_debander_comparison_schema(banding_rows)
    prepared_pulse_schema = build_prepared_pulse_comparison_schema(method_rows)
    separator_provenance = {
        "main_column_separator": VPV_MULTIFRAME_SEPARATOR_NAME,
        "main_column_commit": VPV_MULTIFRAME_SEPARATOR_COMMIT,
        "grain_columns_present": grain_cols_seen,
        "single_frame_forbidden": True,
    }
    report_paths = write_td_report(
        rows,
        out_dir,
        run_tag,
        separator_provenance=separator_provenance,
        motion_error_curve=motion_curves if motion_curves else None,
        prepared_debander_schema=prepared_debander_schema,
        prepared_pulse_schema=prepared_pulse_schema,
    )
    return {
        "rows": rows,
        "method_rows": method_rows,
        "plain_sharpen_rows": plain_sharpen_rows,
        "motion_error_curves": motion_curves,
        "prepared_debander_schema": prepared_debander_schema,
        "prepared_pulse_schema": prepared_pulse_schema,
        "separator_provenance": separator_provenance,
        "report_paths": report_paths,
        "sheet_paths": sheet_paths,
        "keyframe_sheet_paths": keyframe_sheet_paths,
    }


def run_part_a_evaluation(
    configs: List[Tuple[str, str, Dict[str, Any]]],
    *,
    split: str = "build",
    height: int = 2160,
    width: int = 3840,
    n_frames: int = 10,
    soften_sigma_px: Optional[float] = None,
    codec: Optional[str] = None,
    bitrate_tier: str = "ordinary",
    grain_mode: str = "grain_after_spoil",
    allow_standin_motion: bool = False,
    forbid_standin_in_handover: bool = False,
    scene_ids: Optional[Sequence[str]] = None,
    keyframe_indices: Optional[Sequence[int]] = None,
    device: torch.device = torch.device("cpu"),
    out_dir: str = os.path.join(_TD_DIR, "results"),
    run_tag: str = "td_part_a",
    use_cache: bool = True,
    make_sheets: bool = True,
    cache_dir: Optional[str] = None,
) -> Dict[str, Any]:
    """Run one or more `(label, preset, overrides)` configs on Part 2a exact-motion material."""
    if forbid_standin_in_handover and allow_standin_motion:
        raise ValueError(
            "Stand-in motion (--allow-standin-motion) is forbidden in handed-over tables (Owner Change #16)!"
        )
    manifest = load_td_material_manifest()
    validate_build_fresh_disjoint(manifest)
    eff_soften_sigma = (
        float(manifest["spoiling_profiles"]["soften_sigma_px"])
        if soften_sigma_px is None
        else float(soften_sigma_px)
    )
    if not math.isfinite(eff_soften_sigma) or eff_soften_sigma < 0.0:
        raise ValueError(f"soften_sigma_px must be finite and >= 0.0, got {soften_sigma_px!r}")
    registry = load_td_registry()
    eff_cache_dir = cache_dir or os.path.join(_TD_DIR, "cache")
    cache = StageCache(registry, cache_dir=eff_cache_dir, enable_disk=True) if use_cache else None
    pipe = TdPipeline(registry=registry, cache=cache, device=device)

    items = manifest["part_2a_exact_motion"][split]
    if scene_ids is not None:
        wanted = set(scene_ids)
        items = [it for it in items if it["id"] in wanted]
    rows: List[Dict[str, Any]] = []
    sheet_paths: Dict[str, str] = {}
    row_sheet_paths: Dict[str, str] = {}
    keyframe_sheet_paths: Dict[str, str] = {}

    mid_idx = n_frames // 2

    for item in items:
        seq = generate_exact_motion_sequence(
            item["motion_kind"],
            height=height,
            width=width,
            n_frames=n_frames,
            seed=int(item["seed"]),
            params=item.get("params"),
            scene_id=item["id"],
        )
        bundle = spoil_exact_sequence(
            seq,
            split=split,
            soften_sigma_px=eff_soften_sigma,
            codec=codec,
            bitrate_tier=bitrate_tier if codec else None,
            gop=int(manifest["spoiling_profiles"]["gop_keyframes_test" if height < 1080 else "gop_keyframes_4k"]),
            grain_mode=grain_mode,
            grain_sigma_10bit=float(manifest["spoiling_profiles"]["grain_sigma_10bit"]),
        )
        src = MaterialTdSource(bundle, allow_standin_motion=allow_standin_motion, device=device)

        orig_y, orig_uv = seq.orig_frames[mid_idx]
        orig_y, orig_uv = orig_y.to(device), orig_uv.to(device)
        sp_split = src.grain_split(mid_idx)
        assert sp_split is not None
        sp_y, sp_uv = sp_split.film_y, sp_split.film_uv

        off_res = pipe.run(src, mid_idx, preset="OFF")

        for lbl, preset_name, overrides in configs:
            eng, sw = registry.resolve_preset(preset_name, overrides=overrides)
            out = pipe.run(src, mid_idx, preset=preset_name, switches=sw, engine=eng)
            sharp_y, sharp_alpha = plain_sharpen_matched_strength(sp_y, out.out_y)

            # MUST-FIX #5: Score real vs invented detail strictly on CLEAN planes (zero grain bias!).
            cand_clean = out.clean_out_y if out.clean_out_y is not None else sp_split.clean_y
            pb = measure_real_vs_invented_per_band(cand_clean, sp_split.clean_y, orig_y)
            det = pb["total"]
            gr = measure_grain_kept(out.out_y, cand_clean, sp_split.grain_y)
            harm = measure_edge_and_occlusion_harm(
                cand_clean,
                sp_split.clean_y,
                orig_y,
                seq.edge_masks[mid_idx].to(device),
                seq.occluded_masks[mid_idx].to(device),
            )
            col = measure_colour_apart(out.out_uv, sp_uv, orig_uv)

            cand_row_clean_y: List[torch.Tensor] = []
            cand_row_full_y: List[torch.Tensor] = []
            orig_row_y: List[torch.Tensor] = []
            shown_cand: List[ShownPictureSample] = []
            shown_sp: List[ShownPictureSample] = []
            shown_orig: List[ShownPictureSample] = []
            bg_flows = seq.exact_flows_half.get(FRAME_FETCH_THING_BG, {})
            off_x, off_y = 0.0, 0.0
            for fi in range(min(10, seq.n_frames)):
                if fi > 0 and (fi - 1) in bg_flows:
                    fwd_prev = bg_flows[fi - 1][0]
                    fh_p, fw_p = int(fwd_prev.shape[-2]), int(fwd_prev.shape[-1])
                    off_x += 2.0 * float(fwd_prev[0, fh_p // 2, fw_p // 2])
                    off_y += 2.0 * float(fwd_prev[1, fh_p // 2, fw_p // 2])
                r_fi = out if fi == mid_idx else pipe.run(src, fi, preset=preset_name, switches=sw, engine=eng)
                sp_fi = src.grain_split(fi)
                assert sp_fi is not None
                oy_fi, ouv_fi = seq.orig_frames[fi]
                sy_fi, suv_fi, _ = src.frame(fi)
                cand_row_clean_y.append(r_fi.clean_out_y if r_fi.clean_out_y is not None else sp_fi.clean_y.to(device))
                cand_row_full_y.append(r_fi.out_y)
                orig_row_y.append(oy_fi.to(device))
                shown_cand.append(
                    ShownPictureSample(
                        shown_idx=fi,
                        luma=r_fi.out_y,
                        chroma=r_fi.out_uv,
                        is_film_frame=True,
                        film_idx=fi,
                        thing_offset_xy=(off_x, off_y),
                    )
                )
                shown_sp.append(
                    ShownPictureSample(
                        shown_idx=fi,
                        luma=sy_fi,
                        chroma=suv_fi,
                        is_film_frame=True,
                        film_idx=fi,
                        thing_offset_xy=(off_x, off_y),
                    )
                )
                shown_orig.append(
                    ShownPictureSample(
                        shown_idx=fi,
                        luma=oy_fi.to(device),
                        chroma=ouv_fi.to(device),
                        is_film_frame=True,
                        film_idx=fi,
                        thing_offset_xy=(off_x, off_y),
                    )
                )
            row_frame_indices_a = list(range(min(10, seq.n_frames)))
            item_kfs_a = _infer_keyframe_indices(keyframe_indices, item=item, bundle=bundle)
            fl_pb = measure_temporal_flicker_per_band(cand_row_clean_y, orig_row_y)
            fl_full = measure_temporal_flicker(cand_row_full_y, orig_row_y)
            fl = fl_pb["total"]
            kf_fields_a, kp_res_a, local_kfs_a = _compute_kf_pulsing_fields(
                cand_row_clean_y,
                frame_indices_global=row_frame_indices_a,
                keyframe_indices=item_kfs_a,
                orig_frames_y=orig_row_y,
            )

            ms_req = sw.get("motion_source", "-") if not out.passthrough else "-"
            ms_act = out.diagnostics.get("motion_source_actual", ms_req) if not out.passthrough else "-"
            _assert_not_standin_in_handover(
                ms_act,
                forbid_standin_in_handover=forbid_standin_in_handover,
                context=f"part=2a, scene={item['id']}, label={lbl}",
            )
            total_ms = round(sum(out.station_time_ms.values()), 2)
            rows.append(
                {
                    "label": lbl,
                    "part": "2a",
                    "preset": preset_name,
                    "motion_source": ms_req,
                    "motion_source_actual": ms_act,
                    "weight_mode": sw.get("weight_mode", "-") if not out.passthrough else "-",
                    "scene_id": item["id"],
                    "split": split,
                    "grain_column": _grain_column_label_from_split(sp_split),
                    "separator_tag": sp_split.separator_tag,
                    "separator_commit": str(getattr(sp_split, "separator_commit", "") or ""),
                    "separator_mode": str(getattr(sp_split, "separator_mode", "") or ""),
                    "neighbours_used": int(getattr(sp_split, "neighbours_used", 0)),
                    "frames_used": len(out.selected_donors),
                    "frames_used_indices": list(out.selected_donors),
                    "chosen_donors": _extract_chosen_donors(out),
                    "real_recovered_share": det["real_recovered_share"],
                    "real_share_of_added": det["real_share_of_added"],
                    "invented_share_of_added": det["invented_share_of_added"],
                    "real_rec_H": pb["H"]["real_recovered_share"],
                    "real_rec_M": pb["M"]["real_recovered_share"],
                    "real_rec_L": pb["L"]["real_recovered_share"],
                    "inv_H": pb["H"]["invented_share_of_added"],
                    "inv_M": pb["M"]["invented_share_of_added"],
                    "inv_L": pb["L"]["invented_share_of_added"],
                    "grain_proj_pct": gr["grain_proj_pct"],
                    "flicker_d1": fl["first_diff_mean"],
                    "flicker_H": fl_pb["H"]["first_diff_mean"],
                    "flicker_M": fl_pb["M"]["first_diff_mean"],
                    "flicker_L": fl_pb["L"]["first_diff_mean"],
                    "flicker_full_d1": fl_full["first_diff_mean"],
                    "edge_harm_delta": harm["moving_edge"]["harm_delta_mae"],
                    "occ_harm_delta": harm["covered_occluded"]["harm_delta_mae"],
                    "chroma_U_mae": col["U"]["mae"],
                    "chroma_V_mae": col["V"]["mae"],
                    "slot_time_ms": {str(k): round(float(v), 4) for k, v in dict(out.slot_time_ms).items()},
                    "total_ms": total_ms,
                    **kf_fields_a,
                }
            )
            if kp_res_a is not None:
                rows[-1]["keyframe_pulsing"] = kp_res_a

            if make_sheets:
                sheets_dir = os.path.join(out_dir, "sheets")
                sp_path = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{item['id']}_sheet.png")
                cand_col_lbl = "CORE (T1..T4)" if preset_name == "CORE" else f"{preset_name} ({lbl})"
                sep_prov_str = f"sep={sp_split.separator_tag}" + (
                    f"@{sp_split.separator_commit}" if getattr(sp_split, "separator_commit", "") else ""
                )
                build_td_contact_sheet(
                    spoiled_yu=(sp_y, sp_uv),
                    off_yu=(off_res.out_y, off_res.out_uv),
                    core_yu=(out.out_y, out.out_uv),
                    plain_sharp_yu=(sharp_y, sp_uv),
                    orig_yu=(orig_y, orig_uv),
                    regions=seq.regions,
                    out_path=sp_path,
                    title=f"TD {lbl} [{ms_act}] | {sep_prov_str} | {item['id']} ({item['motion_kind']}) | real={det['real_recovered_share']:.3f} inv={det['invented_share_of_added']:.3f} grain={gr['grain_proj_pct']:.1f}%",
                    sharp_alpha=sharp_alpha,
                    cand_label=cand_col_lbl,
                )
                sheet_paths[f"{lbl}:{item['id']}"] = sp_path

                rp_path = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{item['id']}_row10.png")
                build_ten_frame_row_sheet(
                    [("spoiled", shown_sp), (lbl, shown_cand), ("original", shown_orig)],
                    crop_box=seq.regions["lettering"],
                    out_path=rp_path,
                    title=f"TD 10-frame row | {lbl} [{ms_act}] | {sep_prov_str} | {item['id']}",
                )
                row_sheet_paths[f"{lbl}:{item['id']}"] = rp_path

                pick_kf_a = _pick_kf_sheet_local_idx(local_kfs_a, len(cand_row_full_y))
                if pick_kf_a is not None:
                    kf_path_a = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{item['id']}_kf_row.png")
                    build_keyframe_row_sheet(
                        [(lbl, cand_row_full_y), ("original", orig_row_y)],
                        keyframe_idx=pick_kf_a,
                        crop_box=seq.regions["lettering"],
                        out_path=kf_path_a,
                        title=f"TD KF ROW | {lbl} [{ms_act}] | {sep_prov_str} | {item['id']}",
                        window=8,
                    )
                    keyframe_sheet_paths[f"{lbl}:{item['id']}:kf_row"] = kf_path_a
                    sheet_paths[f"{lbl}:{item['id']}:kf_row"] = kf_path_a

    report_paths = write_td_report(rows, out_dir, run_tag)
    return {
        "rows": rows,
        "report_paths": report_paths,
        "sheet_paths": sheet_paths,
        "row_sheet_paths": row_sheet_paths,
        "keyframe_sheet_paths": keyframe_sheet_paths,
    }


def run_part_b_evaluation(
    configs: List[Tuple[str, str, Dict[str, Any]]],
    *,
    split: str = "build",
    group: str = "races",
    clip_ids: Optional[Sequence[str]] = None,
    max_frames: int = 6,
    crop_override: Optional[Tuple[int, int, int, int]] = None,
    codec: Optional[str] = None,
    bitrate_tier: str = "ordinary",
    grain_mode: str = "grain_after_spoil",
    forbid_standin_in_handover: bool = False,
    keyframe_indices: Optional[Sequence[int]] = None,
    device: torch.device = torch.device("cpu"),
    out_dir: str = os.path.join(_TD_DIR, "results"),
    run_tag: str = "td_part_b",
    use_cache: bool = True,
    make_sheets: bool = True,
    cache_dir: Optional[str] = None,
) -> Dict[str, Any]:
    """Run TD evaluation on Part 2b real-motion local clips (races with real `.nvf` or ordinary film places),
    emitting unified tables and eye-first sheets matching Part 2a (MUST-FIX #7)."""
    manifest = load_td_material_manifest()
    validate_build_fresh_disjoint(manifest)
    registry = load_td_registry()
    eff_cache_dir = cache_dir or os.path.join(_TD_DIR, "cache")
    cache = StageCache(registry, cache_dir=eff_cache_dir, enable_disk=True) if use_cache else None
    pipe = TdPipeline(registry=registry, cache=cache, device=device)

    if group == "races":
        entries = list(manifest["part_2b_real_motion"]["races"][split])
    elif group == "ordinary_film_places":
        entries = list(manifest["part_2b_real_motion"]["ordinary_film_places"][split])
    else:
        raise ValueError(f"Unknown Part 2b group {group!r}; expected 'races' or 'ordinary_film_places'")

    if clip_ids is not None:
        wanted = set(clip_ids)
        entries = [e for e in entries if e["id"] in wanted]

    rows: List[Dict[str, Any]] = []
    sheet_paths: Dict[str, str] = {}
    row_sheet_paths: Dict[str, str] = {}
    keyframe_sheet_paths: Dict[str, str] = {}

    for entry in entries:
        eff_h = int(crop_override[3]) if crop_override is not None else int(entry.get("height", 1080))
        eff_gop = int(manifest["spoiling_profiles"]["gop_keyframes_test" if eff_h < 1080 else "gop_keyframes_4k"])
        bundle = build_part2b_spoiled_bundle(
            entry,
            split=split,
            max_frames=max_frames,
            crop=crop_override,
            soften_sigma_px=float(manifest["spoiling_profiles"]["soften_sigma_px"]),
            codec=codec,
            bitrate_tier=bitrate_tier if codec else None,
            gop=eff_gop,
            grain_mode=grain_mode,
            grain_sigma_10bit=float(manifest["spoiling_profiles"]["grain_sigma_10bit"]),
        )
        src = RealClipTdSource(bundle, device=device)
        mid_idx = bundle.frame_indices[len(bundle.frame_indices) // 2]

        orig_y, orig_uv = bundle.orig_frames[mid_idx]
        orig_y, orig_uv = orig_y.to(device), orig_uv.to(device)
        sp_split = src.grain_split(mid_idx)
        assert sp_split is not None
        sp_y, sp_uv = sp_split.film_y, sp_split.film_uv
        H4, W4 = sp_y.shape
        regions = _default_six_regions(H4, W4)

        off_res = pipe.run(src, mid_idx, preset="OFF")
        # Edge mask from Sobel magnitude on sharp original (> 90th percentile gradient) for real footage (L1)
        gx = torch.zeros_like(orig_y)
        gy = torch.zeros_like(orig_y)
        gx[:, 1:-1] = 0.5 * (orig_y[:, 2:] - orig_y[:, :-2])
        gy[1:-1, :] = 0.5 * (orig_y[2:, :] - orig_y[:-2, :])
        gmag = torch.hypot(gx, gy)
        edge_mask = gmag > torch.quantile(gmag.reshape(-1), 0.90)
        occ_mask = torch.zeros_like(edge_mask)

        for lbl, preset_name, overrides in configs:
            eng, sw = registry.resolve_preset(preset_name, overrides=overrides)
            out = pipe.run(src, mid_idx, preset=preset_name, switches=sw, engine=eng)
            sharp_y, sharp_alpha = plain_sharpen_matched_strength(sp_y, out.out_y)

            cand_clean = out.clean_out_y if out.clean_out_y is not None else sp_split.clean_y
            pb = measure_real_vs_invented_per_band(cand_clean, sp_split.clean_y, orig_y)
            det = pb["total"]
            gr = measure_grain_kept(out.out_y, cand_clean, sp_split.grain_y)
            harm = measure_edge_and_occlusion_harm(cand_clean, sp_split.clean_y, orig_y, edge_mask, occ_mask)
            col = measure_colour_apart(out.out_uv, sp_uv, orig_uv)

            cand_row_clean_y: List[torch.Tensor] = []
            cand_row_full_y: List[torch.Tensor] = []
            orig_row_y: List[torch.Tensor] = []
            shown_cand: List[ShownPictureSample] = []
            shown_sp: List[ShownPictureSample] = []
            shown_orig: List[ShownPictureSample] = []
            for slot_i, fi in enumerate(bundle.frame_indices[:10]):
                r_fi = out if fi == mid_idx else pipe.run(src, fi, preset=preset_name, switches=sw, engine=eng)
                sp_fi = src.grain_split(fi)
                assert sp_fi is not None
                oy_fi, ouv_fi = bundle.orig_frames[fi]
                sy_fi, suv_fi, _ = src.frame(fi)
                cand_row_clean_y.append(r_fi.clean_out_y if r_fi.clean_out_y is not None else sp_fi.clean_y.to(device))
                cand_row_full_y.append(r_fi.out_y)
                orig_row_y.append(oy_fi.to(device))
                shown_cand.append(
                    ShownPictureSample(shown_idx=slot_i, luma=r_fi.out_y, chroma=r_fi.out_uv, is_film_frame=True, film_idx=fi)
                )
                shown_sp.append(
                    ShownPictureSample(shown_idx=slot_i, luma=sy_fi, chroma=suv_fi, is_film_frame=True, film_idx=fi)
                )
                shown_orig.append(
                    ShownPictureSample(shown_idx=slot_i, luma=oy_fi.to(device), chroma=ouv_fi.to(device), is_film_frame=True, film_idx=fi)
                )
            row_fi_b = list(bundle.frame_indices[:10])
            item_kfs_b = _infer_keyframe_indices(keyframe_indices, item=entry, bundle=bundle)
            fl_pb = measure_temporal_flicker_per_band(cand_row_clean_y, orig_row_y)
            fl_full = measure_temporal_flicker(cand_row_full_y, orig_row_y)
            fl = fl_pb["total"]
            kf_fields_b, kp_res_b, local_kfs_b = _compute_kf_pulsing_fields(
                cand_row_clean_y,
                frame_indices_global=row_fi_b,
                keyframe_indices=item_kfs_b,
                orig_frames_y=orig_row_y,
            )

            ms_req = sw.get("motion_source", "-") if not out.passthrough else "-"
            ms_act = out.diagnostics.get("motion_source_actual", ms_req) if not out.passthrough else "-"
            _assert_not_standin_in_handover(
                ms_act,
                forbid_standin_in_handover=forbid_standin_in_handover,
                context=f"part=2b_{group}, clip={entry['id']}, label={lbl}",
            )
            total_ms = round(sum(out.station_time_ms.values()), 2)
            rows.append(
                {
                    "label": lbl,
                    "part": f"2b_{group}",
                    "preset": preset_name,
                    "motion_source": ms_req,
                    "motion_source_actual": ms_act,
                    "weight_mode": sw.get("weight_mode", "-") if not out.passthrough else "-",
                    "scene_id": entry["id"],
                    "split": split,
                    "grain_column": _grain_column_label_from_split(sp_split),
                    "separator_tag": sp_split.separator_tag,
                    "separator_commit": str(getattr(sp_split, "separator_commit", "") or ""),
                    "separator_mode": str(getattr(sp_split, "separator_mode", "") or ""),
                    "neighbours_used": int(getattr(sp_split, "neighbours_used", 0)),
                    "frames_used": len(out.selected_donors),
                    "frames_used_indices": list(out.selected_donors),
                    "chosen_donors": _extract_chosen_donors(out),
                    "real_recovered_share": det["real_recovered_share"],
                    "real_share_of_added": det["real_share_of_added"],
                    "invented_share_of_added": det["invented_share_of_added"],
                    "real_rec_H": pb["H"]["real_recovered_share"],
                    "real_rec_M": pb["M"]["real_recovered_share"],
                    "real_rec_L": pb["L"]["real_recovered_share"],
                    "inv_H": pb["H"]["invented_share_of_added"],
                    "inv_M": pb["M"]["invented_share_of_added"],
                    "inv_L": pb["L"]["invented_share_of_added"],
                    "grain_proj_pct": gr["grain_proj_pct"],
                    "flicker_d1": fl["first_diff_mean"],
                    "flicker_H": fl_pb["H"]["first_diff_mean"],
                    "flicker_M": fl_pb["M"]["first_diff_mean"],
                    "flicker_L": fl_pb["L"]["first_diff_mean"],
                    "flicker_full_d1": fl_full["first_diff_mean"],
                    "edge_harm_delta": harm["moving_edge"]["harm_delta_mae"],
                    "occ_harm_delta": harm["covered_occluded"]["harm_delta_mae"],
                    "chroma_U_mae": col["U"]["mae"],
                    "chroma_V_mae": col["V"]["mae"],
                    "slot_time_ms": {str(k): round(float(v), 4) for k, v in dict(out.slot_time_ms).items()},
                    "total_ms": total_ms,
                    **kf_fields_b,
                }
            )
            if kp_res_b is not None:
                rows[-1]["keyframe_pulsing"] = kp_res_b

            if make_sheets:
                sheets_dir = os.path.join(out_dir, "sheets")
                sp_path = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{entry['id']}_sheet.png")
                cand_col_lbl = "CORE (T1..T4)" if preset_name == "CORE" else f"{preset_name} ({lbl})"
                sep_prov_b = f"sep={sp_split.separator_tag}" + (
                    f"@{sp_split.separator_commit}" if getattr(sp_split, "separator_commit", "") else ""
                )
                build_td_contact_sheet(
                    spoiled_yu=(sp_y, sp_uv),
                    off_yu=(off_res.out_y, off_res.out_uv),
                    core_yu=(out.out_y, out.out_uv),
                    plain_sharp_yu=(sharp_y, sp_uv),
                    orig_yu=(orig_y, orig_uv),
                    regions=regions,
                    out_path=sp_path,
                    title=f"TD 2b {lbl} [{ms_act}] | {sep_prov_b} | {entry['id']} | real={det['real_recovered_share']:.3f} inv={det['invented_share_of_added']:.3f} grain={gr['grain_proj_pct']:.1f}%",
                    sharp_alpha=sharp_alpha,
                    hdr=bool(entry.get("hdr", False)),
                    cand_label=cand_col_lbl,
                )
                sheet_paths[f"{lbl}:{entry['id']}"] = sp_path

                rp_path = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{entry['id']}_row10.png")
                build_ten_frame_row_sheet(
                    [("spoiled", shown_sp), (lbl, shown_cand), ("original", shown_orig)],
                    crop_box=regions["moving_edge"],
                    out_path=rp_path,
                    title=f"TD 2b 10-frame row | {lbl} [{ms_act}] | {sep_prov_b} | {entry['id']}",
                    hdr=bool(entry.get("hdr", False)),
                )
                row_sheet_paths[f"{lbl}:{entry['id']}"] = rp_path

                pick_kf_b = _pick_kf_sheet_local_idx(local_kfs_b, len(cand_row_full_y))
                if pick_kf_b is not None:
                    kf_path_b = os.path.join(sheets_dir, f"{run_tag}_{lbl}_{entry['id']}_kf_row.png")
                    build_keyframe_row_sheet(
                        [(lbl, cand_row_full_y), ("original", orig_row_y)],
                        keyframe_idx=pick_kf_b,
                        crop_box=regions["moving_edge"],
                        out_path=kf_path_b,
                        title=f"TD 2b KF ROW | {lbl} [{ms_act}] | {sep_prov_b} | {entry['id']}",
                        window=8,
                        hdr=bool(entry.get("hdr", False)),
                    )
                    keyframe_sheet_paths[f"{lbl}:{entry['id']}:kf_row"] = kf_path_b
                    sheet_paths[f"{lbl}:{entry['id']}:kf_row"] = kf_path_b

    report_paths = write_td_report(rows, out_dir, run_tag)
    return {
        "rows": rows,
        "report_paths": report_paths,
        "sheet_paths": sheet_paths,
        "row_sheet_paths": row_sheet_paths,
        "keyframe_sheet_paths": keyframe_sheet_paths,
    }


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="TD skeleton runner inside dj-base (Stations T1..T5)")
    ap.add_argument("--part", default="a", choices=("a", "b", "both"), help="Material part to run (2a exact, 2b real, or both)")
    ap.add_argument("--group-2b", default="races", choices=("races", "ordinary_film_places"), help="Part 2b subgroup")
    ap.add_argument("--preset", default="CORE", choices=("OFF", "CORE", "ENGINE"), help="TD preset")
    ap.add_argument("--set", action="append", default=[], help="Switch override key=value (repeatable)")
    ap.add_argument("--compare-motions", action="store_true", help="Run CORE with exact, ours, and raw_nvidia in one table")
    ap.add_argument("--allow-standin-motion", action="store_true", help="Explicitly permit labeled stand-in flows on Part 2a when ours/raw_nvidia flows are not injected")
    ap.add_argument("--handover", action="store_true", help="Handover mode: strictly forbids --allow-standin-motion (Owner Change #16)")
    ap.add_argument("--first-table", action="store_true", help="Run Entries #16-#19 first-table evaluation (strictly forbids --allow-standin-motion)")
    ap.add_argument("--ablate-slots", action="store_true", help="Run Entry #20 single-slot leave-one-out ablation on resolved switches")
    ap.add_argument("--split", default="build", choices=("build", "fresh_held_out"), help="Material split")
    ap.add_argument("--height", type=int, default=2160, help="Part 2a frame height (default 2160 for 4K)")
    ap.add_argument("--width", type=int, default=3840, help="Part 2a frame width (default 3840 for 4K)")
    ap.add_argument("--frames", type=int, default=10, help="Number of frames per clip")
    ap.add_argument("--codec", default=None, choices=(None, "libx264", "libx265"), help="Optional ffmpeg codec spoil")
    ap.add_argument("--bitrate-tier", default="ordinary", choices=("ordinary", "poor"), help="Codec bitrate tier")
    ap.add_argument(
        "--grain-mode",
        default="grain_after_spoil",
        choices=("grain_after_spoil", "grain_before_spoil", "clean_only"),
        help="Grain placement relative to spoiling",
    )
    ap.add_argument("--device", default="auto", choices=("auto", "cpu", "cuda"), help="Execution device")
    ap.add_argument("--out-dir", default=os.path.join(_TD_DIR, "results"), help="Output directory")
    ap.add_argument("--tag", default="", help="Run tag for output filenames")
    ap.add_argument("--no-cache", action="store_true", help="Disable stage cache")
    ap.add_argument("--no-sheets", action="store_true", help="Skip PNG contact sheets")
    ap.add_argument("--max-scenes", type=int, default=0, help="Optional cap on number of scenes for --first-table (0 = all)")
    ap.add_argument(
        "--motion-sources",
        default="exact",
        help="Comma-separated motion sources for --first-table (default: exact)",
    )
    ap.add_argument(
        "--include-multiframe",
        action="store_true",
        help="Alias/no-op (vpv_multiframe MAIN column is now included by default in --first-table unless --no-multiframe)",
    )
    ap.add_argument(
        "--no-multiframe",
        action="store_true",
        help="Skip VP-V multi-frame grain separator MAIN column in --first-table (pure-Python dry-run without cl.exe)",
    )
    ap.add_argument(
        "--no-banding",
        action="store_true",
        help="Skip part_2d_banding scenes in --first-table",
    )
    ap.add_argument(
        "--mf-max-ahead",
        type=int,
        default=4,
        choices=(4, 3, 2, 1, 0),
        help="Look-ahead window for VP-V multi-frame grain separator in --first-table (default: 4)",
    )
    ap.add_argument(
        "--no-motion-curve",
        action="store_true",
        help="Skip motion-error tolerance curve sweep in --first-table",
    )
    ap.add_argument("--scan-soft", action="store_true", help="Scan local Part 2c soft film candidates and exit")
    args = ap.parse_args(argv)

    if args.scan_soft:
        res = scan_local_soft_candidates()
        for sp_name, entries in res.items():
            print(f"=== Part 2c Soft Films ({sp_name}) ===")
            for e in entries:
                st = f"OK ({e['size_bytes'] / (1024*1024):.1f} MiB)" if e["exists"] else "MISSING"
                print(f"  [{st}] {e['id']} [{e['source_film']}]: {e['path']} -- {e['reason']}")
        return 0

    if (args.handover or args.first_table) and args.allow_standin_motion:
        raise ValueError(
            "Stand-in motion (--allow-standin-motion) is forbidden whenever --handover or --first-table is set (Owner Change #16)!"
        )

    dev = (
        torch.device("cuda" if torch.cuda.is_available() else "cpu")
        if args.device == "auto"
        else torch.device(args.device)
    )
    torch.set_grad_enabled(False)

    overrides = parse_td_set_args(args.set)

    if args.ablate_slots:
        manifest = load_td_material_manifest()
        validate_build_fresh_disjoint(manifest)
        registry = load_td_registry()
        _, sw_base = registry.resolve_preset(args.preset, overrides=overrides)
        eff_cache = StageCache(registry, cache_dir=os.path.join(_TD_DIR, "cache"), enable_disk=True) if not args.no_cache else None
        item0 = manifest["part_2a_exact_motion"][args.split][0]
        seq0 = generate_exact_motion_sequence(
            item0["motion_kind"],
            height=args.height,
            width=args.width,
            n_frames=args.frames,
            seed=int(item0["seed"]),
            params=item0.get("params"),
            scene_id=item0["id"],
        )
        bundle0 = spoil_exact_sequence(
            seq0,
            split=args.split,
            soften_sigma_px=float(manifest["spoiling_profiles"]["soften_sigma_px"]),
            codec=args.codec,
            bitrate_tier=args.bitrate_tier if args.codec else None,
            gop=int(manifest["spoiling_profiles"]["gop_keyframes_test" if args.height < 1080 else "gop_keyframes_4k"]),
            grain_mode=args.grain_mode,
            grain_sigma_10bit=float(manifest["spoiling_profiles"]["grain_sigma_10bit"]),
        )
        src0 = MaterialTdSource(bundle0, allow_standin_motion=args.allow_standin_motion, device=dev)
        mid0 = args.frames // 2
        orig_y0, orig_uv0 = seq0.orig_frames[mid0]
        ab_res = run_single_slot_ablation(
            src0,
            mid0,
            sw_base,
            orig_y=orig_y0,
            orig_uv=orig_uv0,
            base_label=args.preset,
            device=dev,
            cache=eff_cache,
        )
        os.makedirs(args.out_dir, exist_ok=True)
        ab_tag = args.tag or f"{args.preset}_ablate_slots_{args.split}"
        ab_path = os.path.join(args.out_dir, f"{ab_tag}.json")
        with open(ab_path, "w", encoding="utf-8") as fh:
            json.dump(ab_res, fh, indent=2)
        print(f"[td] Single-slot ablation written: {ab_path}", flush=True)
        return 0

    if args.first_table:
        manifest = load_td_material_manifest()
        validate_build_fresh_disjoint(manifest)
        items = list(manifest["part_2a_exact_motion"][args.split])
        if int(args.max_scenes) > 0:
            items = items[: int(args.max_scenes)]
        ms_list = tuple(s.strip() for s in str(args.motion_sources).split(",") if s.strip()) or ("exact",)
        side_sources: List[MaterialTdSource] = []
        mf_sources: List[MaterialTdSource] = []
        use_multiframe = not bool(args.no_multiframe)
        for it in items:
            seq_i = generate_exact_motion_sequence(
                it["motion_kind"],
                height=args.height,
                width=args.width,
                n_frames=args.frames,
                seed=int(it["seed"]),
                params=it.get("params"),
                scene_id=it["id"],
            )
            b_i = spoil_exact_sequence(
                seq_i,
                split=args.split,
                soften_sigma_px=float(manifest["spoiling_profiles"]["soften_sigma_px"]),
                codec=args.codec,
                bitrate_tier=args.bitrate_tier if args.codec else None,
                gop=int(manifest["spoiling_profiles"]["gop_keyframes_test" if args.height < 1080 else "gop_keyframes_4k"]),
                grain_mode=args.grain_mode,
                grain_sigma_10bit=float(manifest["spoiling_profiles"]["grain_sigma_10bit"]),
            )
            side_sources.append(MaterialTdSource(b_i, allow_standin_motion=False, device=dev))
            if use_multiframe:
                import copy as _copy
                from td.grain_split_bridge import run_vpv_multiframe_grain_split

                frames_yu_i = [(sf.film_y, sf.film_uv) for sf in b_i.split_frames]
                mf_splits_i = run_vpv_multiframe_grain_split(
                    frames_yu_i,
                    seq_i.exact_flows_half[FRAME_FETCH_THING_BG],
                    source_bits=int(getattr(seq_i, "source_bits", 10)),
                    source_hz=24.0,
                    max_back=8,
                    max_ahead=int(args.mf_max_ahead),
                )
                b_mf_i = _copy.deepcopy(b_i)
                b_mf_i.split_frames = list(mf_splits_i)
                mf_sources.append(MaterialTdSource(b_mf_i, allow_standin_motion=False, device=dev))
        # M14: Include part_2d_banding scenes by default when not capped by --max-scenes or disabled by --no-banding
        if (not args.no_banding) and int(args.max_scenes) == 0:
            bd_entries = list(manifest.get("part_2d_banding", {}).get(args.split, []))
            for bit in bd_entries:
                seq_b = generate_banding_gradient_sequence(
                    bit["category"],
                    height=args.height,
                    width=args.width,
                    n_frames=args.frames,
                    seed=int(bit["seed"]),
                    source_bits=int(bit.get("source_bits", 10)),
                    scene_id=bit["id"],
                )
                b_bd = spoil_banding_sequence(
                    seq_b,
                    split=args.split,
                    codec=args.codec or "libx264",
                    gop=int(manifest["spoiling_profiles"]["gop_keyframes_test" if args.height < 1080 else "gop_keyframes_4k"]),
                    grain_mode="clean_only",
                )
                side_sources.append(MaterialTdSource(b_bd, allow_standin_motion=False, device=dev))
        src_cols: Dict[str, Any] = {}
        if mf_sources:
            src_cols["vpv_multiframe"] = mf_sources
        src_cols["grain_known"] = side_sources
        ft_tag = args.tag or f"td_first_table_{args.split}"
        ft_out = run_first_table(
            src_cols,
            motion_sources=ms_list,
            forbid_standin_in_handover=True,
            allow_standin_motion=False,
            include_motion_curve=not args.no_motion_curve,
            out_dir=args.out_dir,
            run_tag=ft_tag,
            device=dev,
            make_sheets=not args.no_sheets,
            use_cache=not args.no_cache,
            keyframe_indices=None,
        )
        print(f"[td] First-table report written: {ft_out['report_paths']['md']}", flush=True)
        return 0

    if args.compare_motions:
        configs = [
            ("CORE_exact", "CORE", {**overrides, "motion_source": "exact"}),
            ("CORE_ours", "CORE", {**overrides, "motion_source": "ours"}),
            ("CORE_raw_nvidia", "CORE", {**overrides, "motion_source": "raw_nvidia"}),
        ]
        tag = args.tag or f"CORE_motions_{args.split}"
    else:
        suffix = ("_" + "_".join(f"{k}_{v}" for k, v in sorted(overrides.items()))) if overrides else ""
        lbl = f"{args.preset}{suffix}"
        configs = [(lbl, args.preset, overrides)]
        tag = args.tag or f"{lbl}_{args.split}"

    if args.part in ("a", "both"):
        out_a = run_part_a_evaluation(
            configs=configs,
            split=args.split,
            height=args.height,
            width=args.width,
            n_frames=args.frames,
            codec=args.codec,
            bitrate_tier=args.bitrate_tier,
            grain_mode=args.grain_mode,
            allow_standin_motion=args.allow_standin_motion,
            forbid_standin_in_handover=args.handover,
            device=dev,
            out_dir=args.out_dir,
            run_tag=f"{tag}_2a" if args.part == "both" else tag,
            use_cache=not args.no_cache,
            make_sheets=not args.no_sheets,
        )
        print(f"[td] Part 2a report written: {out_a['report_paths']['md']}", flush=True)

    if args.part in ("b", "both"):
        out_b = run_part_b_evaluation(
            configs=configs,
            split=args.split,
            group=args.group_2b,
            max_frames=args.frames,
            codec=args.codec,
            bitrate_tier=args.bitrate_tier,
            grain_mode=args.grain_mode,
            forbid_standin_in_handover=args.handover,
            device=dev,
            out_dir=args.out_dir,
            run_tag=f"{tag}_2b" if args.part == "both" else tag,
            use_cache=not args.no_cache,
            make_sheets=not args.no_sheets,
        )
        print(f"[td] Part 2b report written: {out_b['report_paths']['md']}", flush=True)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
