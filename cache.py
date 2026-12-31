"""cache.py: Code-, input-, and switch-hashed stage cache for stations 1..7.

Key invariants:
  - Stage `k` is keyed strictly by `(case_key, engine, switches[1..k], code_hash[shared + 1..k], input_fp[1..k])`.
  - Changing any switch OR station code in station `k` leaves hashes `1..k-1` identical (100% cache hit)
    and invalidates ONLY stations `k..7`.
  - Changing any shared module (`ops.py`, `contracts.py`, `settings.py`, `stations/frame_fetch.py`, etc.)
    invalidates ALL stations `1..7`.
  - Changing any input film frame, raw motion field, trust map, camera file, owner map, or repaired field
    invalidates the affected stations in BOTH memory AND disk cache (never returning stale data).

Memory/VRAM discipline:
  - All cached tensors are detached and moved to CPU so GPU VRAM is never pinned across cases.
  - Bounded in-memory LRU (`max_mem_entries`) + optional atomic disk persistence (`.pt` files) with
    full SHA-256 verification on load.
"""
from __future__ import annotations

import dataclasses
import enum
import hashlib
import json
import os
import pickle
import threading
import warnings
from collections import OrderedDict
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple
import torch

from settings import SettingsRegistry

SHARED_CODE_FILES: Tuple[str, ...] = (
    "ops.py",
    "contracts.py",
    "datasets.py",
    "settings.py",
    "settings.json",
    "ext_modules.py",
    "cache.py",
    os.path.join("stations", "frame_fetch.py"),
    os.path.join("stations", "pipeline.py"),
)

STATION_CODE_FILES: Dict[int, Tuple[str, ...]] = {
    1: (
        os.path.join("stations", "station1_time.py"),
        os.path.join("stations", "step1_depth.py"),
        os.path.join("stations", "blur_width.py"),
        os.path.join("stations", "focus_face_hook.py"),
    ),
    2: (os.path.join("stations", "station2_motion_in.py"),),
    3: (os.path.join("stations", "station3_things_order.py"),),
    4: (os.path.join("stations", "station4_thing_motion.py"),),
    5: (os.path.join("stations", "station5_background.py"),),
    6: (os.path.join("stations", "station6_drawing.py"),),
    7: (os.path.join("stations", "station7_limits_checks.py"),),
}

_CACHE_FORMAT_VERSION: int = 3
_SMALL_FILE_FULL_HASH_LIMIT: int = 64 * 1024 * 1024  # 64 MiB: hash full file bytes directly
_SLICE_SAMPLE_BYTES: int = 65536                     # 64 KiB head/mid/tail probes inside multi-GB video frames


def _to_cpu(obj: Any) -> Any:
    if torch.is_tensor(obj):
        return obj.detach().cpu().clone()
    if isinstance(obj, dict):
        return {k: _to_cpu(v) for k, v in obj.items()}
    if isinstance(obj, list):
        return [_to_cpu(v) for v in obj]
    if isinstance(obj, tuple):
        return tuple(_to_cpu(v) for v in obj)
    if hasattr(obj, "__dataclass_fields__"):
        cls = type(obj)
        kwargs = {f: _to_cpu(getattr(obj, f)) for f in obj.__dataclass_fields__}
        return cls(**kwargs)
    if hasattr(obj, "__dict__") and not isinstance(obj, type):
        # Lightweight plain-object container (e.g. OwnerData / Flip)
        cls = type(obj)
        inst = cls.__new__(cls)
        for k, v in obj.__dict__.items():
            setattr(inst, k, _to_cpu(v))
        return inst
    return obj


def _to_device(obj: Any, device: torch.device) -> Any:
    if torch.is_tensor(obj):
        return obj.to(device).clone()
    if isinstance(obj, dict):
        return {k: _to_device(v, device) for k, v in obj.items()}
    if isinstance(obj, list):
        return [_to_device(v, device) for v in obj]
    if isinstance(obj, tuple):
        return tuple(_to_device(v, device) for v in obj)
    if hasattr(obj, "__dataclass_fields__"):
        cls = type(obj)
        kwargs = {f: _to_device(getattr(obj, f), device) for f in obj.__dataclass_fields__}
        return cls(**kwargs)
    if hasattr(obj, "__dict__") and not isinstance(obj, type):
        cls = type(obj)
        inst = cls.__new__(cls)
        for k, v in obj.__dict__.items():
            setattr(inst, k, _to_device(v, device))
        return inst
    return obj


def _hash_tensor_into(hasher: "hashlib._Hash", label: str, t: Optional[torch.Tensor]) -> None:
    hasher.update(label.encode("utf-8"))
    if t is None:
        hasher.update(b":NONE;")
        return
    tc = t.detach().cpu().contiguous()
    meta = f":{tc.dtype}:{tuple(tc.shape)}:"
    hasher.update(meta.encode("utf-8"))
    if tc.numel() > 0:
        raw_bytes = tc.reshape(-1).view(torch.uint8).numpy().tobytes() if tc.dtype == torch.bfloat16 else tc.numpy().tobytes()
        hasher.update(raw_bytes)
    hasher.update(b";")


