"""pipeline_td.py: Fixed 5-station Temporal Detail (TD) pipeline orchestrator inside dj-base.

Reuses `dj-base`'s `cache.StageCache` directly (zero edits to `dj-base/cache.py`):
  - Stations execute strictly in order T1 -> T2 -> T3 -> T4 -> T5.
  - Stage `k` is keyed strictly by:
      * switches of stations `1..k`,
      * cumulative SHA-256 `td_code_hash` over `dj-base` shared code + `td/` shared code +
        `td/` station modules `1..k` + registered slot handlers (station 1 for chooser/carry,
        station 5 for motion_dial/protect/after via `slot_registry_fingerprint()`) +
        active `T5_GUARD_HOOKS` identities/bytecode (at k>=5),
      * cumulative `td_input_key` hashing `source_bits`, frame/split/motion/cut/thing inputs,
        `carry_state` (at k=1), and loaded active shared inputs (at k=1 and k=5).
    Changing ANY switch, `td/*.py` code file, input tensor, shared input, carry_state,
    registered slot handler, or T5 guard hook invalidates affected stations in BOTH memory
    and disk cache immediately.
  - Preset `OFF` returns the untouched film frame bit-for-bit (`0.0` ULP).
  - Preset `CORE` runs T1 -> T2 -> T3 -> T4 -> T5 (all 6 Entry #20 slots OFF by default).
  - Preset `ENGINE` runs unmodified `D:\\codex\\vp-td-engine` (1d1b4463) via `engine_bridge.py`.
"""
from __future__ import annotations

import hashlib
import os
import time
from collections.abc import Mapping
from typing import Any, Dict, List, Optional, Tuple
import numpy as np
import torch

from cache import StageCache
from contracts import FRAME_FETCH_THING_BG
from td.contracts_td import (
    GrainSplitFrame,
    MissingSharedProductError,
    T1FramesOutput,
    T2AlignOutput,
    T3WeightsOutput,
    T4DetailOutput,
    T5GuardsOutput,
    TdFinalOutput,
    TdFrameSource,
)
from td.engine_bridge import run_vp_td_engine_unchanged
from td.inputs_td import get_source_shared_input, required_inputs_for_switches
from td.settings_td import TdSettingsRegistry, load_td_registry
from td.slots_td import (
    CarryState,
    ChromaGridSpec,
    PROTECT_FLAGS,
    SLOT_SPECS,
    expand_motion_dial_modes,
    get_slot_handler,
    list_registered_slot_handlers,
    slot_registry_fingerprint,
)
from td.t1_frames import MAX_AHEAD_LIMIT, MAX_BACK_LIMIT, run_station_t1_frames
from td.t2_align import run_station_t2_align
from td.t3_weights import run_station_t3_weights
from td.t4_detail import run_station_t4_detail
from td.t5_guards import T5_GUARD_HOOKS, compute_active_band_limits, run_station_t5_guards

_TD_CODE_ROOT = os.path.dirname(os.path.abspath(__file__))

TD_SHARED_CODE_FILES: Tuple[str, ...] = (
    "__init__.py",
    "contracts_td.py",
    "inputs_td.py",
    "slots_td.py",
    "settings_td.py",
    "settings_td.json",
    os.path.join("manifests", "td_inputs_contract.json"),
    "pipeline_td.py",
)

TD_STATION_CODE_FILES: Dict[int, Tuple[str, ...]] = {
    1: ("t1_frames.py",),
    2: ("t2_align.py",),
    3: ("t3_weights.py",),
    4: ("t4_detail.py",),
    5: ("t5_guards.py",),
}

TD_ENGINE_CODE_FILES: Tuple[str, ...] = (
    "engine_bridge.py",
    os.path.join("cpp", "td_engine_bridge.cpp"),
)


def _zero_slot_time_map() -> Dict[str, float]:
    return {
        "chooser": 0.0,
        "carry": 0.0,
        "band_max": 0.0,
        "motion_dial": 0.0,
        "protect": 0.0,
        "chroma": 0.0,
        "pulse": 0.0,
        "after": 0.0,
    }


def _hash_file_bytes(h: "hashlib._Hash", rel_name: str, full_path: str) -> None:
    h.update(rel_name.replace("\\", "/").encode("utf-8"))
    if os.path.isfile(full_path):
        with open(full_path, "rb") as fh:
            h.update(b":")
            h.update(fh.read())
    else:
        h.update(b":MISSING")
    h.update(b";")


