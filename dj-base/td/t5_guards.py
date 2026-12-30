"""t5_guards.py: Station T5 — Empty guard hook list + Entry #20 Slots 4 (`motion_dial`), 5 (`protect`), 6 (`after`).

SKELETON & ENTRY #20 CONTRACT:
  - ZERO built-in heuristic rules, ZERO invented numbers, ZERO ported protection/debander rules live here.
  - Exposes:
      * Empty hook registry (`T5_GUARD_HOOKS = []`).
      * Slot 4 (`motion_dial`): `"none"` (filled), `"certainty"` / `"object_speed"` / `"engine_speed"` (all empty -> `EmptySlotError`); `"certainty+object_speed"` runs both and combines strictly by elementwise `min` (Change #21).
      * Slot 5 (`protect`): 5 independent boolean flags (`PROTECT_FLAGS`, all default `False`, all empty -> `EmptySlotError`).
        Multiple active limits across `motion_dial` + `protect_*` combine strictly by elementwise `min` (NEVER product!).
      * Slot 6 (`after`): `"none"` (filled), `"deband"` (empty -> `EmptySlotError`), running STRICTLY on the clean
        picture BEFORE the present frame's own pre-separated grain is re-attached (Owner Changes #12 & #20).
  - When all slots are OFF and no T5 guard hooks run, returns T4's output bit-for-bit (`0.0` ULP).
"""
from __future__ import annotations

import time
from collections.abc import Mapping
from typing import Any, Callable, Dict, List, Optional, Tuple
import torch

from td.contracts_td import (
    GrainSplitFrame,
    MissingSharedProductError,
    T1FramesOutput,
    T2AlignOutput,
    T3WeightsOutput,
    T4DetailOutput,
    T5GuardsOutput,
    TdFrameSource,
)
from td.inputs_td import (
    assert_multiframe_chroma_grain_split,
    assert_not_single_frame_grain_split,
    get_source_shared_input,
    validate_blur_width_cells,
    validate_slot_shared_inputs,
)
from td.slots_td import (
    AfterContext,
    AfterResult,
    BandLimitMap,
    ChromaGridSpec,
    ChromaResult,
    ChromaSlotContext,
    MotionDialContext,
    PROTECT_FLAGS,
    ProtectContext,
    PulseContext,
    PulseResult,
    SLOT_SPECS,
    combine_band_limits_min,
    expand_motion_dial_modes,
    normalize_motion_dial_value,
    resolve_slot_handler_or_raise,
)

T5GuardHook = Callable[
    [torch.Tensor, torch.Tensor, T4DetailOutput, T1FramesOutput, T2AlignOutput, T3WeightsOutput, Dict[str, Any]],
    Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]],
]

# Strictly EMPTY in the skeleton (no guards, no rules, no vetoes).
T5_GUARD_HOOKS: List[Tuple[str, T5GuardHook]] = []

# Derived fp32 round-trip tolerance for (clean + (film - clean)) across 10/12-bit codes (matching t4_detail.py).
_FP32_FILM_RECON_TOL: float = 1e-3


def register_t5_guard(name: str, hook: T5GuardHook) -> None:
    """Register a named T5 guard hook (for post-skeleton rule experiments)."""
    if not str(name).strip():
        raise ValueError("Guard hook name must be non-empty")
    for existing_name, _ in T5_GUARD_HOOKS:
        if existing_name == name:
            raise ValueError(f"Duplicate T5 guard hook: {name!r}")
    T5_GUARD_HOOKS.append((str(name), hook))


def clear_t5_guards() -> None:
    """Remove all registered T5 guard hooks (restoring empty skeleton state)."""
    T5_GUARD_HOOKS.clear()


def list_t5_guards() -> Tuple[str, ...]:
    """Return names of currently registered T5 guard hooks."""
    return tuple(name for name, _ in T5_GUARD_HOOKS)