def _hash_obj_into(hasher: "hashlib._Hash", label: str, obj: Any, _seen: Optional[set] = None) -> None:
    if torch.is_tensor(obj):
        _hash_tensor_into(hasher, label, obj)
    elif obj is None or isinstance(obj, (bool, int, float, str)):
        hasher.update(f"{label}={obj!r};".encode("utf-8"))
    elif isinstance(obj, dict):
        oid = id(obj)
        seen = _seen if _seen is not None else set()
        if oid in seen:
            hasher.update(f"{label}=<CYCLE_DICT>;".encode("utf-8"))
            return
        seen.add(oid)
        try:
            hasher.update(f"{label}{{".encode("utf-8"))
            for k_item in sorted(obj.keys(), key=lambda x: str(x)):
                _hash_obj_into(hasher, str(k_item), obj[k_item], seen)
            hasher.update(b"};")
        finally:
            seen.discard(oid)
    elif isinstance(obj, (list, tuple)):
        oid = id(obj)
        seen = _seen if _seen is not None else set()
        if oid in seen:
            hasher.update(f"{label}=<CYCLE_SEQ>;".encode("utf-8"))
            return
        seen.add(oid)
        try:
            hasher.update(f"{label}[".encode("utf-8"))
            for idx_i, elem in enumerate(obj):
                _hash_obj_into(hasher, str(idx_i), elem, seen)
            hasher.update(b"];")
        finally:
            seen.discard(oid)
    elif isinstance(obj, (bytes, bytearray)):
        hasher.update(f"{label}=BYTES:{len(obj)}:".encode("utf-8"))
        hasher.update(bytes(obj))
        hasher.update(b";")
    elif isinstance(obj, (set, frozenset)):
        hasher.update(f"{label}=SET[".encode("utf-8"))
        for elem in sorted(obj, key=lambda x: repr(x)):
            _hash_obj_into(hasher, "e", elem, _seen)
        hasher.update(b"];")
    elif isinstance(obj, os.PathLike):
        hasher.update(f"{label}=PATH:{os.fspath(obj)!r};".encode("utf-8"))
    elif isinstance(obj, enum.Enum):
        hasher.update(f"{label}=ENUM:{type(obj).__qualname__}:{obj.name}:".encode("utf-8"))
        _hash_obj_into(hasher, "v", obj.value, _seen)
    elif dataclasses.is_dataclass(obj) and not isinstance(obj, type):
        oid = id(obj)
        seen = _seen if _seen is not None else set()
        if oid in seen:
            hasher.update(f"{label}=<CYCLE_DC>;".encode("utf-8"))
            return
        seen.add(oid)
        try:
            hasher.update(f"{label}=DC:{type(obj).__qualname__}{{".encode("utf-8"))
            for fld in dataclasses.fields(obj):
                _hash_obj_into(hasher, fld.name, getattr(obj, fld.name), seen)
            hasher.update(b"};")
        finally:
            seen.discard(oid)
    elif hasattr(obj, "__dict__") and not isinstance(obj, type):
        oid = id(obj)
        seen = _seen if _seen is not None else set()
        if oid in seen:
            hasher.update(f"{label}=<CYCLE_OBJ>;".encode("utf-8"))
            return
        seen.add(oid)
        try:
            hasher.update(f"{label}=OBJ:{type(obj).__qualname__}{{".encode("utf-8"))
            for k_item in sorted(vars(obj).keys()):
                _hash_obj_into(hasher, k_item, vars(obj)[k_item], seen)
            hasher.update(b"};")
        finally:
            seen.discard(oid)
    else:
        raise TypeError(f"Unsupported object type for deterministic stage cache hashing at {label!r}: {type(obj).__name__}")