def _hash_tensor_bytes(h: "hashlib._Hash", label: str, t: Optional[torch.Tensor]) -> None:
    h.update(label.encode("utf-8"))
    if t is None:
        h.update(b":NONE;")
        return
    tc = t.detach().cpu().contiguous()
    h.update(f":{tc.dtype}:{tuple(tc.shape)}:".encode("utf-8"))
    if tc.numel() > 0:
        h.update(tc.numpy().tobytes())
    h.update(b";")


def _hash_generic_value(h: "hashlib._Hash", label: str, val: Any) -> None:
    """Deterministically hash arbitrary shared-input payloads or CarryState objects."""
    if val is None:
        h.update(f"{label}:NONE;".encode("utf-8"))
        return
    if torch.is_tensor(val):
        _hash_tensor_bytes(h, label, val)
        return
    if isinstance(val, np.ndarray):
        arr = np.ascontiguousarray(val)
        h.update(f"{label}:np:{arr.dtype}:{arr.shape}:".encode("utf-8"))
        if arr.size > 0:
            h.update(arr.tobytes())
        h.update(b";")
        return
    if isinstance(val, (bool, int, float, str)):
        h.update(f"{label}={val!r};".encode("utf-8"))
        return
    if isinstance(val, GrainSplitFrame):
        h.update(
            f"{label}:GSF(f={val.frame_idx},tag={val.separator_tag!r},"
            f"law={val.split_law!r},c={val.separator_commit!r},"
            f"mode={getattr(val, 'separator_mode', '')!r},nb={getattr(val, 'neighbours_used', 0)},"
            f"keff={getattr(val, 'mean_keff', 0.0)!r},lv={getattr(val, 'law_version', 0)});".encode("utf-8")
        )
        _hash_tensor_bytes(h, f"{label}.fy", val.film_y)
        _hash_tensor_bytes(h, f"{label}.fuv", val.film_uv)
        _hash_tensor_bytes(h, f"{label}.cy", val.clean_y)
        _hash_tensor_bytes(h, f"{label}.gy", val.grain_y)
        _hash_tensor_bytes(h, f"{label}.cuv", val.clean_uv)
        _hash_tensor_bytes(h, f"{label}.guv", val.grain_uv)
        _hash_tensor_bytes(h, f"{label}.gvl", val.grain_var_luma)
        _hash_tensor_bytes(h, f"{label}.gvb", val.grain_var_band)
        return
    if isinstance(val, ChromaGridSpec):
        h.update(
            f"{label}:CGS(sub={val.subsampling!r},sit={val.siting!r},w={val.width},h={val.height});".encode("utf-8")
        )
        return
    if all(hasattr(val, attr) for attr in ("cell_px", "width_px", "confidence", "valid")):
        h.update(f"{label}:CBG(cell={getattr(val, 'cell_px', 0)});".encode("utf-8"))
        _hash_generic_value(h, f"{label}.w", getattr(val, "width_px"))
        _hash_generic_value(h, f"{label}.c", getattr(val, "confidence"))
        _hash_generic_value(h, f"{label}.v", getattr(val, "valid"))
        return
    if isinstance(val, CarryState):
        h.update(
            f"{label}:CS(last={val.last_frame_idx},mode={val.mode!r},"
            f"scene={val.scene_start_idx},cf={val.carried_frame_idx},"
            f"prov={val.proven_on_frame_idx});".encode("utf-8")
        )
        _hash_tensor_bytes(h, f"{label}.pic", val.carried_picture_y)
        _hash_generic_value(h, f"{label}.addr", val.carried_addresses)
        _hash_generic_value(h, f"{label}.meta", val.metadata)
        return
    if isinstance(val, Mapping):
        h.update(f"{label}:map({len(val)})[".encode("utf-8"))
        for k in sorted(val.keys(), key=lambda x: str(x)):
            _hash_generic_value(h, f"{label}.{k}", val[k])
        h.update(b"];")
        return
    if isinstance(val, (tuple, list)):
        h.update(f"{label}:seq({len(val)})[".encode("utf-8"))
        for idx, item in enumerate(val):
            _hash_generic_value(h, f"{label}[{idx}]", item)
        h.update(b"];")
        return
    h.update(f"{label}:{type(val).__qualname__}:{val!r};".encode("utf-8"))