def compute_active_band_limits(
    source: Optional[TdFrameSource],
    cur_idx: int,
    t1_out: T1FramesOutput,
    t2_out: T2AlignOutput,
    switches: Dict[str, Any],
    device: torch.device,
    *,
    t3_out: Optional[T3WeightsOutput] = None,
    t4_out: Optional[T4DetailOutput] = None,
    hw4: Optional[Tuple[int, int]] = None,
) -> Tuple[Optional[BandLimitMap], List[BandLimitMap], Dict[str, float], Dict[str, str]]:
    """Run active `motion_dial` and `protect_*` slot handlers and combine via elementwise `min`.

    Called BEFORE Station T3 inside `TdPipeline.run` so `cap`, `match_tighten`, and `h_mode`
    feed directly into T3's `DonorEvidence` / `DecideHBand` solve (B4 / P1-1), with `thing_sizes_px`
    scaled accurately to full-resolution pixels (4x half-res counts).
    """
    motion_dial_mode = normalize_motion_dial_value(switches.get("motion_dial", "none"))
    active_md_modes = expand_motion_dial_modes(motion_dial_mode)
    active_protect_flags = tuple(pf for pf in PROTECT_FLAGS if bool(switches.get(pf, False)))

    if not active_md_modes and not active_protect_flags:
        return None, [], {"motion_dial": 0.0, "protect": 0.0}, {}

    if hw4 is not None:
        H4, W4 = int(hw4[0]), int(hw4[1])
    elif t4_out is not None:
        H4, W4 = int(t4_out.clean_out_y.shape[-2]), int(t4_out.clean_out_y.shape[-1])
    elif source is not None:
        sp_cur = source.grain_split(int(cur_idx))
        if sp_cur is None or sp_cur.clean_y is None:
            raise MissingSharedProductError(
                f"Cannot evaluate band limits without pre-separated clean_y for frame {cur_idx}."
            )
        H4, W4 = int(sp_cur.clean_y.shape[-2]), int(sp_cur.clean_y.shape[-1])
    else:
        raise ValueError("compute_active_band_limits requires hw4, t4_out, or source to infer (H4, W4)")

    all_limits: List[BandLimitMap] = []
    optional_input_notes: Dict[str, str] = {}
    motion_dial_ms = 0.0
    protect_ms = 0.0

    # ---- Slot 4: `motion_dial` ----
    if active_md_modes:
        t_md0 = time.perf_counter()
        for sub_md in active_md_modes:
            fn_md = resolve_slot_handler_or_raise("motion_dial", sub_md)
            sh_md = (
                validate_slot_shared_inputs(source, int(cur_idx), {"motion_dial": sub_md}, slot_filter=("motion_dial",))
                if source is not None
                else {}
            )
            thing_nums = sh_md.get("thing_numbers")
            thing_sizes_px: Dict[int, int] = {}
            if torch.is_tensor(thing_nums) and thing_nums.ndim >= 2:
                # `thing_labels` is half-res (H, W) -> each half-res pixel covers 2x2 = 4 full-res pixels!
                th_h, th_w = int(thing_nums.shape[-2]), int(thing_nums.shape[-1])
                area_scale = max(1, int(round(float(H4 * W4) / float(max(1, th_h * th_w)))))
                u_vals, u_cnts = torch.unique(thing_nums, return_counts=True)
                for tid_v, cnt_v in zip(u_vals.tolist(), u_cnts.tolist()):
                    thing_sizes_px[int(tid_v)] = int(cnt_v) * area_scale
            cam_motion = None
            obj_speed_rel_cam = None
            if source is not None:
                shared_fn = getattr(source, "shared_input", None)
                if callable(shared_fn):
                    try:
                        cam_motion = shared_fn("camera_motion", int(cur_idx))
                    except (KeyError, MissingSharedProductError) as exc:
                        optional_input_notes["camera_motion"] = f"{type(exc).__name__}: {exc}"
                        cam_motion = None
                    try:
                        obj_speed_rel_cam = shared_fn("object_speed_rel_cam", int(cur_idx))
                    except (KeyError, MissingSharedProductError) as exc:
                        optional_input_notes["object_speed_rel_cam"] = f"{type(exc).__name__}: {exc}"
                        obj_speed_rel_cam = None
            md_ctx = MotionDialContext(
                cur_idx=int(cur_idx),
                mode=sub_md,
                t1_out=t1_out,
                t2_out=t2_out,
                t3_out=t3_out,
                t4_out=t4_out,
                switches=switches,
                shared_inputs=sh_md,
                thing_numbers=thing_nums if torch.is_tensor(thing_nums) else None,
                thing_sizes_px=thing_sizes_px,
                camera_motion=cam_motion,
                object_speed_rel_cam=obj_speed_rel_cam,
            )
            lim_md = fn_md(md_ctx)
            if not isinstance(lim_md, BandLimitMap):
                raise TypeError(
                    f"motion_dial slot handler ({sub_md!r}) must return BandLimitMap, got {type(lim_md).__name__}"
                )
            lim_md.validate(expected_hw=(H4, W4))
            if not lim_md.source_name:
                lim_md.source_name = f"motion_dial:{sub_md}"
            all_limits.append(lim_md)
        motion_dial_ms = (time.perf_counter() - t_md0) * 1000.0

    # ---- Slot 5: `protect` (5 independent boolean switches) ----
    if active_protect_flags:
        t_pr0 = time.perf_counter()
        for pf in active_protect_flags:
            fn_p = resolve_slot_handler_or_raise("protect", pf)
            sh_p = (
                validate_slot_shared_inputs(source, int(cur_idx), {pf: True}, slot_filter=("protect",))
                if source is not None
                else {}
            )
            if pf == "protect_focus" and "blur_width" in sh_p:
                validate_blur_width_cells(sh_p["blur_width"], expected_shape=((H4 + 15) // 16, (W4 + 15) // 16))
            p_ctx = ProtectContext(
                cur_idx=int(cur_idx),
                flag_name=pf,
                t1_out=t1_out,
                t2_out=t2_out,
                t3_out=t3_out,
                t4_out=t4_out,
                switches=switches,
                shared_inputs=sh_p,
            )
            lim_p = fn_p(p_ctx)
            if not isinstance(lim_p, BandLimitMap):
                raise TypeError(
                    f"protect slot handler ({pf!r}) must return BandLimitMap, got {type(lim_p).__name__}"
                )
            lim_p.validate(expected_hw=(H4, W4))
            if not lim_p.source_name:
                lim_p.source_name = pf
            all_limits.append(lim_p)
        protect_ms = (time.perf_counter() - t_pr0) * 1000.0

    combined = combine_band_limits_min(all_limits) if all_limits else None
    return combined, all_limits, {"motion_dial": motion_dial_ms, "protect": protect_ms}, optional_input_notes


def _summarize_combined_limit(combined: BandLimitMap) -> Dict[str, Any]:
    summary = dict(combined.diagnostics)
    summary["h_mode"] = combined.h_mode
    summary["source_name"] = combined.source_name
    summary["source_names"] = list(combined.source_names)
    summary["missing_inputs"] = list(combined.missing_inputs)
    if "mean_match_tighten" not in summary:
        summary["mean_match_tighten"] = (
            float(combined.match_tighten.mean()) if combined.match_tighten is not None else 1.0
        )
    if "min_match_tighten" not in summary:
        summary["min_match_tighten"] = (
            float(combined.match_tighten.min()) if combined.match_tighten is not None else 1.0
        )
    return summary


def run_station_t5_guards(
    t4_out: T4DetailOutput,
    t1_out: T1FramesOutput,
    t2_out: T2AlignOutput,
    t3_out: T3WeightsOutput,
    switches: Dict[str, Any],
    *,
    source: Optional[TdFrameSource] = None,
    precomputed_band_limits: Optional[Tuple[Optional[BandLimitMap], List[BandLimitMap], Dict[str, float], Dict[str, str]]] = None,
) -> T5GuardsOutput:
    """Station T5: execute Slots `motion_dial`, `protect`, `chroma`, `pulse`, `after` (pre-grain) + guard hooks."""
    guards_enabled = bool(switches.get("guards_enabled", False))
    motion_dial_mode = normalize_motion_dial_value(switches.get("motion_dial", "none"))
    active_md_modes = expand_motion_dial_modes(motion_dial_mode)
    active_protect_flags = tuple(pf for pf in PROTECT_FLAGS if bool(switches.get(pf, False)))
    chroma_mode = str(switches.get("chroma", "none"))
    pulse_mode = str(switches.get("pulse", "none"))
    after_mode = str(switches.get("after", "none"))

    valid_ch = ("none",) + SLOT_SPECS["chroma"].empty_values
    if chroma_mode not in valid_ch:
        raise ValueError(f"Unknown chroma mode {chroma_mode!r}; expected one of {valid_ch}")
    valid_pl = ("none",) + SLOT_SPECS["pulse"].empty_values
    if pulse_mode not in valid_pl:
        raise ValueError(f"Unknown pulse mode {pulse_mode!r}; expected one of {valid_pl}")
    valid_af = ("none",) + SLOT_SPECS["after"].empty_values
    if after_mode not in valid_af:
        raise ValueError(f"Unknown after mode {after_mode!r}; expected one of {valid_af}")

    # Fast 0.0 ULP path: all slots OFF and no active guard hooks.
    if (
        len(active_md_modes) == 0
        and len(active_protect_flags) == 0
        and chroma_mode == "none"
        and pulse_mode == "none"
        and after_mode == "none"
        and precomputed_band_limits is None
        and (not guards_enabled or len(T5_GUARD_HOOKS) == 0)
    ):
        return T5GuardsOutput(
            cur_idx=t4_out.cur_idx,
            out_y=t4_out.out_y,
            out_uv=t4_out.out_uv,
            hooks_run=(),
            modified=False,
            diagnostics={
                "guards_enabled": guards_enabled,
                "registered_hooks": list_t5_guards(),
                "motion_dial": motion_dial_mode,
                "active_motion_dial_modes": [],
                "active_protect_flags": [],
                "chroma": chroma_mode,
                "pulse": pulse_mode,
                "after": after_mode,
            },
            clean_out_y=t4_out.clean_out_y,
            clean_out_uv=t4_out.clean_out_uv,
            chroma_applied="none",
            pulse_applied="none",
            after_applied="none",
            combined_limit_summary={},
            slot_time_ms={"motion_dial": 0.0, "protect": 0.0, "chroma": 0.0, "pulse": 0.0, "after": 0.0},
        )

    cur_idx = int(t4_out.cur_idx)
    dev = t4_out.clean_out_y.device
    H4, W4 = int(t4_out.clean_out_y.shape[-2]), int(t4_out.clean_out_y.shape[-1])
    source_bits = int(getattr(source, "source_bits", 10)) if source is not None else 10
    peak_code = float((1 << source_bits) - 1)

    combined_limit_summary: Dict[str, Any] = {}
    optional_input_notes: Dict[str, str] = {}
    motion_dial_ms = 0.0
    protect_ms = 0.0
    chroma_ms = 0.0
    pulse_ms = 0.0
    after_ms = 0.0

    # ---- Slots 4 & 5: `motion_dial` + `protect_*` ----
    # When `precomputed_band_limits` was passed from `TdPipeline.run`, T3 ALREADY applied `cap`,
    # `match_tighten`, and `h_mode` inside the weight solve — do NOT run handlers twice and do NOT
    # post-multiply `t4_out.detail_delta_bands_y` a second time!
    applied_limits_in_t5 = False
    direct_t5_band_limit_fallback = False
    direct_t5_fallback_reason = ""
    combined_local: Optional[BandLimitMap] = None
    if precomputed_band_limits is not None:
        combined_pre, _lim_list_pre, lim_times_pre, opt_notes_pre = precomputed_band_limits
        motion_dial_ms = float(lim_times_pre.get("motion_dial", 0.0))
        protect_ms = float(lim_times_pre.get("protect", 0.0))
        optional_input_notes.update(opt_notes_pre)
        if combined_pre is not None:
            combined_limit_summary = _summarize_combined_limit(combined_pre)
    elif active_md_modes or active_protect_flags:
        combined_local, _lim_list_loc, lim_times_loc, opt_notes_loc = compute_active_band_limits(
            source=source,
            cur_idx=cur_idx,
            t1_out=t1_out,
            t2_out=t2_out,
            switches=switches,
            device=dev,
            t3_out=t3_out,
            t4_out=t4_out,
            hw4=(H4, W4),
        )
        motion_dial_ms = float(lim_times_loc.get("motion_dial", 0.0))
        protect_ms = float(lim_times_loc.get("protect", 0.0))
        optional_input_notes.update(opt_notes_loc)
        if combined_local is not None:
            combined_limit_summary = _summarize_combined_limit(combined_local)
            applied_limits_in_t5 = True
            has_nontrivial_tighten = (
                combined_local.match_tighten is not None
                and float(combined_local.match_tighten.min()) < 1.0 - 1e-6
            )
            if has_nontrivial_tighten or combined_local.h_mode != "blend":
                direct_t5_band_limit_fallback = True
                direct_t5_fallback_reason = (
                    "run_station_t5_guards called directly without precomputed_band_limits "
                    f"(match_tighten_min={float(combined_local.match_tighten.min()) if combined_local.match_tighten is not None else 1.0:.4f}, "
                    f"h_mode={combined_local.h_mode!r}); match_tighten/h_mode require T3 weight solve."
                )

    clean_y = t4_out.clean_out_y.to(device=dev, dtype=torch.float32)
    clean_uv = t4_out.clean_out_uv.to(device=dev, dtype=torch.float32)
    cur_clean_y = clean_y - t4_out.detail_delta_y.to(device=dev, dtype=torch.float32)
    cur_clean_uv = clean_uv - t4_out.detail_delta_uv.to(device=dev, dtype=torch.float32)

    # Load shared pre-separated split lazily once clean-picture slots execute (preserving error ordering).
    cur_split = None
    if applied_limits_in_t5 and combined_local is not None:
        if source is not None:
            cur_split = source.grain_split(cur_idx)
            assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)
            if cur_split is not None and cur_split.clean_y is not None:
                sp_cy = cur_split.clean_y.to(device=dev, dtype=torch.float32)
                if sp_cy.shape == cur_clean_y.shape and float(torch.max(torch.abs(sp_cy - cur_clean_y))) <= _FP32_FILM_RECON_TOL:
                    cur_clean_y = sp_cy
                sp_cuv = (
                    cur_split.clean_uv.to(device=dev, dtype=torch.float32)
                    if cur_split.clean_uv is not None
                    else cur_split.film_uv.to(device=dev, dtype=torch.float32)
                )
                if sp_cuv.shape == cur_clean_uv.shape and float(torch.max(torch.abs(sp_cuv - cur_clean_uv))) <= _FP32_FILM_RECON_TOL:
                    cur_clean_uv = sp_cuv

        cap = combined_local.cap.to(device=dev, dtype=torch.float32)
        if t4_out.detail_delta_bands_y is not None:
            delta_bands_y = t4_out.detail_delta_bands_y.to(device=dev, dtype=torch.float32)
        elif t3_out.weights_band.numel() > 0:
            w_b = t3_out.weights_band.to(device=dev, dtype=torch.float32)
            d_b = t3_out.diff_bands.to(device=dev, dtype=torch.float32)
            delta_bands_y = torch.where(w_b != 0.0, w_b * (-d_b), torch.zeros_like(w_b)).sum(dim=1)
            nf_db = int((~torch.isfinite(delta_bands_y)).sum().item())
            if nf_db > 0:
                raise ValueError(f"Station T5 delta_bands_y contains {nf_db} non-finite elements at frame {cur_idx}.")
        else:
            delta_bands_y = torch.zeros((3, H4, W4), dtype=torch.float32, device=dev)

        eff_cap = cap
        if combined_local.h_mode == "none":
            eff_cap = cap.clone()
            eff_cap[2].zero_()
        scaled_delta_y = (eff_cap * delta_bands_y).sum(dim=0)
        nf_sdy = int((~torch.isfinite(scaled_delta_y)).sum().item())
        if nf_sdy > 0:
            raise ValueError(f"Station T5 scaled_delta_y contains {nf_sdy} non-finite elements at frame {cur_idx}.")
        clean_y = cur_clean_y + scaled_delta_y

        H_uv, W_uv = int(cur_clean_uv.shape[-2]), int(cur_clean_uv.shape[-1])
        cap_uv = eff_cap[0, ::2, ::2][:H_uv, :W_uv]
        scaled_delta_uv = cap_uv[None] * t4_out.detail_delta_uv.to(device=dev, dtype=torch.float32)
        nf_sduv = int((~torch.isfinite(scaled_delta_uv)).sum().item())
        if nf_sduv > 0:
            raise ValueError(f"Station T5 scaled_delta_uv contains {nf_sduv} non-finite elements at frame {cur_idx}.")
        clean_uv = cur_clean_uv + scaled_delta_uv

    # ---- Clean-Picture Post Slots: `pulse` (Entry #38) and `after` (Entry #20) — strictly BEFORE grain! ----
    pulse_applied = "none"
    pulse_diag: Dict[str, Any] = {}
    after_applied = "none"
    after_diag: Dict[str, Any] = {}

    def _exec_pulse(cy_in: torch.Tensor, cuv_in: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        nonlocal pulse_applied, pulse_diag, pulse_ms
        t_p0 = time.perf_counter()
        fn_pl = resolve_slot_handler_or_raise("pulse", pulse_mode)
        sh_pl = (
            validate_slot_shared_inputs(source, cur_idx, {"pulse": pulse_mode}, slot_filter=("pulse",))
            if source is not None
            else {}
        )
        pctx = PulseContext(
            cur_idx=cur_idx,
            mode=pulse_mode,
            clean_y=cy_in,
            clean_uv=cuv_in,
            source_bits=source_bits,
            t4_out=t4_out,
            switches=switches,
            shared_inputs=sh_pl,
        )
        pl_res = fn_pl(pctx)
        if not isinstance(pl_res, PulseResult):
            raise TypeError(
                f"pulse slot handler ({pulse_mode!r}) must return PulseResult, got {type(pl_res).__name__}"
            )
        if tuple(pl_res.clean_y.shape) != tuple(cy_in.shape):
            raise ValueError(
                f"pulse slot ({pulse_mode!r}) returned clean_y shape {tuple(pl_res.clean_y.shape)} != {tuple(cy_in.shape)}"
            )
        cy_out = pl_res.clean_y.to(device=dev, dtype=torch.float32)
        if not bool(torch.isfinite(cy_out).all()):
            raise ValueError(
                f"pulse slot ({pulse_mode!r}) returned non-finite values in clean_y (L6)."
            )
        cuv_out = cuv_in
        if getattr(pl_res, "clean_uv", None) is not None:
            if tuple(pl_res.clean_uv.shape) != tuple(cuv_in.shape):
                raise ValueError(
                    f"pulse slot ({pulse_mode!r}) returned clean_uv shape {tuple(pl_res.clean_uv.shape)} != {tuple(cuv_in.shape)}"
                )
            cuv_out = pl_res.clean_uv.to(device=dev, dtype=torch.float32)
            if not bool(torch.isfinite(cuv_out).all()):
                raise ValueError(
                    f"pulse slot ({pulse_mode!r}) returned non-finite values in clean_uv (L6)."
                )
        pulse_applied = pulse_mode
        pulse_diag = dict(getattr(pl_res, "diagnostics", {}) or {})
        pulse_ms = (time.perf_counter() - t_p0) * 1000.0
        return cy_out, cuv_out

    def _exec_after(cy_in: torch.Tensor, cuv_in: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        nonlocal after_applied, after_diag, after_ms
        t_af0 = time.perf_counter()
        fn_af = resolve_slot_handler_or_raise("after", after_mode)
        sh_af = (
            validate_slot_shared_inputs(source, cur_idx, {"after": after_mode}, slot_filter=("after",))
            if source is not None
            else {}
        )
        actx = AfterContext(
            cur_idx=cur_idx,
            mode=after_mode,
            clean_y=cy_in,
            clean_uv=cuv_in,
            source_bits=source_bits,
            t4_out=t4_out,
            switches=switches,
            shared_inputs=sh_af,
        )
        af_res = fn_af(actx)
        if not isinstance(af_res, AfterResult):
            raise TypeError(
                f"after slot handler ({after_mode!r}) must return AfterResult, got {type(af_res).__name__}"
            )
        if tuple(af_res.clean_y.shape) != tuple(cy_in.shape):
            raise ValueError(
                f"after slot ({after_mode!r}) returned clean_y shape {tuple(af_res.clean_y.shape)} != {tuple(cy_in.shape)}"
            )
        if tuple(af_res.clean_uv.shape) != tuple(cuv_in.shape):
            raise ValueError(
                f"after slot ({after_mode!r}) returned clean_uv shape {tuple(af_res.clean_uv.shape)} != {tuple(cuv_in.shape)}"
            )
        cy_out = af_res.clean_y.to(device=dev, dtype=torch.float32)
        cuv_out = af_res.clean_uv.to(device=dev, dtype=torch.float32)
        if not bool(torch.isfinite(cy_out).all()):
            raise ValueError(f"after slot ({after_mode!r}) produced non-finite clean_y values.")
        if not bool(torch.isfinite(cuv_out).all()):
            raise ValueError(f"after slot ({after_mode!r}) produced non-finite clean_uv values.")
        after_applied = after_mode
        after_diag = dict(af_res.diagnostics)
        after_ms = (time.perf_counter() - t_af0) * 1000.0
        return cy_out, cuv_out

    # Entry #38 dual orderings strictly on clean picture BEFORE own grain goes back:
    #   - `pulse == "product"`             : T4 clean -> pulse -> after -> grain
    #   - `pulse == "product_after_deband"`: T4 clean -> after -> pulse -> grain
    if pulse_mode == "product":
        clean_y, clean_uv = _exec_pulse(clean_y, clean_uv)
        if after_mode != "none":
            clean_y, clean_uv = _exec_after(clean_y, clean_uv)
    else:
        if after_mode != "none":
            clean_y, clean_uv = _exec_after(clean_y, clean_uv)
        if pulse_mode == "product_after_deband":
            clean_y, clean_uv = _exec_pulse(clean_y, clean_uv)

    # ---- Re-attach present frame's own pre-separated grain AFTER clean-picture slots ----
    any_clean_slot_ran = applied_limits_in_t5 or (after_applied != "none") or (pulse_applied != "none")
    if any_clean_slot_ran:
        if source is not None:
            if cur_split is None:
                cur_split = source.grain_split(cur_idx)
                assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)
            if cur_split is None or cur_split.grain_y is None:
                raise MissingSharedProductError(
                    f"Station T5 missing required pre-separated `grain_y` for frame {cur_idx} "
                    "(Owner Changes #12 & #20: present frame's own grain goes back after clean-picture slots)."
                )
            if cur_split.clean_y is not None:
                sp_cy = cur_split.clean_y.to(device=dev, dtype=torch.float32)
                if sp_cy.shape == cur_clean_y.shape and float(torch.max(torch.abs(sp_cy - cur_clean_y))) <= _FP32_FILM_RECON_TOL:
                    cur_clean_y = sp_cy
            if cur_split.clean_uv is not None or cur_split.film_uv is not None:
                sp_cuv = (
                    cur_split.clean_uv.to(device=dev, dtype=torch.float32)
                    if cur_split.clean_uv is not None
                    else cur_split.film_uv.to(device=dev, dtype=torch.float32)
                )
                if sp_cuv.shape == cur_clean_uv.shape and float(torch.max(torch.abs(sp_cuv - cur_clean_uv))) <= _FP32_FILM_RECON_TOL:
                    cur_clean_uv = sp_cuv
            cur_grain_y = cur_split.grain_y.to(device=dev, dtype=torch.float32)
            cur_grain_uv = (
                cur_split.grain_uv.to(device=dev, dtype=torch.float32)
                if cur_split.grain_uv is not None
                else None
            )
            film_y_t = cur_split.film_y.to(device=dev, dtype=torch.float32) if cur_split.film_y is not None else None
            film_uv_t = cur_split.film_uv.to(device=dev, dtype=torch.float32) if cur_split.film_uv is not None else None
        else:
            cur_grain_y = t4_out.out_y.to(device=dev, dtype=torch.float32) - t4_out.clean_out_y.to(
                device=dev, dtype=torch.float32
            )
            cur_grain_uv = t4_out.out_uv.to(device=dev, dtype=torch.float32) - t4_out.clean_out_uv.to(
                device=dev, dtype=torch.float32
            )
            film_y_t = None
            film_uv_t = None

        # M8: continuous clamping across delta==0 -> delta!=0 near [0, peak_code]
        raw_out_y = clean_y + cur_grain_y
        clamped_out_y = raw_out_y.clamp(0.0, peak_code)
        changed_y = clean_y != cur_clean_y
        if film_y_t is not None and film_y_t.shape == raw_out_y.shape:
            use_film_y = (~changed_y) & (torch.abs(film_y_t - clamped_out_y) <= _FP32_FILM_RECON_TOL)
            cur_y = torch.where(use_film_y, film_y_t, clamped_out_y)
        else:
            cur_y = clamped_out_y

        changed_uv = clean_uv != cur_clean_uv
        if (not bool(switches.get("chroma_detail", False))) and (not bool(changed_uv.any())) and film_uv_t is not None:
            cur_uv = film_uv_t
        else:
            raw_out_uv = (clean_uv + cur_grain_uv) if cur_grain_uv is not None else clean_uv
            clamped_out_uv = raw_out_uv.clamp(0.0, peak_code)
            if film_uv_t is not None and film_uv_t.shape == raw_out_uv.shape:
                use_film_uv = (~changed_uv) & (torch.abs(film_uv_t - clamped_out_uv) <= _FP32_FILM_RECON_TOL)
                cur_uv = torch.where(use_film_uv, film_uv_t, clamped_out_uv)
            else:
                cur_uv = clamped_out_uv
    else:
        cur_y = t4_out.out_y
        cur_uv = t4_out.out_uv

    # ---- Entry #37 Slot: `chroma` (Prepared, Default OFF, Fail-Closed Without Multi-Frame Chroma Split) ----
    chroma_applied = "none"
    chroma_diag: Dict[str, Any] = {}
    chroma_grid_known: Optional[bool] = None
    chroma_untouched_reason: str = ""
    if chroma_mode != "none":
        t_ch0 = time.perf_counter()
        fn_ch = resolve_slot_handler_or_raise("chroma", chroma_mode)
        sh_ch = (
            validate_slot_shared_inputs(source, cur_idx, {"chroma": chroma_mode}, slot_filter=("chroma",))
            if source is not None
            else {}
        )
        cgs_raw = sh_ch.get("grain_split_chroma_multiframe")
        if isinstance(cgs_raw, Mapping):
            cgs_cur = cgs_raw.get(cur_idx)
            if cgs_cur is None:
                cgs_cur = cgs_raw.get(str(cur_idx))
        else:
            cgs_cur = cgs_raw

        cgs_cur = assert_multiframe_chroma_grain_split(cgs_cur, frame_idx=cur_idx)

        chroma_grid = None
        if source is not None:
            chroma_grid = get_source_shared_input(source, "chroma_grid", cur_idx)
            if chroma_grid is None:
                chroma_grid = getattr(source, "chroma_grid", None)

        grid_is_known = bool(chroma_grid is not None and getattr(chroma_grid, "is_known", False))
        if not grid_is_known:
            chroma_grid_known = False
            sub_s = getattr(chroma_grid, "subsampling", "missing") if chroma_grid is not None else "missing"
            sit_s = getattr(chroma_grid, "siting", "missing") if chroma_grid is not None else "missing"
            chroma_untouched_reason = (
                f"unknown_chroma_grid (subsampling={sub_s!r}, siting={sit_s!r}): "
                "Entry #37 leaves chroma 0.0 ULP untouched when subsampling or siting is unknown."
            )
            if cur_split is None and source is not None:
                cur_split = source.grain_split(cur_idx)
            if cur_split is not None and cur_split.film_uv is not None:
                cur_uv = cur_split.film_uv.to(device=dev, dtype=torch.float32)
            else:
                cur_uv = t4_out.out_uv
        else:
            chroma_grid_known = True
            exp_c_hw = chroma_grid.expected_chroma_shape(H4, W4)
            c_in_uv = cgs_cur.clean_uv.to(device=dev, dtype=torch.float32)
            g_in_uv = cgs_cur.grain_uv.to(device=dev, dtype=torch.float32)
            if tuple(c_in_uv.shape) != (2, exp_c_hw[0], exp_c_hw[1]):
                raise ValueError(
                    f"Entry #37 chroma_grid {chroma_grid!r} expects coded chroma shape (2, {exp_c_hw[0]}, {exp_c_hw[1]}) "
                    f"for luma ({H4}, {W4}), got clean_uv shape {tuple(c_in_uv.shape)}."
                )
            if tuple(g_in_uv.shape) != tuple(c_in_uv.shape):
                raise ValueError(
                    f"Entry #37 grain_uv shape {tuple(g_in_uv.shape)} != clean_uv shape {tuple(c_in_uv.shape)}."
                )
            ch_ctx = ChromaSlotContext(
                cur_idx=cur_idx,
                mode=chroma_mode,
                clean_uv=c_in_uv,
                chroma_grid=chroma_grid,
                source_bits=source_bits,
                t1_out=t1_out,
                t2_out=t2_out,
                t3_out=t3_out,
                t4_out=t4_out,
                switches=switches,
                shared_inputs=sh_ch,
            )
            ch_res = fn_ch(ch_ctx)
            if isinstance(ch_res, ChromaResult):
                res_clean_uv = ch_res.clean_uv
                chroma_diag = dict(ch_res.diagnostics)
            elif torch.is_tensor(ch_res):
                res_clean_uv = ch_res
            else:
                raise TypeError(
                    f"chroma slot handler ({chroma_mode!r}) must return ChromaResult or Tensor, got {type(ch_res).__name__}"
                )
            if tuple(res_clean_uv.shape) != tuple(c_in_uv.shape):
                raise ValueError(
                    f"chroma slot ({chroma_mode!r}) returned clean_uv shape {tuple(res_clean_uv.shape)} != {tuple(c_in_uv.shape)}"
                )
            clean_uv = res_clean_uv.to(device=dev, dtype=torch.float32)
            if not bool(torch.isfinite(clean_uv).all()):
                raise ValueError(f"chroma slot ({chroma_mode!r}) produced non-finite clean_uv values.")
            # H9: Clamp ONLY modified chroma pixels; preserve 0.0 ULP on untouched film_uv pixels!
            changed_c = clean_uv != c_in_uv
            raw_c_uv = clean_uv + g_in_uv
            clamped_c_uv = raw_c_uv.clamp(0.0, peak_code)
            c_film_uv = cgs_cur.film_uv.to(device=dev, dtype=torch.float32) if cgs_cur.film_uv is not None else None
            if c_film_uv is not None and tuple(c_film_uv.shape) == tuple(raw_c_uv.shape):
                use_c_film = (~changed_c) & (torch.abs(c_film_uv - clamped_c_uv) <= _FP32_FILM_RECON_TOL)
                cur_uv = torch.where(changed_c, clamped_c_uv, torch.where(use_c_film, c_film_uv, clamped_c_uv))
            else:
                cur_uv = clamped_c_uv
            chroma_applied = chroma_mode
        chroma_ms = (time.perf_counter() - t_ch0) * 1000.0

    # ---- Optional legacy T5 guard hooks ----
    hooks_run: List[str] = []
    hook_diags: Dict[str, Any] = {}
    if guards_enabled and len(T5_GUARD_HOOKS) > 0:
        for name, fn in T5_GUARD_HOOKS:
            new_y, new_uv, diag = fn(cur_y, cur_uv, t4_out, t1_out, t2_out, t3_out, switches)
            cur_y, cur_uv = new_y, new_uv
            hooks_run.append(name)
            hook_diags[name] = diag

    modified = not (torch.equal(cur_y, t4_out.out_y) and torch.equal(cur_uv, t4_out.out_uv))

    t5_diags: Dict[str, Any] = {
        "guards_enabled": guards_enabled,
        "registered_hooks": list_t5_guards(),
        "hook_diagnostics": hook_diags,
        "motion_dial": motion_dial_mode,
        "active_motion_dial_modes": list(active_md_modes),
        "active_protect_flags": list(active_protect_flags),
        "chroma": chroma_mode,
        "chroma_applied": chroma_applied,
        "chroma_diagnostics": chroma_diag,
        "pulse": pulse_mode,
        "pulse_applied": pulse_applied,
        "pulse_diagnostics": pulse_diag,
        "after": after_mode,
        "after_diagnostics": after_diag,
        "grain_reattached_after_clean_slots": any_clean_slot_ran,
        "optional_input_notes": optional_input_notes,
    }
    if chroma_grid_known is not None:
        t5_diags["chroma_grid_known"] = chroma_grid_known
    if chroma_untouched_reason:
        t5_diags["chroma_untouched_reason"] = chroma_untouched_reason
    if direct_t5_band_limit_fallback:
        t5_diags["direct_t5_band_limit_fallback"] = True
        t5_diags["direct_t5_fallback_reason"] = direct_t5_fallback_reason

    return T5GuardsOutput(
        cur_idx=cur_idx,
        out_y=cur_y,
        out_uv=cur_uv,
        hooks_run=tuple(hooks_run),
        modified=modified,
        diagnostics=t5_diags,
        clean_out_y=clean_y,
        clean_out_uv=clean_uv,
        chroma_applied=chroma_applied,
        pulse_applied=pulse_applied,
        after_applied=after_applied,
        combined_limit_summary=combined_limit_summary,
        slot_time_ms={
            "motion_dial": motion_dial_ms,
            "protect": protect_ms,
            "chroma": chroma_ms,
            "pulse": pulse_ms,
            "after": after_ms,
        },
    )
