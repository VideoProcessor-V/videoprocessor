"""t1_frames.py: Station T1 — Neighbour frame selection (Slots 1 `chooser`, 2 `carry`).

Selects neighbour frames for moment=0.0 temporal detail around `cur_idx`:
  - Hard reach ceiling: up to 8 frames back (`MAX_BACK_LIMIT = 8`, `TdV2DonorChooser.h::maxBack`)
    and 6 frames ahead (`MAX_AHEAD_LIMIT = 6`, `TdV2DonorChooser.h::maxAhead` & Entries #17/#20).
    Default `max_ahead` remains `4` (`DEFAULT_MAX_AHEAD`) for backward-compatible `CORE`.
  - Clamped strictly at scene cuts (`respect_cuts`) and by the active buffer queue (`queue_range`).
  - Slot 1 (`chooser`): `"nearest"` (filled: nearest N, tie-breaking past before future matching
    `TdV2DonorChooser.h:310`); `"engine"` and `"best"` are empty until registered via `slots_td`.
  - Slot 2 (`carry`): `"none"` (filled); `"picture"` and `"address"` are empty until registered,
    with strict scene-cut reset (`prev_state=None`) and `proven_anew` verification.
"""
from __future__ import annotations

import time
from typing import Any, Dict, List, Optional, Tuple

from td.contracts_td import T1FramesOutput, TdFrameSource
from td.inputs_td import validate_slot_shared_inputs
from td.slots_td import (
    CarryContext,
    CarryResult,
    CarryState,
    ChooserContext,
    ChooserResult,
    resolve_slot_handler_or_raise,
)

# Contract ceilings from ComposedVectorPlan.h / TdV2Config.h / TdV2DonorChooser.h (Rule 1: zero invented constants).
MAX_BACK_LIMIT: int = 8
MAX_AHEAD_LIMIT: int = 6
DEFAULT_MAX_AHEAD: int = 4


def _enclosing_scene_bounds(cur_idx: int, lo: int, hi: int, cuts: Tuple[int, ...]) -> Tuple[int, int]:
    """Return inclusive [scene_lo, scene_hi] containing `cur_idx`, given cut-start indices `cuts`.

    Convention matching `TdV2UnifiedEngine.cpp`: a cut at frame `c` starts a new scene at `c`,
    so frames `< c` belong to the previous scene and frames `>= c` belong to the scene starting at `c`.
    """
    scene_lo = int(lo)
    scene_hi = int(hi)
    for c in sorted(int(x) for x in cuts):
        if c <= cur_idx:
            if c > scene_lo:
                scene_lo = c
        else:
            if c - 1 < scene_hi:
                scene_hi = c - 1
    return scene_lo, scene_hi