def _hash_callable_fingerprint(h: "hashlib._Hash", prefix: str, fn: Any) -> None:
    h.update(f"{prefix}:{getattr(fn, '__module__', '')}.{getattr(fn, '__qualname__', '')}:".encode("utf-8"))
    code = getattr(fn, "__code__", None)
    if code is not None:
        h.update(code.co_code)
        h.update(repr(code.co_consts).encode("utf-8"))
        h.update(repr(code.co_names).encode("utf-8"))
    closure = getattr(fn, "__closure__", None)
    if closure:
        for ci, cell in enumerate(closure):
            try:
                val = cell.cell_contents
            except ValueError:
                continue
            if torch.is_tensor(val):
                _hash_tensor_bytes(h, f"c{ci}", val)
            elif isinstance(val, (bool, int, float, str)):
                h.update(f"c{ci}={val!r};".encode("utf-8"))
    h.update(b";")


def _hash_t5_hooks(h: "hashlib._Hash") -> None:
    h.update(f"t5_hooks_n={len(T5_GUARD_HOOKS)}:".encode("utf-8"))
    for name, fn in T5_GUARD_HOOKS:
        _hash_callable_fingerprint(h, name, fn)


def _hash_slot_handlers_up_to_station(h: "hashlib._Hash", st: int) -> None:
    """Hash registered slot handlers affecting stations `<= st`.

    `motion_dial` and `protect` feed `BandLimitMap` into Station T3 (P1-1), so their handlers
    invalidate stations 3..5 while `after`, `chroma`, `pulse`, and `T5_GUARD_HOOKS` stay strictly
    Station 5 so T1..T4 hit cache when only T5 post/guard hooks change.
    """
    if st >= 5:
        h.update(f"slots_all={slot_registry_fingerprint()};".encode("utf-8"))
        return
    keys = [
        (slot, val)
        for (slot, val) in list_registered_slot_handlers()
        if slot in SLOT_SPECS
        and (
            SLOT_SPECS[slot].station_index <= st
            or (st >= 3 and slot in ("motion_dial", "protect"))
        )
    ]
    h.update(f"slots_le_{st}_n={len(keys)};".encode("utf-8"))
    for slot, val in keys:
        fn = get_slot_handler(slot, val)
        if fn is not None:
            _hash_callable_fingerprint(h, f"{slot}:{val}", fn)


def _has_active_band_limit_switches(switches: Dict[str, Any]) -> bool:
    if len(expand_motion_dial_modes(switches.get("motion_dial", "none"))) > 0:
        return True
    return any(bool(switches.get(pf, False)) for pf in PROTECT_FLAGS)


def compute_td_code_hash(
    station: int,
    engine: str,
    switches: Dict[str, Any],
    base_cache: Optional[StageCache] = None,
    td_code_root: str = _TD_CODE_ROOT,
) -> str:
    """Compute cumulative SHA-256 over shared dj-base + td/ files up to `station` + active slot handlers + T5 hooks."""
    st = int(station)
    h = hashlib.sha256()
    h.update(f"td_code_v3:eng={engine}:st={st};".encode("utf-8"))

    # Include dj-base shared core code (ops, contracts, frame_fetch, cache) so shared edits invalidate TD too
    if base_cache is not None and hasattr(base_cache, "code_hash_up_to_station"):
        h.update(f"dj_base={base_cache.code_hash_up_to_station(1)};".encode("utf-8"))

    for rel in TD_SHARED_CODE_FILES:
        _hash_file_bytes(h, f"td/{rel}", os.path.join(td_code_root, rel))
    for s_idx in range(1, st + 1):
        for rel in TD_STATION_CODE_FILES.get(s_idx, ()):
            _hash_file_bytes(h, f"td/{rel}", os.path.join(td_code_root, rel))
    if st in (3, 4) and _has_active_band_limit_switches(switches):
        _hash_file_bytes(h, "td/t5_guards.py", os.path.join(td_code_root, "t5_guards.py"))
    if engine == "vp_td_engine":
        for rel in TD_ENGINE_CODE_FILES:
            _hash_file_bytes(h, f"td/{rel}", os.path.join(td_code_root, rel))
    _hash_slot_handlers_up_to_station(h, st)
    if st >= 5:
        _hash_t5_hooks(h)
    return h.hexdigest()[:24]