def _hash_file_into(hasher: "hashlib._Hash", path: str, *, require_exists: bool = False) -> None:
    ap = os.path.abspath(path)
    hasher.update(ap.encode("utf-8"))
    if not os.path.isfile(ap):
        if require_exists:
            raise FileNotFoundError(f"Required file for stage cache hash not found: {ap}")
        hasher.update(b":MISSING;")
        return
    st = os.stat(ap)
    hasher.update(f":{st.st_size}:{st.st_mtime_ns}:".encode("utf-8"))
    if st.st_size <= _SMALL_FILE_FULL_HASH_LIMIT:
        with open(ap, "rb") as fh:
            hasher.update(fh.read())
    else:
        with open(ap, "rb") as fh:
            for probe_off in (0, max(0, st.st_size // 2 - _SLICE_SAMPLE_BYTES // 2), max(0, st.st_size - _SLICE_SAMPLE_BYTES)):
                fh.seek(probe_off)
                hasher.update(fh.read(_SLICE_SAMPLE_BYTES))
    hasher.update(b";")


def _hash_video_slices_into(hasher: "hashlib._Hash", video_desc: Dict[str, Any]) -> None:
    vpath = os.path.abspath(str(video_desc.get("path", "")))
    hasher.update(b"VIDEO:")
    hasher.update(vpath.encode("utf-8"))
    if not os.path.isfile(vpath):
        hasher.update(b":MISSING;")
        return
    st = os.stat(vpath)
    hasher.update(f":{st.st_size}:{st.st_mtime_ns}:".encode("utf-8"))
    slices = video_desc.get("slices", [])
    with open(vpath, "rb") as fh:
        for f_abs, off, nbytes in slices:
            hasher.update(f"[{f_abs},{off},{nbytes}:".encode("utf-8"))
            if nbytes <= 3 * _SLICE_SAMPLE_BYTES:
                fh.seek(off)
                hasher.update(fh.read(nbytes))
            else:
                for probe_off in (off, off + nbytes // 2 - _SLICE_SAMPLE_BYTES // 2, off + nbytes - _SLICE_SAMPLE_BYTES):
                    fh.seek(max(0, probe_off))
                    hasher.update(fh.read(_SLICE_SAMPLE_BYTES))
            hasher.update(b"]")
    hasher.update(b";")


def _hash_callable_into(hasher: "hashlib._Hash", name: str, fn: Optional[Callable[..., Any]]) -> None:
    hasher.update(f"HOOK:{name}:".encode("utf-8"))
    if fn is None:
        hasher.update(b"NONE;")
        return
    hasher.update(f"{getattr(fn, '__module__', '')}.{getattr(fn, '__qualname__', '')}:".encode("utf-8"))
    code = getattr(fn, "__code__", None)
    if code is not None:
        hasher.update(code.co_code)
        hasher.update(repr(code.co_consts).encode("utf-8"))
        hasher.update(repr(code.co_names).encode("utf-8"))
    closure = getattr(fn, "__closure__", None)
    if closure:
        for idx_c, cell in enumerate(closure):
            try:
                val = cell.cell_contents
            except ValueError:
                hasher.update(f"c{idx_c}:EMPTY;".encode("utf-8"))
                continue
            if val is None or torch.is_tensor(val) or isinstance(val, (bool, int, float, str, list, tuple, dict)):
                _hash_obj_into(hasher, f"c{idx_c}", val)
            elif callable(val):
                _hash_callable_into(hasher, f"c{idx_c}", val)
            else:
                hasher.update(f"c{idx_c}:{type(val).__qualname__}:{repr(val)};".encode("utf-8"))
    hasher.update(b";")


def _opt2_scene_frame_indices(v_lo: int, v_hi: int) -> Tuple[int, ...]:
    if v_lo > v_hi:
        return ()
    idxs = list(range(v_lo, v_hi + 1))
    if len(idxs) > 12:
        step = max(1, (len(idxs) - 1) // 11)
        fwd = idxs[::step]
        if fwd[-1] != v_hi:
            fwd.append(v_hi)
        rev = [v_lo + v_hi - x for x in fwd]
        return tuple(sorted(set(fwd) | set(rev)))
    return tuple(idxs)


def fingerprint_source_inputs(
    source: Any,
    pair_k: int,
    step: int,
    switches: Dict[str, Any],
) -> Dict[int, str]:
    """Compute cumulative per-station input-data fingerprints `{1: h1, ..., 7: h7}` for `source`.

    Guarantees:
      - Station 1 fingerprint depends ONLY on source bounds & ID (zero dependence on Station 2+ switches or pixels).
      - Station 2 fingerprint adds raw motion fields, matcher trust, camera pairs, repaired motion/thing labels
        (when `motion_source == "repaired"`), and the exact base film frame union `[k-2..k+2]` clipped to `[v_lo, v_hi]`
        reachable by BOTH `BoundedViewSource` (`s <= 0.5`) and `MirroredSource` (`s > 0.5`, e.g. `fr_(k+3) -> base(k-2)`).
      - Station 3 fingerprint adds stored owner maps across `[k-2..k+2]` (clipped to `[v_lo, v_hi]`) for active
        `opt4_active`/`opt4_scale`, PLUS any transitive frames/pairs (`[fi-3..fi+3]`) read by on-the-fly owner-map
        computation (`_build_owner_map_for_frame` with `carry=1`) whenever a stored owner map is absent.
      - Stations 4..7 inherit Station 3's cumulative input fingerprint.
    """
    base = getattr(source, "base", source)
    v_lo = base.lo if step < 3 else pair_k
    v_hi = min(base.hi, pair_k + 2 if step == 1 else pair_k + 1)
    # Exact transitive union of base frames & pairs reachable by Station 2 + Station 3 (`_get_r0`, `_get_pre`,
    # `fr_(fi+2)`) across BOTH BoundedViewSource (`s <= 0.5`) and MirroredSource (`s > 0.5`):
    # In MirroredSource, eff_i in [k-2..k+3] maps via `2*k + 1 - eff_i` to base [k-2..k+3] ∩ [v_lo, v_hi],
    # and since `v_hi <= k + 2`, the direct reachable base frame set is `[k-2, k-1, k, k+1, k+2] ∩ [v_lo, v_hi]`.
    frame_indices = tuple(fi for fi in range(pair_k - 2, pair_k + 3) if v_lo <= fi <= v_hi)
    pair_indices = tuple(pi for pi in range(pair_k - 3, pair_k + 4) if v_lo <= pi and pi + 1 <= v_hi)

    h1_obj = hashlib.blake2b(digest_size=16)
    h1_obj.update(f"s1:{getattr(base, 'source_id', '')}:{base.lo}:{base.hi}:{frame_indices}:{pair_indices};".encode("utf-8"))
    fp1 = h1_obj.hexdigest()

    # File-backed fast path (RaceCutoutSource / FilmPlaceSource)
    if hasattr(base, "input_files_for_stage"):
        fps: Dict[int, str] = {1: fp1}
        opt4_active_fb = bool(switches.get("opt4_unsure_no_vote", False))
        desc2 = base.input_files_for_stage(2, frame_indices, pair_indices, switches)
        h2_fb = hashlib.blake2b(digest_size=16)
        h2_fb.update(fp1.encode("utf-8"))
        for fp_path in desc2.get("files", []):
            _hash_file_into(h2_fb, fp_path)
        if "video" in desc2 and desc2["video"] is not None:
            _hash_video_slices_into(h2_fb, desc2["video"])
        fps[2] = h2_fb.hexdigest()

        desc3 = base.input_files_for_stage(3, frame_indices, pair_indices, switches)
        h3_fb = hashlib.blake2b(digest_size=16)
        h3_fb.update(fps[2].encode("utf-8"))
        for fp_path in desc3.get("files", []):
            _hash_file_into(h3_fb, fp_path)
        if "video" in desc3 and desc3["video"] is not None:
            _hash_video_slices_into(h3_fb, desc3["video"])
        # If any direct frame lacks a stored `.pt` owner map (or opt4 is active), on-the-fly owner computation
        # (`carry=1`) transitively reads frames/pairs up to `fi - 3` (`pair_k - 5`): hash them into Stage 3.
        st3_only_files = set(desc3.get("files", [])) - set(desc2.get("files", []))
        hashed_frames_st3 = set(frame_indices)
        if opt4_active_fb or len(st3_only_files) < len(frame_indices):
            trans_frames = tuple(fi for fi in range(pair_k - 5, pair_k + 3) if v_lo <= fi <= v_hi)
            trans_pairs = tuple(pi for pi in range(pair_k - 5, pair_k + 3) if v_lo <= pi and pi + 1 <= v_hi)
            extra_f = tuple(fi for fi in trans_frames if fi not in frame_indices)
            extra_p = tuple(pi for pi in trans_pairs if pi not in pair_indices)
            hashed_frames_st3 |= set(extra_f)
            if extra_f or extra_p:
                desc_tr = base.input_files_for_stage(2, extra_f, extra_p, switches)
                for fp_path in desc_tr.get("files", []):
                    _hash_file_into(h3_fb, fp_path)
                if "video" in desc_tr and desc_tr["video"] is not None:
                    _hash_video_slices_into(h3_fb, desc_tr["video"])
        if bool(switches.get("face_whole", False)):
            from stations.focus_face_hook import resolve_face_mask_path

            h3_fb.update(b":face_masks:")
            for fi in frame_indices:
                fm_p, _ = resolve_face_mask_path(base, fi)
                if fm_p is not None:
                    _hash_file_into(h3_fb, fm_p)
                else:
                    h3_fb.update(f"fm_{fi}:NONE;".encode("utf-8"))
        fps[3] = h3_fb.hexdigest()
        fps[4] = fps[5] = fps[6] = fps[3]
        if bool(switches.get("opt2_black_bar", False)):
            opt2_extra = tuple(fi for fi in _opt2_scene_frame_indices(v_lo, v_hi) if fi not in hashed_frames_st3)
            h7_fb = hashlib.blake2b(digest_size=16)
            h7_fb.update(fps[3].encode("utf-8"))
            h7_fb.update(b":opt2:")
            if opt2_extra:
                desc_opt2 = base.input_files_for_stage(2, opt2_extra, (), switches)
                if "video" in desc_opt2 and desc_opt2["video"] is not None:
                    _hash_video_slices_into(h7_fb, desc_opt2["video"])
            fps[7] = h7_fb.hexdigest()
        else:
            fps[7] = fps[3]
        return fps

    # In-memory / synthetic FrameSource path: hash exact tensor bytes read by Stations 2 & 3!
    opt4_active = bool(switches.get("opt4_unsure_no_vote", False))
    opt4_scale = float(switches.get("opt4_scale", 1.0))
    motion_source = str(switches.get("motion_source", "raw"))

    h2 = hashlib.blake2b(digest_size=16)
    h2.update(fp1.encode("utf-8"))
    h_shape: Tuple[int, int] = (0, 0)
    for fi in frame_indices:
        Y_f, U_f, _ = base.frame(fi)
        h_shape = (int(U_f.shape[-2]), int(U_f.shape[-1]))
        _hash_tensor_into(h2, f"frY_{fi}", Y_f)
        _hash_tensor_into(h2, f"frU_{fi}", U_f)
    hc, wc = max(1, h_shape[0] // 4), max(1, h_shape[1] // 4)
    cpu_dev = torch.device("cpu")
    for pi in pair_indices:
        raw_p = base.raw_motion(pi, opt4_unsure_no_vote=opt4_active)
        _hash_obj_into(h2, f"raw_{pi}", raw_p)
        if opt4_active:
            raw_std = base.raw_motion(pi, opt4_unsure_no_vote=False)
            _hash_obj_into(h2, f"raw_std_{pi}", raw_std)
        tr_p = base.matcher_trust(pi)
        _hash_obj_into(h2, f"trust_{pi}", tr_p)
        cam_p = base.camera_pair(pi, hc, wc, cpu_dev)
        _hash_obj_into(h2, f"cam_{pi}", cam_p)
        if motion_source == "repaired":
            rep_p = base.stored_repaired_motion(pi)
            _hash_obj_into(h2, f"rep_{pi}", rep_p)
    if motion_source == "repaired":
        for fi in frame_indices:
            lbl_f = base.stored_thing_labels(fi)
            _hash_obj_into(h2, f"tlbl_{fi}", lbl_f)
    fp2 = h2.hexdigest()

    h3 = hashlib.blake2b(digest_size=16)
    h3.update(fp2.encode("utf-8"))
    missing_om_frames: List[int] = []
    for fi in frame_indices:
        om_f = base.stored_owner_map(fi, opt4_active=opt4_active, opt4_scale=opt4_scale)
        _hash_obj_into(h3, f"om_{fi}", om_f)
        if om_f is None:
            missing_om_frames.append(fi)
    # Transitive on-the-fly owner-map reachability: `_build_owner_map_for_frame(fi)` with `carry=1`
    # invokes `_frame_raw(fi +- 2)`, reading `frame(fi +- 3)` and pairs `[fi-3..fi+2]` clipped to `[v_lo, v_hi]`.
    hashed_frames_st3 = set(frame_indices)
    if missing_om_frames:
        direct_f_set = set(frame_indices)
        direct_p_set = set(pair_indices)
        extra_frames = sorted(
            {
                f_tr
                for fi in missing_om_frames
                for f_tr in range(fi - 3, fi + 4)
                if v_lo <= f_tr <= v_hi and f_tr not in direct_f_set
            }
        )
        hashed_frames_st3 |= set(extra_frames)
        extra_pairs = sorted(
            {
                p_tr
                for fi in missing_om_frames
                for p_tr in range(fi - 3, fi + 3)
                if v_lo <= p_tr and p_tr + 1 <= v_hi and p_tr not in direct_p_set
            }
        )
        for fi in extra_frames:
            Y_f, U_f, _ = base.frame(fi)
            _hash_tensor_into(h3, f"tr_frY_{fi}", Y_f)
            _hash_tensor_into(h3, f"tr_frU_{fi}", U_f)
        for pi in extra_pairs:
            raw_p = base.raw_motion(pi, opt4_unsure_no_vote=opt4_active)
            _hash_obj_into(h3, f"tr_raw_{pi}", raw_p)
            if opt4_active:
                raw_std = base.raw_motion(pi, opt4_unsure_no_vote=False)
                _hash_obj_into(h3, f"tr_raw_std_{pi}", raw_std)
            tr_p = base.matcher_trust(pi)
            _hash_obj_into(h3, f"tr_trust_{pi}", tr_p)
            cam_p = base.camera_pair(pi, hc, wc, cpu_dev)
            _hash_obj_into(h3, f"tr_cam_{pi}", cam_p)
    if bool(switches.get("face_whole", False)) and hasattr(base, "face_mask") and callable(base.face_mask):
        h3.update(b":face_masks_mem:")
        for fi in frame_indices:
            _hash_obj_into(h3, f"fm_{fi}", base.face_mask(fi))
    fp3 = h3.hexdigest()

    if bool(switches.get("opt2_black_bar", False)):
        opt2_extra = tuple(fi for fi in _opt2_scene_frame_indices(v_lo, v_hi) if fi not in hashed_frames_st3)
        h7 = hashlib.blake2b(digest_size=16)
        h7.update(fp3.encode("utf-8"))
        h7.update(b":opt2:")
        for fi in opt2_extra:
            Y_f, U_f, _ = base.frame(fi)
            _hash_tensor_into(h7, f"opt2_frY_{fi}", Y_f)
            _hash_tensor_into(h7, f"opt2_frU_{fi}", U_f)
        fp7 = h7.hexdigest()
    else:
        fp7 = fp3

    return {1: fp1, 2: fp2, 3: fp3, 4: fp3, 5: fp3, 6: fp3, 7: fp7}


class StageCache:
    """Two-tier (bounded CPU RAM + bounded disk) stage cache keyed by stations 1..k, code, inputs, & runtime."""

    def __init__(
        self,
        registry: SettingsRegistry,
        cache_dir: Optional[str] = None,
        enable_disk: bool = True,
        max_mem_entries: int = 10,
        disk_stages: Tuple[int, ...] = (1, 2, 3, 4, 5),
        max_disk_bytes: Optional[int] = 4 * 1024 * 1024 * 1024,
        code_root: Optional[str] = None,
    ):
        self.registry = registry
        self.cache_dir = cache_dir
        self.enable_disk = bool(enable_disk and cache_dir)
        self.max_mem_entries = max(7, int(max_mem_entries))
        self.disk_stages = frozenset(int(s) for s in disk_stages)
        self.max_disk_bytes = None if max_disk_bytes is None else int(max_disk_bytes)
        self.code_root = os.path.abspath(code_root) if code_root is not None else os.path.dirname(os.path.abspath(__file__))
        self._mem: "OrderedDict[Tuple[str, int, str], Any]" = OrderedDict()
        self.stats = {"mem_hits": 0, "disk_hits": 0, "misses": 0, "stores": 0, "disk_evictions": 0, "disk_prune_errors": 0}
        if self.enable_disk:
            os.makedirs(self.cache_dir, exist_ok=True)

    def code_hash_up_to_station(self, station: int, switches: Optional[Dict[str, Any]] = None) -> str:
        """Hash actual source code bytes of shared base modules + stations `1..station` + active hooks/ext modules."""
        st = int(station)
        sw = switches or {}
        h = hashlib.sha256()
        h.update(f"code_v{_CACHE_FORMAT_VERSION}:st={st};".encode("utf-8"))

        rel_files: List[str] = list(SHARED_CODE_FILES)
        for s_idx in range(1, st + 1):
            rel_files.extend(STATION_CODE_FILES.get(s_idx, ()))

        for rel in rel_files:
            fp = os.path.join(self.code_root, rel)
            h.update(rel.replace("\\", "/").encode("utf-8"))
            if os.path.isfile(fp):
                with open(fp, "rb") as fh:
                    h.update(b":")
                    h.update(fh.read())
            else:
                h.update(b":MISSING")
            h.update(b";")

        # Include external option / repaired reference code files strictly when enabled at or before `st`
        # Fail loudly on missing files or import/I/O errors (never swallow exceptions!)
        import ext_modules

        use_6b = bool(sw.get("opt6b_piece_checks", False))
        use_6n = bool(sw.get("opt6n_borrow", False))
        use_6f = bool(sw.get("opt6f_fold_rule", False))
        use_bend = bool(sw.get("bend_smooth", False))
        use_6b_or_6n = use_6b or use_6n

        need_opt6b_hook = (st >= 3 and (use_6b_or_6n or use_6f)) or (st >= 4 and use_bend)
        if need_opt6b_hook:
            _hash_file_into(h, os.path.join(self.code_root, "stations", "opt6b_hook.py"), require_exists=True)
        # Station 3 hooks in opt6b_hook.py invoke helpers from Station 4 (6b/6n) and Station 5 (6b/6n/6f):
        # hash those files into earlier stations when active so edits never leave stale Station 3/4 caches,
        # while keeping all-OFF (L12 / BEST / F) hashes 100% unchanged.
        if st >= 3 and use_6b_or_6n and st < 4:
            _hash_file_into(h, os.path.join(self.code_root, "stations", "station4_thing_motion.py"), require_exists=True)
        if st >= 3 and (use_6b_or_6n or use_6f) and st < 5:
            _hash_file_into(h, os.path.join(self.code_root, "stations", "station5_background.py"), require_exists=True)

        ext_paths: List[str] = []
        if st >= 2 and str(sw.get("motion_source", "raw")) == "repaired":
            ext_paths.extend(
                [
                    os.path.join(ext_modules.FROZEN_M_DIR, "plug.py"),
                    os.path.join(ext_modules.FROZEN_M_DIR, "rep_M.py"),
                ]
            )
        if st >= 2 and bool(sw.get("opt4_unsure_no_vote", False)):
            ext_paths.append(os.path.join(ext_modules.SETL_V5C_DIR, "opt4_unsure.py"))
        if st >= 3 and bool(sw.get("opt3_water_alone", False)):
            ext_paths.append(os.path.join(ext_modules.SETL_V5C_DIR, "opt3_water.py"))
        need_opt1_dep = False
        if st >= 3 and use_6b_or_6n:
            ext_paths.append(os.path.join(self.code_root, "stations", "opt6b_referee.py"))
            need_opt1_dep = True
        if (st >= 3 and use_6f) or (st >= 4 and use_bend):
            ext_paths.append(ext_modules.opt6_fold_module_path())
            need_opt1_dep = True
        use_face_whole = bool(sw.get("face_whole", False))
        use_edge_blur = bool(sw.get("edge_blur_order", False))
        use_sharp_px = bool(sw.get("sharp_pixel", False))
        if st >= 3 and (use_face_whole or use_edge_blur or use_sharp_px):
            ext_paths.append(os.path.join(self.code_root, "stations", "focus_face_hook.py"))
            if use_face_whole:
                ext_paths.append(os.path.join(self.code_root, "stations", "fast_obj_switches.py"))
            if use_edge_blur or use_sharp_px:
                ext_paths.append(os.path.join(self.code_root, "stations", "blur_width.py"))
                ext_paths.append(os.path.join(self.code_root, "stations", "focus_edge_switches.py"))
        if st >= 6 and bool(sw.get("opt3_water_alone", False)) and not bool(sw.get("opt3_hold", False)):
            for fp_name in ("field.py", "cam.py", "wall.py", "plain.py"):
                ext_paths.append(os.path.join(ext_modules.FROZEN_PLAIN_DIR, fp_name))
        if st >= 6 and bool(sw.get("opt5_rim_limits", False)):
            ext_paths.append(ext_modules.opt5_module_path())
        if st >= 7 and bool(sw.get("opt2_black_bar", False)):
            ext_paths.append(os.path.join(ext_modules.SETL_V5C_DIR, "opt2_bar.py"))
        if (st >= 7 and bool(sw.get("opt1_check_marks", False))) or need_opt1_dep:
            ext_paths.append(os.path.join(ext_modules.SETL_V5C_DIR, "opt1_checks.py"))
        for ep in ext_paths:
            _hash_file_into(h, ep, require_exists=True)

        # Include dynamically registered Station 3 / Station 4 hook code when active.
        # Autoload strictly when an active hook switch is True so Run #1 (cold process) and Run #2
        # hash the exact same hook callables while all-OFF (L12 / BEST / F) stays 100% unloaded.
        if st >= 3:
            active_h3 = [hn for hn in ("opt6b_piece_checks", "opt6n_borrow", "opt6f_fold_rule") if bool(sw.get(hn, False))]
            if active_h3:
                import stations.station3_things_order as _st3_mod

                _st3_mod._try_autoload_opt6b_hook()
                for hn in active_h3:
                    _hash_callable_into(h, f"s3_{hn}", _st3_mod.STATION3_HOOKS.get(hn))
        if st >= 4:
            active_h4 = [
                hn
                for hn in ("opt6b_piece_checks", "opt6n_borrow", "opt6f_fold_rule", "bend_smooth")
                if bool(sw.get(hn, False))
            ]
            if active_h4:
                import stations.station4_thing_motion as _st4_mod

                _st4_mod._try_autoload_station4_hooks()
                for hn in active_h4:
                    _hash_callable_into(h, f"s4_{hn}", _st4_mod.STATION4_HOOKS.get(hn))

        return h.hexdigest()[:24]

    def _full_stage_hash(
        self,
        case_key: str,
        station: int,
        switches: Dict[str, Any],
        engine: str = "dj_base",
        runtime_key: Optional[Dict[str, Any]] = None,
        input_key: Optional[Any] = None,
        code_hash: Optional[str] = None,
    ) -> str:
        sw_prefix = self.registry.switches_up_to_station(switches, station)
        c_hash = code_hash if code_hash is not None else self.code_hash_up_to_station(station, sw_prefix)
        payload = {
            "v": _CACHE_FORMAT_VERSION,
            "case": str(case_key),
            "engine": str(engine),
            "station": int(station),
            "code_hash": str(c_hash),
            "input_key": input_key if input_key is not None else "",
            "runtime": runtime_key or {},
            "switches": sw_prefix,
        }
        blob = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
        return hashlib.sha256(blob).hexdigest()

    def stage_hash(
        self,
        case_key: str,
        station: int,
        switches: Dict[str, Any],
        engine: str = "dj_base",
        runtime_key: Optional[Dict[str, Any]] = None,
        input_key: Optional[Any] = None,
        code_hash: Optional[str] = None,
    ) -> str:
        return self._full_stage_hash(
            case_key,
            station,
            switches,
            engine=engine,
            runtime_key=runtime_key,
            input_key=input_key,
            code_hash=code_hash,
        )[:20]

    def _disk_path(self, case_key: str, station: int, h: str) -> str:
        safe_case = "".join(c if (c.isalnum() or c in "-_.") else "_" for c in str(case_key))
        st_dir = os.path.join(self.cache_dir, f"st{station}")
        os.makedirs(st_dir, exist_ok=True)
        return os.path.join(st_dir, f"{safe_case}_{h}.pt")

    def _prune_disk_if_needed(self, keep_path: str) -> None:
        if not self.enable_disk or self.max_disk_bytes is None or self.cache_dir is None:
            return
        entries = []
        total = 0
        for root, _, files in os.walk(self.cache_dir):
            for fn in files:
                if not fn.endswith(".pt"):
                    continue
                fp = os.path.join(root, fn)
                try:
                    st = os.stat(fp)
                    total += st.st_size
                    entries.append((st.st_mtime, st.st_size, fp))
                except FileNotFoundError:
                    continue
                except OSError as exc:
                    self.stats["disk_prune_errors"] += 1
                    warnings.warn(f"StageCache prune stat failed for {fp!r}: {exc}", RuntimeWarning, stacklevel=2)
                    continue
        if total <= self.max_disk_bytes:
            return
        entries.sort(key=lambda t: t[0])
        for _mtime, sz, fp in entries:
            if total <= self.max_disk_bytes:
                break
            if os.path.abspath(fp) == os.path.abspath(keep_path):
                continue
            try:
                os.remove(fp)
                total -= sz
                self.stats["disk_evictions"] += 1
            except FileNotFoundError:
                continue
            except OSError as exc:
                self.stats["disk_prune_errors"] += 1
                warnings.warn(f"StageCache prune remove failed for {fp!r}: {exc}", RuntimeWarning, stacklevel=2)
                continue

    def get(
        self,
        case_key: str,
        station: int,
        switches: Dict[str, Any],
        device: torch.device,
        engine: str = "dj_base",
        runtime_key: Optional[Dict[str, Any]] = None,
        input_key: Optional[Any] = None,
        code_hash: Optional[str] = None,
    ) -> Optional[Any]:
        full_h = self._full_stage_hash(
            case_key,
            station,
            switches,
            engine=engine,
            runtime_key=runtime_key,
            input_key=input_key,
            code_hash=code_hash,
        )
        short_h = full_h[:20]
        mkey = (str(case_key), int(station), full_h)
        if mkey in self._mem:
            val = self._mem.pop(mkey)
            self._mem[mkey] = val
            self.stats["mem_hits"] += 1
            return _to_device(val, device)
        if self.enable_disk and int(station) in self.disk_stages:
            p = self._disk_path(case_key, station, short_h)
            if os.path.isfile(p):
                try:
                    raw_loaded = torch.load(p, map_location="cpu", weights_only=False)
                except (EOFError, OSError, RuntimeError, pickle.UnpicklingError, ValueError) as exc:
                    warnings.warn(f"Stage cache load failed for {p!r}; treating as miss: {exc}", RuntimeWarning)
                    raw_loaded = None
                if (
                    isinstance(raw_loaded, dict)
                    and raw_loaded.get("_dj_cache_v") == _CACHE_FORMAT_VERSION
                    and raw_loaded.get("full_hash") == full_h
                ):
                    val = raw_loaded["value"]
                    self._put_mem(mkey, val)
                    self.stats["disk_hits"] += 1
                    return _to_device(val, device)
        self.stats["misses"] += 1
        return None

    def put(
        self,
        case_key: str,
        station: int,
        switches: Dict[str, Any],
        value: Any,
        engine: str = "dj_base",
        runtime_key: Optional[Dict[str, Any]] = None,
        input_key: Optional[Any] = None,
        code_hash: Optional[str] = None,
    ) -> str:
        full_h = self._full_stage_hash(
            case_key,
            station,
            switches,
            engine=engine,
            runtime_key=runtime_key,
            input_key=input_key,
            code_hash=code_hash,
        )
        short_h = full_h[:20]
        mkey = (str(case_key), int(station), full_h)
        cpu_val = _to_cpu(value)
        self._put_mem(mkey, cpu_val)
        if self.enable_disk and int(station) in self.disk_stages:
            p = self._disk_path(case_key, station, short_h)
            tmp = f"{p}.{os.getpid()}.{threading.get_ident()}.tmp"
            envelope = {"_dj_cache_v": _CACHE_FORMAT_VERSION, "full_hash": full_h, "value": cpu_val}
            try:
                torch.save(envelope, tmp)
                os.replace(tmp, p)
            except BaseException:
                try:
                    os.remove(tmp)
                except OSError:
                    pass
                raise
            self._prune_disk_if_needed(p)
        self.stats["stores"] += 1
        return short_h

    def _put_mem(self, mkey: Tuple[str, int, str], cpu_val: Any) -> None:
        if mkey in self._mem:
            self._mem.pop(mkey)
        self._mem[mkey] = cpu_val
        while len(self._mem) > self.max_mem_entries:
            self._mem.popitem(last=False)

    def clear_memory(self) -> None:
        self._mem.clear()