def run_station_t1_frames(
    source: TdFrameSource,
    cur_idx: int,
    switches: Dict[str, Any],
    *,
    carry_state: Optional[CarryState] = None,
) -> T1FramesOutput:
    """Station T1: choose valid neighbour frames via Slot 1 (`chooser`) and Slot 2 (`carry`)."""
    cur = int(cur_idx)
    if not (source.lo <= cur <= source.hi):
        raise ValueError(f"cur_idx={cur} outside source range [{source.lo}, {source.hi}]")

    n_want = max(0, int(switches.get("neighbour_n", 4)))
    req_back = min(max(0, int(switches.get("max_back", MAX_BACK_LIMIT))), MAX_BACK_LIMIT)
    req_ahead = min(max(0, int(switches.get("max_ahead", DEFAULT_MAX_AHEAD))), MAX_AHEAD_LIMIT)
    respect_cuts = bool(switches.get("respect_cuts", True))

    q_lo_raw, q_hi_raw = source.queue_range(cur)
    queue_lo = max(int(source.lo), int(q_lo_raw))
    queue_hi = min(int(source.hi), int(q_hi_raw))
    if queue_lo > cur:
        queue_lo = cur
    if queue_hi < cur:
        queue_hi = cur

    raw_cuts = getattr(source, "cuts", None)
    cuts = tuple(int(c) for c in raw_cuts) if raw_cuts is not None else ()
    if respect_cuts:
        scene_lo, scene_hi = _enclosing_scene_bounds(cur, source.lo, source.hi, cuts)
    else:
        scene_lo, scene_hi = int(source.lo), int(source.hi)

    reach_lo = cur - req_back
    reach_hi = cur + req_ahead

    clamped_by_cut = bool(respect_cuts and (scene_lo > max(queue_lo, reach_lo) or scene_hi < min(queue_hi, reach_hi)))
    clamped_by_queue = bool(queue_lo > reach_lo or queue_hi < reach_hi)

    rejected: Dict[int, str] = {}
    legal: List[int] = []

    # Inspect every candidate inside the maximum contract window [cur - 8, cur + 6] so every refusal is visible.
    for cand in range(cur - MAX_BACK_LIMIT, cur + MAX_AHEAD_LIMIT + 1):
        if cand == cur:
            continue
        if cand < reach_lo or cand > reach_hi:
            rejected[cand] = "out_of_reach"
            continue
        if cand < source.lo or cand > source.hi:
            rejected[cand] = "outside_source"
            continue
        if cand < queue_lo or cand > queue_hi:
            rejected[cand] = "short_queue"
            continue
        if respect_cuts and (cand < scene_lo or cand > scene_hi):
            rejected[cand] = "across_cut"
            continue
        legal.append(cand)

    # Nearest first; ties break past (cand < cur) before future (cand > cur) matching TdV2DonorChooser.h:310.
    legal.sort(key=lambda d: (abs(cur - d), 0 if d < cur else 1, d))

    # ---- Slot 1: `chooser` ----
    chooser_mode = str(switches.get("chooser", "nearest"))
    t_ch0 = time.perf_counter()
    selected_list: List[int] = []
    donor_kinds: Dict[int, str] = {}

    if chooser_mode == "nearest":
        validate_slot_shared_inputs(source, cur, switches, slot_filter=("chooser",))
        selected_list = list(legal[:n_want])
        for dropped in legal[n_want:]:
            rejected[dropped] = "exceeds_neighbour_n"
        for d in selected_list:
            donor_kinds[d] = "neighbour"
    elif chooser_mode in ("engine", "best"):
        handler = resolve_slot_handler_or_raise("chooser", chooser_mode)
        shared_in = validate_slot_shared_inputs(source, cur, switches, slot_filter=("chooser",))
        quality_by_frame: Dict[int, Any] = {}
        fq_fn = getattr(source, "frame_quality", None)
        if callable(fq_fn):
            for fi in [cur] + list(legal):
                q = fq_fn(int(fi))
                if q is not None:
                    quality_by_frame[int(fi)] = q
        ctx = ChooserContext(
            cur_idx=cur,
            legal_candidates=tuple(legal),
            scene_lo=scene_lo,
            scene_hi=scene_hi,
            queue_lo=queue_lo,
            queue_hi=queue_hi,
            max_back=req_back,
            max_ahead=req_ahead,
            neighbour_n=n_want,
            quality_by_frame=quality_by_frame,
            cuts=cuts,
            switches=switches,
            shared_inputs=shared_in,
        )
        res = handler(ctx)
        if not isinstance(res, ChooserResult):
            raise TypeError(
                f"chooser slot handler ({chooser_mode!r}) must return ChooserResult, got {type(res).__name__}"
            )
        seen_donors = set()
        for d_raw in res.selected_donors:
            d = int(d_raw)
            if d == cur:
                raise ValueError(f"chooser slot ({chooser_mode!r}) illegally selected cur_idx={cur}")
            if d < source.lo or d > source.hi:
                raise ValueError(
                    f"chooser slot ({chooser_mode!r}) selected donor {d} outside source [{source.lo}, {source.hi}]"
                )
            if d < queue_lo or d > queue_hi:
                raise ValueError(
                    f"chooser slot ({chooser_mode!r}) selected donor {d} outside queue [{queue_lo}, {queue_hi}]"
                )
            if respect_cuts and (d < scene_lo or d > scene_hi):
                raise ValueError(
                    f"chooser slot ({chooser_mode!r}) selected donor {d} across scene cut "
                    f"(enclosing scene [{scene_lo}, {scene_hi}])"
                )
            if d < reach_lo or d > reach_hi:
                raise ValueError(
                    f"chooser slot ({chooser_mode!r}) selected donor {d} outside reach [{reach_lo}, {reach_hi}]"
                )
            if d in seen_donors:
                continue
            seen_donors.add(d)
            selected_list.append(d)
        default_kind = "best" if chooser_mode == "best" else "neighbour"
        for d in selected_list:
            donor_kinds[d] = str(res.donor_kinds.get(d, default_kind))
        for cand in legal:
            if cand not in seen_donors:
                rejected[cand] = f"not_selected_by_{chooser_mode}"
    else:
        raise ValueError(f"Unknown chooser mode {chooser_mode!r}; expected 'nearest', 'engine', or 'best'")

    chooser_ms = (time.perf_counter() - t_ch0) * 1000.0

    # ---- Slot 2: `carry` at T1 ----
    carry_mode = str(switches.get("carry", "none"))
    is_cut = bool(
        respect_cuts
        and (
            cur in cuts
            or (
                carry_state is not None
                and (
                    carry_state.scene_start_idx != scene_lo
                    or carry_state.last_frame_idx < scene_lo
                    or carry_state.last_frame_idx > scene_hi
                )
            )
        )
    )

    carry_reset_at_cut = False
    carry_extra_donors: Tuple[int, ...] = ()
    carry_addresses: Optional[Dict[str, Any]] = None
    carry_state_out: Optional[CarryState] = None
    carry_ms = 0.0

    if carry_mode == "none":
        carry_ms = 0.0
    elif carry_mode in ("picture", "address"):
        t_ca0 = time.perf_counter()
        carry_handler = resolve_slot_handler_or_raise("carry", carry_mode)
        carry_shared_in = validate_slot_shared_inputs(source, cur, switches, slot_filter=("carry",))
        # STRICT CUT RESET: NEVER pass pre-cut carried state across a scene boundary.
        eff_prev = None if is_cut else carry_state
        cctx = CarryContext(
            cur_idx=cur,
            mode=carry_mode,
            prev_state=eff_prev,
            is_cut=is_cut,
            scene_lo=scene_lo,
            scene_hi=scene_hi,
            switches=switches,
            shared_inputs=carry_shared_in,
            source=source,
        )
        cres = carry_handler(cctx)
        if not isinstance(cres, CarryResult):
            raise TypeError(
                f"carry slot handler ({carry_mode!r}) must return CarryResult, got {type(cres).__name__}"
            )
        if not bool(cres.proven_anew):
            raise RuntimeError(
                f"carry slot ({carry_mode!r}) returned proven_anew=False at frame {cur}; "
                "carried state must be proven anew on every real frame (Entry #20)."
            )

        selected_set = set(selected_list)
        extra_added: List[int] = []
        for ed_raw in cres.extra_donors:
            ed = int(ed_raw)
            if ed == cur:
                continue
            if ed < source.lo or ed > source.hi:
                if ed not in rejected:
                    rejected[ed] = "carry_outside_source"
                continue
            if ed < queue_lo or ed > queue_hi:
                if ed not in rejected:
                    rejected[ed] = "carry_short_queue"
                continue
            if respect_cuts and (ed < scene_lo or ed > scene_hi):
                rejected[ed] = "carry_across_cut"
                continue
            if ed in selected_set:
                continue
            selected_set.add(ed)
            selected_list.append(ed)
            extra_added.append(ed)
            donor_kinds[ed] = "carried"
            rejected.pop(ed, None)

        carry_extra_donors = tuple(extra_added)
        carry_addresses = cres.address_list
        if cres.next_state is not None:
            ns = cres.next_state
            carry_state_out = CarryState(
                last_frame_idx=cur,
                mode=str(ns.mode or carry_mode),
                scene_start_idx=scene_lo,
                carried_frame_idx=ns.carried_frame_idx,
                carried_picture_y=ns.carried_picture_y,
                carried_addresses=ns.carried_addresses,
                proven_on_frame_idx=ns.proven_on_frame_idx if ns.proven_on_frame_idx is not None else cur,
                metadata=dict(ns.metadata),
            )
        carry_reset_at_cut = bool(is_cut or cres.reset_at_cut)
        carry_ms = (time.perf_counter() - t_ca0) * 1000.0
    else:
        raise ValueError(f"Unknown carry mode {carry_mode!r}; expected 'none', 'picture', or 'address'")

    selected = tuple(selected_list)
    spans = tuple(cur - d for d in selected)
    return T1FramesOutput(
        cur_idx=cur,
        selected_donors=selected,
        spans=spans,
        scene_lo=scene_lo,
        scene_hi=scene_hi,
        queue_lo=queue_lo,
        queue_hi=queue_hi,
        eff_max_back=req_back,
        eff_max_ahead=req_ahead,
        neighbour_n=n_want,
        clamped_by_cut=clamped_by_cut,
        clamped_by_queue=clamped_by_queue,
        rejected=rejected,
        chooser_used=chooser_mode,
        carry_used=carry_mode,
        carry_reset_at_cut=carry_reset_at_cut,
        carry_extra_donors=carry_extra_donors,
        carry_addresses=carry_addresses,
        carry_state_out=carry_state_out,
        donor_kinds=donor_kinds,
        slot_time_ms={"chooser": chooser_ms, "carry": carry_ms},
    )