def _hash_active_shared_inputs_for_slots(
    h: "hashlib._Hash",
    source: TdFrameSource,
    cur_idx: int,
    switches: Dict[str, Any],
    slot_filter: Tuple[str, ...],
    prefix: str,
) -> None:
    """Safely fingerprint loaded active shared inputs for `slot_filter` without raising before empty-slot checks."""
    seen: set = set()
    for _slot_name, _active_val, pk in required_inputs_for_switches(switches, slot_filter=slot_filter):
        if pk in seen:
            continue
        seen.add(pk)
        try:
            val = get_source_shared_input(source, pk, int(cur_idx))
        except MissingSharedProductError as exc:
            h.update(f"{prefix}_{pk}:MISSING_ERR:{exc};".encode("utf-8"))
            continue
        _hash_generic_value(h, f"{prefix}_{pk}", val)


def compute_td_input_key(
    source: TdFrameSource,
    cur_idx: int,
    station: int,
    switches: Dict[str, Any],
    t1_out: Optional[T1FramesOutput] = None,
    prev_key: str = "",
    carry_state: Optional[CarryState] = None,
) -> str:
    """Compute cumulative per-station input fingerprint so ANY frame, split, motion, cut, thing,
    carry_state, active shared input, or T5 hook change invalidates affected StageCache entries."""
    st = int(station)
    h = hashlib.blake2b(digest_size=16)
    h.update(f"td_in_v2:st={st}:prev={prev_key};".encode("utf-8"))

    if st == 1:
        q_lo, q_hi = source.queue_range(cur_idx)
        h.update(
            f"src={source.source_id}:bits={int(getattr(source, 'source_bits', 10))}:"
            f"lo={int(source.lo)}:hi={int(source.hi)}:cur={int(cur_idx)}:"
            f"cuts={tuple(getattr(source, 'cuts', ()) or ())}:q=({q_lo},{q_hi});".encode("utf-8")
        )
        _hash_generic_value(h, "carry_state", carry_state)
        _hash_active_shared_inputs_for_slots(h, source, cur_idx, switches, ("chooser", "carry"), "sh1")
        if str(switches.get("chooser", "nearest")) in ("engine", "best"):
            fq_fn = getattr(source, "frame_quality", None)
            if callable(fq_fn):
                lo_c = max(int(source.lo), int(cur_idx) - MAX_BACK_LIMIT)
                hi_c = min(int(source.hi), int(cur_idx) + MAX_AHEAD_LIMIT)
                for fi in range(lo_c, hi_c + 1):
                    _hash_generic_value(h, f"fq_{fi}", fq_fn(fi))
        return h.hexdigest()

    donors = t1_out.selected_donors if t1_out is not None else ()
    span_frames = sorted({int(cur_idx)} | set(int(d) for d in donors))

    if st == 2:
        motion_source = str(switches.get("motion_source", "ours"))
        same_thing_only = bool(switches.get("same_thing_only", True))
        actual_fn = getattr(source, "motion_source_actual", None)
        ms_actual = str(actual_fn(motion_source)) if callable(actual_fn) else motion_source
        h.update(f"ms={motion_source}:ms_act={ms_actual}:same={same_thing_only};".encode("utf-8"))

        cur_th = source.thing_labels(cur_idx)
        unique_things = [FRAME_FETCH_THING_BG]
        if same_thing_only and cur_th is not None:
            for v in sorted(int(x) for x in torch.unique(cur_th).tolist() if int(x) >= 0):
                if v not in unique_things:
                    unique_things.append(v)

        for fi in span_frames:
            sp = source.grain_split(fi)
            if sp is None:
                h.update(f"sp_{fi}=NONE;".encode("utf-8"))
            else:
                # L8: include separator_mode, neighbours_used, separator_commit, back/ahead, law_version
                h.update(
                    f"sp_{fi}_tag={sp.separator_tag!r}:law={sp.split_law!r}:"
                    f"mode={getattr(sp, 'separator_mode', '')!r}:nb={int(getattr(sp, 'neighbours_used', 0))}:"
                    f"commit={getattr(sp, 'separator_commit', '')!r}:"
                    f"back={int(getattr(sp, 'back_frames', 0))}:ahead={int(getattr(sp, 'ahead_frames', 0))}:"
                    f"lv={int(getattr(sp, 'law_version', 0))}:"
                    f"keff={float(getattr(sp, 'mean_keff', 0.0)):.8g}:"
                    f"nf={int(getattr(sp, 'nonfinite_pixels', 0))}:"
                    f"fb={int(getattr(sp, 'fallback_pixels', 0))}:"
                    f"dr={int(getattr(sp, 'dropped_repeat', 0))}:"
                    f"psd={float(getattr(sp, 'psd_white', 0.0)):.8g};".encode("utf-8")
                )
                _hash_tensor_bytes(h, f"cy_{fi}", sp.clean_y)
                _hash_tensor_bytes(h, f"cuv_{fi}", sp.clean_uv if sp.clean_uv is not None else sp.film_uv)
            cs = source.cut_state(fi)
            if cs is not None:
                _hash_tensor_bytes(h, f"fg_{fi}", cs.fg)
                _hash_tensor_bytes(h, f"zn_{fi}", cs.zone)
                _hash_tensor_bytes(h, f"unk_{fi}", cs.unk)
            tl = source.thing_labels(fi)
            _hash_tensor_bytes(h, f"tl_{fi}", tl)

        if span_frames:
            min_f, max_f = min(span_frames), max(span_frames)
            for tid in unique_things:
                for p in range(min_f, max_f):
                    mp = source.motion_pair(p, motion_source, thing=tid)
                    if mp is None:
                        h.update(f"mp_{tid}_{p}=NONE;".encode("utf-8"))
                    else:
                        _hash_tensor_bytes(h, f"mf_{tid}_{p}", mp[0])
                        _hash_tensor_bytes(h, f"mb_{tid}_{p}", mp[1])
            for p in range(min_f, max_f):
                up = source.motion_uncertainty(p, motion_source)
                if up is None:
                    h.update(f"unc_{p}=NONE;".encode("utf-8"))
                else:
                    _hash_tensor_bytes(h, f"uf_{p}", up[0])
                    _hash_tensor_bytes(h, f"ub_{p}", up[1])
        # Query motion_source_actual AFTER motion_pair calls so partial stand-in activation is hashed too
        ms_actual_after = str(actual_fn(motion_source)) if callable(actual_fn) else motion_source
        h.update(f"ms_act_after={ms_actual_after};".encode("utf-8"))
        return h.hexdigest()

    if st == 3:
        bc_fn = getattr(source, "brightness_change", None)
        for fi in span_frames:
            sp = source.grain_split(fi)
            if sp is not None:
                _hash_tensor_bytes(h, f"gvl_{fi}", sp.grain_var_luma)
                _hash_tensor_bytes(h, f"gvb_{fi}", sp.grain_var_band)
            ce = source.expected_coding_error(fi)
            _hash_tensor_bytes(h, f"ece_{fi}", ce)
            if callable(bc_fn):
                try:
                    bc_val = bc_fn(cur_idx, fi)
                except TypeError:
                    bc_val = bc_fn(fi)
                if bc_val is None:
                    h.update(f"bc_{fi}=NONE;".encode("utf-8"))
                else:
                    _hash_generic_value(h, f"bc_{fi}", bc_val)
        # P1-1: motion_dial + protect_* switches & shared inputs feed BandLimitMap into Station T3!
        h.update(f"md={switches.get('motion_dial', 'none')!r};".encode("utf-8"))
        for pf in PROTECT_FLAGS:
            h.update(f"{pf}={bool(switches.get(pf, False))};".encode("utf-8"))
        _hash_active_shared_inputs_for_slots(h, source, cur_idx, switches, ("motion_dial", "protect"), "sh3")
        if "object_speed" in expand_motion_dial_modes(switches.get("motion_dial", "none")):
            shared_fn = getattr(source, "shared_input", None)
            if callable(shared_fn):
                for opt_k in ("camera_motion", "object_speed_rel_cam"):
                    try:
                        _hash_generic_value(h, f"sh3_{opt_k}", shared_fn(opt_k, int(cur_idx)))
                    except (KeyError, MissingSharedProductError) as exc:
                        h.update(f"sh3_{opt_k}:UNAVAILABLE:{type(exc).__name__}:{exc};".encode("utf-8"))
        return h.hexdigest()

    if st == 4:
        sp = source.grain_split(cur_idx)
        if sp is not None:
            _hash_tensor_bytes(h, "gy_cur", sp.grain_y)
            _hash_tensor_bytes(h, "guv_cur", sp.grain_uv)
            _hash_tensor_bytes(h, "fy_cur", sp.film_y)
            _hash_tensor_bytes(h, "fuv_cur", sp.film_uv)
        return h.hexdigest()

    # Station 5: include loaded active shared inputs for chroma/pulse/after + chroma_grid + T5 hooks
    _hash_active_shared_inputs_for_slots(h, source, cur_idx, switches, ("chroma", "pulse", "after"), "sh5")
    if bool(switches.get("chroma_detail", False)) or str(switches.get("chroma", "none")) != "none":
        try:
            cg_val = get_source_shared_input(source, "chroma_grid", int(cur_idx))
        except (KeyError, MissingSharedProductError) as exc:
            cg_val = f"ERR:{type(exc).__name__}:{exc}"
        if cg_val is None:
            cg_val = getattr(source, "chroma_grid", None)
        _hash_generic_value(h, "sh5_chroma_grid", cg_val)
    _hash_t5_hooks(h)
    return h.hexdigest()


class TdPipeline:
    """Unified T1..T5 Temporal Detail pipeline runner with `dj-base` StageCache reuse."""

    def __init__(
        self,
        registry: Optional[TdSettingsRegistry] = None,
        cache: Optional[StageCache] = None,
        device: Optional[torch.device] = None,
    ):
        self.registry = registry or load_td_registry()
        self.cache = cache
        if device is None:
            self.device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
        else:
            self.device = torch.device(device)

    def _sync_if_cuda(self) -> None:
        if self.device.type == "cuda" and torch.cuda.is_available():
            torch.cuda.synchronize(self.device)

    def run(
        self,
        source: TdFrameSource,
        cur_idx: int,
        preset: str = "CORE",
        overrides: Optional[Dict[str, Any]] = None,
        switches: Optional[Dict[str, Any]] = None,
        engine: Optional[str] = None,
        case_key: Optional[str] = None,
        carry_state: Optional[CarryState] = None,
    ) -> TdFinalOutput:
        """Execute preset (`OFF`, `CORE`, `ENGINE`) or custom switches on `(source, cur_idx)`."""
        cur = int(cur_idx)
        if switches is not None:
            sw = self.registry.validate_switches(switches)
            eng = engine or "td_core"
            preset_lbl = preset
        else:
            eng, sw = self.registry.resolve_preset(preset, overrides=overrides)
            preset_lbl = preset

        # ---- Preset OFF: untouched film frame bit-for-bit (0.0 ULP) ----
        if eng == "td_off":
            t0 = time.perf_counter()
            Y_film, UV_film, _ = source.frame(cur)
            Y_out = Y_film.to(self.device)
            UV_out = UV_film.to(self.device)
            self._sync_if_cuda()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            return TdFinalOutput(
                cur_idx=cur,
                preset=preset_lbl,
                engine="td_off",
                out_y=Y_out,
                out_uv=UV_out,
                clean_out_y=None,
                passthrough=True,
                selected_donors=(),
                station_time_ms={1: 0.0, 2: 0.0, 3: 0.0, 4: 0.0, 5: 0.0},
                station_cache_hit={1: False, 2: False, 3: False, 4: False, 5: False},
                slot_time_ms=_zero_slot_time_map(),
                diagnostics={"passthrough_reason": "preset_OFF", "copy_ms": round(dt_ms, 3)},
            )

        ck = case_key or f"{source.source_id}_f{cur}"
        rt_key = {
            "source_id": str(source.source_id),
            "source_bits": int(getattr(source, "source_bits", 10)),
            "cur_idx": cur,
            "lo": int(source.lo),
            "hi": int(source.hi),
            "cuts": list(getattr(source, "cuts", ()) or ()),
            "queue": list(source.queue_range(cur)),
        }

        st_time: Dict[int, float] = {}
        st_hit: Dict[int, bool] = {}
        in_keys: Dict[int, str] = {}

        def _run_stage(stage_num: int, fn, t1_ref: Optional[T1FramesOutput] = None):
            t0 = time.perf_counter()
            if self.cache is not None:
                prev_k = in_keys.get(stage_num - 1, "")
                ik = compute_td_input_key(
                    source,
                    cur,
                    stage_num,
                    sw,
                    t1_out=t1_ref,
                    prev_key=prev_k,
                    carry_state=carry_state if stage_num == 1 else None,
                )
                in_keys[stage_num] = ik
                ch = compute_td_code_hash(stage_num, eng, sw, base_cache=self.cache)
                cached = self.cache.get(
                    ck,
                    stage_num,
                    sw,
                    self.device,
                    engine=eng,
                    runtime_key=rt_key,
                    input_key=ik,
                    code_hash=ch,
                )
                if cached is not None:
                    self._sync_if_cuda()
                    st_time[stage_num] = (time.perf_counter() - t0) * 1000.0
                    st_hit[stage_num] = True
                    return cached
            else:
                ik = ""
                ch = ""

            val = fn()
            self._sync_if_cuda()
            st_time[stage_num] = (time.perf_counter() - t0) * 1000.0
            st_hit[stage_num] = False
            if self.cache is not None:
                self.cache.put(
                    ck,
                    stage_num,
                    sw,
                    val,
                    engine=eng,
                    runtime_key=rt_key,
                    input_key=ik,
                    code_hash=ch,
                )
            return val

        # Station T1 — Frames
        t1_out: T1FramesOutput = _run_stage(
            1, lambda: run_station_t1_frames(source, cur, sw, carry_state=carry_state)
        )

        # ---- Preset ENGINE: unmodified D:\codex\vp-td-engine (1d1b4463) ----
        if eng == "vp_td_engine":
            unsupported: List[str] = []
            bm = sw.get("band_max", {"H": 1.0, "M": 1.0, "L": 1.0})
            if isinstance(bm, dict) and any(float(bm.get(k, 1.0)) != 1.0 for k in ("H", "M", "L")):
                unsupported.append(f"band_max={bm!r}")
            if str(sw.get("motion_dial", "none")) != "none":
                unsupported.append(f"motion_dial={sw.get('motion_dial')!r}")
            for pf in PROTECT_FLAGS:
                if bool(sw.get(pf, False)):
                    unsupported.append(f"{pf}=True")
            if str(sw.get("chroma", "none")) != "none":
                unsupported.append(f"chroma={sw.get('chroma')!r}")
            if str(sw.get("pulse", "none")) != "none":
                unsupported.append(f"pulse={sw.get('pulse')!r}")
            if str(sw.get("after", "none")) != "none":
                unsupported.append(f"after={sw.get('after')!r}")
            if bool(sw.get("chroma_detail", False)):
                unsupported.append("chroma_detail=True")
            if unsupported:
                raise ValueError(
                    f"ENGINE preset ('vp_td_engine') does not support active slot overrides: {', '.join(unsupported)}"
                )
            t0 = time.perf_counter()
            out_y, out_uv, clean_out_y, eng_diag = run_vp_td_engine_unchanged(
                source=source,
                cur_idx=cur,
                t1_out=t1_out,
                switches=sw,
                device=self.device,
            )
            self._sync_if_cuda()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            chosen_list = tuple(eng_diag.get("chosen_donors", ()))
            selected_donors = (
                tuple(int(d["frame_idx"]) for d in chosen_list)
                if "chosen_donors" in eng_diag
                else t1_out.selected_donors
            )
            eng_slot_times = {
                "chooser": float(t1_out.slot_time_ms.get("chooser", 0.0)),
                "carry": float(t1_out.slot_time_ms.get("carry", 0.0)),
                "band_max": 0.0,
                "motion_dial": 0.0,
                "protect": 0.0,
                "chroma": 0.0,
                "pulse": 0.0,
                "after": 0.0,
            }
            return TdFinalOutput(
                cur_idx=cur,
                preset=preset_lbl,
                engine="vp_td_engine",
                out_y=out_y,
                out_uv=out_uv,
                clean_out_y=clean_out_y,
                passthrough=False,
                selected_donors=selected_donors,
                station_time_ms={1: st_time[1], 2: 0.0, 3: dt_ms, 4: 0.0, 5: 0.0},
                station_cache_hit={1: st_hit[1], 2: False, 3: False, 4: False, 5: False},
                slot_time_ms=eng_slot_times,
                t1=t1_out,
                carry_state_out=t1_out.carry_state_out,
                chosen_donors=chosen_list,
                diagnostics=eng_diag,
            )

        # ---- Preset CORE: T1 -> T2 -> [BandLimitMap] -> T3 -> T4 -> T5 ----
        t2_out: T2AlignOutput = _run_stage(2, lambda: run_station_t2_align(source, t1_out, sw, self.device), t1_ref=t1_out)

        # Compute active motion_dial / protect_* BandLimitMaps AT MOST ONCE (before T3), feed into T3,
        # and forward summary/timings to T5 without double-running handlers or double-applying cap!
        band_limit_cache_box: Dict[str, Any] = {"computed": False, "result": None}

        def _get_band_limits_once():
            if not band_limit_cache_box["computed"]:
                band_limit_cache_box["result"] = compute_active_band_limits(
                    source=source,
                    cur_idx=cur,
                    t1_out=t1_out,
                    t2_out=t2_out,
                    switches=sw,
                    device=self.device,
                )
                band_limit_cache_box["computed"] = True
            return band_limit_cache_box["result"]

        def _run_t3() -> T3WeightsOutput:
            combined_lim, _lims, _ltimes, _lnotes = _get_band_limits_once()
            return run_station_t3_weights(source, t2_out, sw, self.device, band_limit=combined_lim)

        t3_out: T3WeightsOutput = _run_stage(3, _run_t3, t1_ref=t1_out)
        t4_out: T4DetailOutput = _run_stage(4, lambda: run_station_t4_detail(source, t2_out, t3_out, sw, self.device), t1_ref=t1_out)

        def _run_t5() -> T5GuardsOutput:
            pre_lim = _get_band_limits_once() if _has_active_band_limit_switches(sw) else None
            return run_station_t5_guards(
                t4_out,
                t1_out,
                t2_out,
                t3_out,
                sw,
                source=source,
                precomputed_band_limits=pre_lim,
            )

        t5_out: T5GuardsOutput = _run_stage(5, _run_t5, t1_ref=t1_out)

        slot_time_ms = {
            "chooser": float(t1_out.slot_time_ms.get("chooser", 0.0)),
            "carry": float(t1_out.slot_time_ms.get("carry", 0.0)),
            "band_max": float(t3_out.slot_time_ms.get("band_max", 0.0)),
            "motion_dial": float(t5_out.slot_time_ms.get("motion_dial", 0.0)),
            "protect": float(t5_out.slot_time_ms.get("protect", 0.0)),
            "chroma": float(t5_out.slot_time_ms.get("chroma", 0.0)),
            "pulse": float(t5_out.slot_time_ms.get("pulse", 0.0)),
            "after": float(t5_out.slot_time_ms.get("after", 0.0)),
        }
        clean_out_y = t5_out.clean_out_y if t5_out.clean_out_y is not None else t4_out.clean_out_y
        final_diag: Dict[str, Any] = {
            "t2_fetch_calls": t2_out.total_fetch_calls,
            "motion_source_requested": t2_out.motion_source,
            "motion_source_actual": t2_out.motion_source_actual,
            "t3_weight_mode": t3_out.weight_mode,
            "t3_band_max": dict(t3_out.band_max_applied),
            "t4_grain_policy": t4_out.diagnostics.get("grain_policy"),
            "t5_hooks_run": list(t5_out.hooks_run),
            "slot_time_ms": dict(slot_time_ms),
            "after_applied": t5_out.after_applied,
            "chroma_applied": t5_out.diagnostics.get("chroma_applied", "none"),
            "pulse_applied": t5_out.diagnostics.get("pulse_applied", "none"),
            "combined_limit_summary": dict(t5_out.combined_limit_summary),
            "chooser_used": t1_out.chooser_used,
            "carry_used": t1_out.carry_used,
            "carry_reset_at_cut": t1_out.carry_reset_at_cut,
        }
        if "chroma_grid_known" in t5_out.diagnostics:
            final_diag["chroma_grid_known"] = t5_out.diagnostics["chroma_grid_known"]
        if "chroma_untouched_reason" in t5_out.diagnostics:
            final_diag["chroma_untouched_reason"] = t5_out.diagnostics["chroma_untouched_reason"]

        return TdFinalOutput(
            cur_idx=cur,
            preset=preset_lbl,
            engine=eng,
            out_y=t5_out.out_y,
            out_uv=t5_out.out_uv,
            clean_out_y=clean_out_y,
            passthrough=False,
            selected_donors=t1_out.selected_donors,
            station_time_ms=st_time,
            station_cache_hit=st_hit,
            slot_time_ms=slot_time_ms,
            t1=t1_out,
            t2=t2_out,
            t3=t3_out,
            t4=t4_out,
            t5=t5_out,
            carry_state_out=t1_out.carry_state_out,
            diagnostics=final_diag,
        )
