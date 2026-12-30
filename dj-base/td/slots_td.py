"""slots_td.py: Entry #20/#37/#38 — 8 component slots (contracts, switches, registry, min-combine, EmptySlotError).

HARD DISCIPLINE (CLAUDE-CHANGES.md #20, #21, #37, #38):
  - Fixed slot order (`SLOT_ORDER`):
      1. `chooser`     (T1): `nearest` (filled), `engine` (empty), `best` (empty)
      2. `carry`       (T1/T3): `none` (filled), `picture` (empty), `address` (empty)
      3. `band_max`    (T3): `{H, M, L}` in `[0.0, 1.0]` (filled: plain limit; `1/1/1` = 0.0 ULP)
      4. `motion_dial` (T5): `none` (filled), `certainty` / `object_speed` (thing speed relative to camera & its size) / `engine_speed` (all empty); `certainty` and `object_speed` may BOTH be on (`certainty+object_speed`) — combined strictly by `min` (Change #21)
      5. `protect`     (T5): `protect_face`, `protect_darkness`, `protect_focus`, `protect_flat`,
                             `protect_edge` (all default `False`, all empty; `TdV2Protection.h` form;
                             multiple active limits combine strictly by elementwise `min`)
      6. `chroma`      (T5): `none` (filled), `with_luma` / `own` / `keyframe` (empty; Entry #37,
                             operates strictly on coded colour grid BEFORE enlargement:
                             undo -> TD colour -> enlarge once -> rest, independent of luma grain re-attachment)
      7. `pulse`       (T5): `none` (filled), `product` / `product_after_deband` (empty; Entry #38,
                             strictly on clean luma picture BEFORE present frame's own grain goes back)
      8. `after`       (behind T4's clean picture, BEFORE present frame's own grain goes back):
                             `none` (filled), `deband` (empty: VP-V `VpDebander.h`, Change #19)
  - ZERO heuristic rules, ZERO invented numbers, ZERO ported protection/chooser/debander rules live here!
  - Every slot defaults OFF. OFF or empty-off = `0.0 ULP` bit-exact identical to no-slot baseline.
  - Switched ON while empty = raises `EmptySlotError` naming exact slot & value (NEVER a silent pass!).
"""
from __future__ import annotations

import contextlib
import hashlib
import math
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, Iterator, List, Mapping, Optional, Sequence, Tuple

import numpy as np
import torch

SLOT_ORDER: Tuple[str, ...] = (
    "chooser",
    "carry",
    "band_max",
    "motion_dial",
    "protect",
    "chroma",
    "pulse",
    "after",
)

PROTECT_FLAGS: Tuple[str, ...] = (
    "protect_face",
    "protect_darkness",
    "protect_focus",
    "protect_flat",
    "protect_edge",
)

BAND_MAX_KEYS: Tuple[str, str, str] = ("H", "M", "L")
BAND_MAX_DEFAULT: Dict[str, float] = {"H": 1.0, "M": 1.0, "L": 1.0}

MOTION_DIAL_COMBINABLE: Tuple[str, str] = ("certainty", "object_speed")
MOTION_DIAL_CHOICES: Tuple[str, ...] = (
    "none",
    "certainty",
    "object_speed",
    "certainty+object_speed",
    "engine_speed",
)

# Exact TdV2Protection.h HMode strictness ordering: smaller is stricter (none < one < blend)
H_MODE_ORDER: Dict[str, int] = {"none": 0, "one": 1, "blend": 2}
_H_MODE_BY_RANK: Dict[int, str] = {v: k for k, v in H_MODE_ORDER.items()}


class EmptySlotError(RuntimeError):
    """Raised visibly whenever a switched-on TD component slot has no registered implementation."""

    def __init__(self, slot: str, value: Any, detail: str = ""):
        self.slot = str(slot)
        self.value = value
        msg = (
            f"TD component slot {self.slot!r} was switched ON with empty value {value!r} "
            f"(no implementation registered yet; Owner Change #20 forbids silent pass-through)."
        )
        if detail:
            msg = f"{msg} {detail}"
        super().__init__(msg)


@dataclass(frozen=True)
class SlotSpec:
    name: str
    station_label: str
    station_index: int
    contract: str
    filled_values: Tuple[str, ...]
    empty_values: Tuple[str, ...]
    default_value: Any
    off_value: Any
    switch_names: Tuple[str, ...]


SLOT_SPECS: Dict[str, SlotSpec] = {
    "chooser": SlotSpec(
        name="chooser",
        station_label="T1",
        station_index=1,
        contract="candidates (8 back, 6 ahead, cut, queue) + quality per frame -> ordered donor list",
        filled_values=("nearest",),
        empty_values=("engine", "best"),
        default_value="nearest",
        off_value="nearest",
        switch_names=("chooser",),
    ),
    "carry": SlotSpec(
        name="carry",
        station_label="T1 / T3",
        station_index=1,
        contract="state of frame before -> one more source or list of addresses; reset at cuts; proven anew on each real frame",
        filled_values=("none",),
        empty_values=("picture", "address"),
        default_value="none",
        off_value="none",
        switch_names=("carry",),
    ),
    "band_max": SlotSpec(
        name="band_max",
        station_label="T3",
        station_index=3,
        contract="three figures in [0.0, 1.0] for (H, M, L) clamping each band's delta/weight scale (1/1/1 = 0.0 ULP)",
        filled_values=("plain_limit_0_to_1",),
        empty_values=(),
        default_value={"H": 1.0, "M": 1.0, "L": 1.0},
        off_value={"H": 1.0, "M": 1.0, "L": 1.0},
        switch_names=("band_max",),
    ),
    "motion_dial": SlotSpec(
        name="motion_dial",
        station_label="T5",
        station_index=5,
        contract="per place (possible motion error, thing speed relative to camera and its size, blur difference, vector spread) -> limit per band (H, M, L); certainty and object_speed may both be on (min wins)",
        filled_values=("none",),
        empty_values=("certainty", "object_speed", "engine_speed"),
        default_value="none",
        off_value="none",
        switch_names=("motion_dial",),
    ),
    "protect": SlotSpec(
        name="protect",
        station_label="T5",
        station_index=5,
        contract="per place (face, darkness, focus, flat, edge) -> limit per band (H, M, L) matching TdV2Protection.h; multiple active limits combine strictly by min",
        filled_values=(),
        empty_values=PROTECT_FLAGS,
        default_value=False,
        off_value=False,
        switch_names=PROTECT_FLAGS,
    ),
    "chroma": SlotSpec(
        name="chroma",
        station_label="T5 (coded colour grid: undo -> TD colour -> enlarge once -> rest)",
        station_index=5,
        contract=(
            "Entry #37 (prepared, default OFF): temporal detail on coded colour grid "
            "(undo -> TD colour -> enlarge once -> rest) using the same engine, motion, and shared "
            "fetch_frame_place (zero private search). Fails closed without multi-frame colour grain "
            "separation (GrainSplitVariantOwner.h:147, 372); unknown grid/siting -> 0.0 ULP untouched + visible diagnostic."
        ),
        filled_values=("none",),
        empty_values=("with_luma", "own", "keyframe"),
        default_value="none",
        off_value="none",
        switch_names=("chroma",),
    ),
    "pulse": SlotSpec(
        name="pulse",
        station_label="behind T4 clean picture, BEFORE present frame's own grain goes back",
        station_index=5,
        contract=(
            "Entry #38 (prepared, default OFF): keyframe detail-pulse suppressor (DetailPulse.h) on clean picture "
            "BEFORE present frame's own grain goes back. Cites PipelineSlots.h (Id::RepairDeband order 80, "
            "Id::RepairTextureRestore order 90) where DetailPulse.h runs after VpDebander today; "
            "'product' = (T4 clean -> pulse -> after -> grain), 'product_after_deband' = (T4 clean -> after -> pulse -> grain)."
        ),
        filled_values=("none",),
        empty_values=("product", "product_after_deband"),
        default_value="none",
        off_value="none",
        switch_names=("pulse",),
    ),
    "after": SlotSpec(
        name="after",
        station_label="behind T4 clean picture, BEFORE present frame's own grain goes back",
        station_index=5,
        contract="clean_picture -> clean_picture (strictly before present frame's own pre-separated grain is re-attached)",
        filled_values=("none",),
        empty_values=("deband",),
        default_value="none",
        off_value="none",
        switch_names=("after",),
    ),
}


# ==============================================================================
# Band Max Validation (Filled Slot #3)
# ==============================================================================
def validate_band_max(raw: Any) -> Dict[str, float]:
    """Validate and normalize `band_max` into `{'H': float, 'M': float, 'L': float}`, each strictly in [0.0, 1.0]."""
    if isinstance(raw, Mapping):
        keys = set(str(k) for k in raw.keys())
        if keys != {"H", "M", "L"}:
            raise ValueError(f"band_max mapping must have exact keys {{'H', 'M', 'L'}}, got {sorted(keys)}")
        items = {k: raw[k] for k in ("H", "M", "L")}
    elif isinstance(raw, (tuple, list)) and len(raw) == 3:
        items = {"H": raw[0], "M": raw[1], "L": raw[2]}
    elif isinstance(raw, str):
        s = raw.strip()
        if "/" in s:
            parts = [p.strip() for p in s.split("/")]
            if len(parts) != 3:
                raise ValueError(f"band_max slash string must have 3 values 'H/M/L', got {raw!r}")
            items = {"H": parts[0], "M": parts[1], "L": parts[2]}
        elif "=" in s:
            parsed: Dict[str, str] = {}
            for tok in s.replace(";", ",").split(","):
                tok = tok.strip()
                if not tok:
                    continue
                if "=" not in tok:
                    raise ValueError(f"Invalid band_max token {tok!r} in {raw!r}")
                bk, bv = tok.split("=", 1)
                parsed[bk.strip().upper()] = bv.strip()
            if set(parsed.keys()) != {"H", "M", "L"}:
                raise ValueError(f"band_max string must specify H, M, L; got {raw!r}")
            items = parsed
        else:
            raise ValueError(f"Unrecognized band_max format {raw!r}; expected dict {{H,M,L}}, 3-tuple, or 'H/M/L'")
    else:
        raise ValueError(f"Invalid band_max value {raw!r}; expected dict {{'H','M','L'}}, 3-tuple, or 'H/M/L'")

    out: Dict[str, float] = {}
    for bk in ("H", "M", "L"):
        v_raw = items[bk]
        if isinstance(v_raw, bool):
            raise ValueError(f"Boolean {v_raw!r} is not valid for band_max[{bk!r}]")
        try:
            v = float(v_raw)
        except (TypeError, ValueError) as exc:
            raise ValueError(f"Non-numeric band_max[{bk!r}]={v_raw!r}") from exc
        if not math.isfinite(v):
            raise ValueError(f"Non-finite band_max[{bk!r}]={v_raw!r} is not allowed")
        if v < 0.0 or v > 1.0:
            raise ValueError(f"band_max[{bk!r}]={v} out of valid range [0.0, 1.0]")
        out[bk] = v
    return out


def normalize_motion_dial_value(raw: Any) -> str:
    """Validate and canonicalize `motion_dial` value (Change #21).

    Accepts `"none"`, `"certainty"`, `"object_speed"`, `"engine_speed"`, `"certainty+object_speed"`,
    `"object_speed+certainty"`, or a list/tuple/set of modes (canonicalizing `{certainty, object_speed}`
    to `"certainty+object_speed"`). Rejects invalid modes or unsupported combinations with `ValueError`.
    """
    if isinstance(raw, (list, tuple, set)):
        tokens = [str(x).strip() for x in raw if str(x).strip()]
    elif isinstance(raw, str):
        s = raw.strip()
        if not s:
            raise ValueError("Empty string is not a valid motion_dial value")
        tokens = [p.strip() for p in s.split("+") if p.strip()]
    else:
        raise ValueError(f"Invalid motion_dial value {raw!r}; expected one of {MOTION_DIAL_CHOICES} or list/tuple")

    if not tokens:
        raise ValueError(f"Invalid motion_dial value {raw!r}")
    if len(tokens) == 1:
        tok = tokens[0]
        if tok not in ("none", "certainty", "object_speed", "engine_speed"):
            raise ValueError(f"Invalid value {tok!r} for motion_dial; choices={MOTION_DIAL_CHOICES}")
        return tok

    unique = set(tokens)
    if len(unique) != len(tokens):
        raise ValueError(f"Duplicate sub-mode in motion_dial={raw!r}")
    if unique == set(MOTION_DIAL_COMBINABLE):
        return "certainty+object_speed"
    raise ValueError(
        f"Unsupported motion_dial combination {raw!r}; only 'certainty' + 'object_speed' may be combined "
        f"(Change #21; valid choices={MOTION_DIAL_CHOICES})"
    )


def expand_motion_dial_modes(raw: Any) -> Tuple[str, ...]:
    """Expand canonical `motion_dial` switch into ordered active sub-modes (empty tuple for `'none'`)."""
    canon = normalize_motion_dial_value(raw)
    if canon == "none":
        return ()
    if canon == "certainty+object_speed":
        return ("certainty", "object_speed")
    return (canon,)


def is_band_max_default(band_max: Mapping[str, float]) -> bool:
    return (
        float(band_max["H"]) == 1.0
        and float(band_max["M"]) == 1.0
        and float(band_max["L"]) == 1.0
    )


# ==============================================================================
# Typed Slot I/O Contracts (Matching TdV2DonorChooser.h & TdV2Protection.h Forms)
# ==============================================================================
@dataclass
class ChooserContext:
    """Inputs handed to a `chooser` slot implementation at Station T1."""

    cur_idx: int
    legal_candidates: Tuple[int, ...]        # legal candidates inside [cur-8, cur+6] after cut & queue clamp
    scene_lo: int
    scene_hi: int
    queue_lo: int
    queue_hi: int
    max_back: int
    max_ahead: int
    neighbour_n: int
    quality_by_frame: Dict[int, Any]         # shared coding_evidence / frame quality records per candidate
    cuts: Tuple[int, ...]
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class ChooserResult:
    """Ordered donor list returned by a `chooser` slot implementation."""

    selected_donors: Tuple[int, ...]
    donor_kinds: Dict[int, str] = field(default_factory=dict)  # e.g. "neighbour" | "best" | "carried"
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class CarryState:
    """Frame-to-frame carried state passed into the `carry` slot (strictly reset at scene cuts!)."""

    last_frame_idx: int
    mode: str                                # "picture" | "address"
    scene_start_idx: int
    carried_frame_idx: Optional[int] = None
    carried_picture_y: Optional[torch.Tensor] = None
    carried_addresses: Optional[Dict[str, Any]] = None
    proven_on_frame_idx: Optional[int] = None
    metadata: Dict[str, Any] = field(default_factory=dict)


@dataclass
class CarryContext:
    """Inputs handed to a `carry` slot implementation at Station T1 / T3."""

    cur_idx: int
    mode: str                                # "picture" | "address"
    prev_state: Optional[CarryState]         # GUARANTEED None when `is_cut=True`!
    is_cut: bool
    scene_lo: int
    scene_hi: int
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)
    source: Any = None


@dataclass
class CarryResult:
    """Result returned by a `carry` slot implementation."""

    extra_donors: Tuple[int, ...] = ()
    address_list: Optional[Dict[str, Any]] = None
    next_state: Optional[CarryState] = None
    reset_at_cut: bool = False
    proven_anew: bool = True
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class BandLimitMap:
    """Per-place per-band `[L, M, H]` limit map matching `TdV2Protection.h::ProtectionResult` form.

    Tensor band axis follows TD's canonical `[0=L, 1=M, 2=H]` layout:
      - `cap`: shape `(3, H4, W4)` float32 in `[0.0, 1.0]` (`1.0` = no attenuation, `0.0` = full veto)
      - `match_tighten`: optional `(H4, W4)` float32 in `[0.0, 1.0]` (`1.0` = no tighten; matches `TdV2Protection.h:122`)
      - `h_mode`: `"none"` | `"one"` | `"blend"` (ordered: `none < one < blend`)
      - `source_name`: identifier of the slot/flag that produced this limit
      - `limited_by_map`: optional `(3, H4, W4)` int64 index into `source_names` recording winning `min` source
      - `source_names`: tuple of active source names corresponding to `limited_by_map`
      - `missing_inputs`: tuple of missing shared input keys (visible diagnostics)
    """

    cap: torch.Tensor                        # (3, H4, W4) float32 in [0, 1] for [L, M, H]
    match_tighten: Optional[torch.Tensor] = None
    h_mode: str = "blend"
    source_name: str = ""
    limited_by_map: Optional[torch.Tensor] = None
    source_names: Tuple[str, ...] = ()
    missing_inputs: Tuple[str, ...] = ()
    diagnostics: Dict[str, Any] = field(default_factory=dict)

    def validate(self, expected_hw: Optional[Tuple[int, int]] = None) -> None:
        if self.cap.ndim != 3 or self.cap.shape[0] != 3:
            raise ValueError(f"BandLimitMap.cap must have shape (3, H, W) for [L, M, H], got {tuple(self.cap.shape)}")
        if expected_hw is not None and tuple(self.cap.shape[1:]) != tuple(expected_hw):
            raise ValueError(f"BandLimitMap.cap spatial shape {tuple(self.cap.shape[1:])} != expected {expected_hw}")
        if not bool(torch.isfinite(self.cap).all()):
            raise ValueError(f"BandLimitMap.cap from {self.source_name!r} contains non-finite values")
        c_min = float(self.cap.min())
        c_max = float(self.cap.max())
        if c_min < -1e-6 or c_max > 1.0 + 1e-6:
            raise ValueError(f"BandLimitMap.cap from {self.source_name!r} outside [0, 1]: [{c_min}, {c_max}]")
        if self.match_tighten is not None:
            if not bool(torch.isfinite(self.match_tighten).all()):
                raise ValueError(f"BandLimitMap.match_tighten from {self.source_name!r} contains non-finite values")
        if self.h_mode not in H_MODE_ORDER:
            raise ValueError(f"Invalid BandLimitMap.h_mode {self.h_mode!r}; expected one of {tuple(H_MODE_ORDER)}")


def combine_band_limits_min(limits: Sequence[BandLimitMap]) -> BandLimitMap:
    """Combine multiple `BandLimitMap`s strictly by elementwise `min` (NEVER by product!),
    matching `TdV2Protection.h::CombineProtection` and Entry #20."""
    if not limits:
        raise ValueError("combine_band_limits_min requires at least one BandLimitMap")
    first = limits[0]
    first.validate()
    H4, W4 = int(first.cap.shape[1]), int(first.cap.shape[2])
    dev = first.cap.device

    combined_cap = first.cap.to(device=dev, dtype=torch.float32).clamp(0.0, 1.0).clone()
    combined_tighten = (
        first.match_tighten.to(device=dev, dtype=torch.float32).clamp(0.0, 1.0).clone()
        if first.match_tighten is not None
        else None
    )
    h_rank = H_MODE_ORDER[first.h_mode]
    names: List[str] = [first.source_name or "limit_0"]
    limited_by = torch.zeros((3, H4, W4), dtype=torch.long, device=dev)
    missing: List[str] = list(first.missing_inputs)

    for idx, lim in enumerate(limits[1:], start=1):
        lim.validate(expected_hw=(H4, W4))
        src_nm = lim.source_name or f"limit_{idx}"
        names.append(src_nm)
        c_i = lim.cap.to(device=dev, dtype=torch.float32).clamp(0.0, 1.0)
        strictly_lower = c_i < combined_cap
        combined_cap = torch.minimum(combined_cap, c_i)
        limited_by = torch.where(strictly_lower, torch.full_like(limited_by, idx), limited_by)

        if lim.match_tighten is not None:
            t_i = lim.match_tighten.to(device=dev, dtype=torch.float32).clamp(0.0, 1.0)
            combined_tighten = t_i.clone() if combined_tighten is None else torch.minimum(combined_tighten, t_i)

        h_rank = min(h_rank, H_MODE_ORDER[lim.h_mode])
        for m in lim.missing_inputs:
            if m not in missing:
                missing.append(m)

    # Matching TdV2Protection.h:280: if H cap is 0 everywhere, h_mode drops to "none"
    if float(combined_cap[2].max()) == 0.0:
        h_rank = 0

    return BandLimitMap(
        cap=combined_cap,
        match_tighten=combined_tighten,
        h_mode=_H_MODE_BY_RANK[h_rank],
        source_name="min(" + ",".join(names) + ")",
        limited_by_map=limited_by,
        source_names=tuple(names),
        missing_inputs=tuple(missing),
        diagnostics={
            "combine_rule": "elementwise_min",
            "active_sources": list(names),
            "h_mode": _H_MODE_BY_RANK[h_rank],
            "mean_cap_L": float(combined_cap[0].mean()),
            "mean_cap_M": float(combined_cap[1].mean()),
            "mean_cap_H": float(combined_cap[2].mean()),
            "mean_match_tighten": float(combined_tighten.mean()) if combined_tighten is not None else 1.0,
            "min_match_tighten": float(combined_tighten.min()) if combined_tighten is not None else 1.0,
        },
    )


@dataclass
class MotionDialContext:
    """Inputs handed to a `motion_dial` slot implementation at Station T5 (Change #21).

    For `object_speed`, exposes shared `thing_numbers`, per-thing pixel sizes (`thing_sizes_px`),
    camera/background motion reference, and optional `object_speed_rel_cam` without computing any
    heuristic rules inside the empty slot contract.
    """

    cur_idx: int
    mode: str                                # "certainty" | "object_speed" | "engine_speed"
    t1_out: Any
    t2_out: Any
    t3_out: Any
    t4_out: Any
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)
    thing_numbers: Optional[torch.Tensor] = None
    thing_sizes_px: Dict[int, int] = field(default_factory=dict)
    camera_motion: Optional[Any] = None
    object_speed_rel_cam: Optional[Any] = None


@dataclass
class ProtectContext:
    """Inputs handed to a `protect` flag handler at Station T5."""

    cur_idx: int
    flag_name: str                           # one of PROTECT_FLAGS
    t1_out: Any
    t2_out: Any
    t3_out: Any
    t4_out: Any
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class AfterContext:
    """Inputs handed to an `after` slot implementation (strictly on CLEAN picture BEFORE grain goes back!)."""

    cur_idx: int
    mode: str                                # e.g. "deband"
    clean_y: torch.Tensor                    # (2H, 2W) float32 clean luma (NO grain!)
    clean_uv: torch.Tensor                   # (2, H, W) float32 clean chroma (NO grain!)
    source_bits: int
    t4_out: Any
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class AfterResult:
    """Clean picture returned by an `after` slot handler (before present frame's own grain is re-attached)."""

    clean_y: torch.Tensor
    clean_uv: torch.Tensor
    diagnostics: Dict[str, Any] = field(default_factory=dict)


ALLOWED_CHROMA_SUBSAMPLINGS: Tuple[str, ...] = ("4:2:0", "4:2:2", "4:4:4")
ALLOWED_CHROMA_SITINGS: Tuple[str, ...] = ("left", "center", "top_left")


@dataclass(frozen=True)
class ChromaGridSpec:
    """Coded colour grid subsampling & siting descriptor (Entry #37 / L9).

    Entry #37 operates strictly on the coded colour grid BEFORE enlargement
    (`undo -> TD colour -> enlarge once -> rest`), independent of luma grain re-attachment.
    """

    subsampling: str = "unknown"    # allowlisted: "4:2:0", "4:2:2", "4:4:4"
    siting: str = "unknown"         # allowlisted: "left", "center", "top_left"
    width: Optional[int] = None
    height: Optional[int] = None

    @property
    def is_known(self) -> bool:
        sub = str(self.subsampling or "").strip().lower()
        sit = str(self.siting or "").strip().lower()
        if sub not in ALLOWED_CHROMA_SUBSAMPLINGS or sit not in ALLOWED_CHROMA_SITINGS:
            return False
        if self.width is not None:
            if isinstance(self.width, bool) or int(self.width) <= 0:
                return False
        if self.height is not None:
            if isinstance(self.height, bool) or int(self.height) <= 0:
                return False
        return True

    def expected_chroma_shape(self, luma_h: int, luma_w: int) -> Tuple[int, int]:
        """Return expected coded `(H_c, W_c)` chroma shape for a `(luma_h, luma_w)` luma raster."""
        sub = str(self.subsampling or "").strip().lower()
        h = int(luma_h)
        w = int(luma_w)
        if sub == "4:2:0":
            return ((h + 1) // 2, (w + 1) // 2)
        if sub == "4:2:2":
            return (h, (w + 1) // 2)
        if sub == "4:4:4":
            return (h, w)
        raise ValueError(
            f"Cannot compute expected chroma shape for non-allowlisted subsampling={self.subsampling!r}; "
            f"allowed={ALLOWED_CHROMA_SUBSAMPLINGS}"
        )


@dataclass
class ChromaSlotContext:
    """Inputs handed to a `chroma` slot handler strictly on the coded colour grid BEFORE enlargement (Entry #37 / L9).

    Operates independently of luma grain re-attachment (`undo -> TD colour -> enlarge once -> rest`).
    """

    cur_idx: int
    mode: str                                # "with_luma" | "own" | "keyframe"
    clean_uv: torch.Tensor                   # (2, H_c, W_c) float32 coded clean chroma (NO grain!)
    chroma_grid: ChromaGridSpec
    source_bits: int
    t1_out: Any
    t2_out: Any
    t3_out: Any
    t4_out: Any
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class ChromaResult:
    """Clean coded chroma returned by a `chroma` slot handler (before own chroma grain is re-attached)."""

    clean_uv: torch.Tensor
    diagnostics: Dict[str, Any] = field(default_factory=dict)


@dataclass
class PulseContext:
    """Inputs handed to a `pulse` slot implementation (strictly on CLEAN picture BEFORE grain goes back!)."""

    cur_idx: int
    mode: str                                # "product" | "product_after_deband"
    clean_y: torch.Tensor                    # (2H, 2W) float32 clean luma (NO grain!)
    clean_uv: torch.Tensor                   # (2, H, W) float32 clean chroma (NO grain!)
    source_bits: int
    t4_out: Any
    switches: Dict[str, Any]
    shared_inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class PulseResult:
    """Clean picture returned by a `pulse` slot handler (before present frame's own grain is re-attached)."""

    clean_y: torch.Tensor
    clean_uv: Optional[torch.Tensor] = None
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Slot Handler Registry (Strictly EMPTY by Default — Filled Later One by One)
# ==============================================================================
SlotHandler = Callable[..., Any]

_REGISTERED_SLOT_HANDLERS: Dict[Tuple[str, str], SlotHandler] = {}


def _validate_slot_target(slot: str, value: str) -> Tuple[str, str]:
    s = str(slot)
    v = str(value)
    if s not in SLOT_SPECS:
        raise KeyError(f"Unknown TD slot {s!r}; valid slots={SLOT_ORDER}")
    spec = SLOT_SPECS[s]
    allowed_register = set(spec.empty_values)
    if v not in allowed_register:
        raise ValueError(
            f"Cannot register handler for ({s!r}, {v!r}); empty registrable values for {s!r} are {spec.empty_values}"
        )
    return s, v


def register_slot_handler(slot: str, value: str, handler: SlotHandler) -> None:
    """Register an implementation for an empty TD slot value (e.g. ('protect', 'protect_face') or ('after', 'deband'))."""
    key = _validate_slot_target(slot, value)
    if not callable(handler):
        raise TypeError(f"Slot handler for {key!r} must be callable")
    if key in _REGISTERED_SLOT_HANDLERS:
        raise ValueError(f"Duplicate TD slot handler registration for {key!r}")
    _REGISTERED_SLOT_HANDLERS[key] = handler


def unregister_slot_handler(slot: str, value: str) -> None:
    """Remove a registered handler for `(slot, value)` if present."""
    key = _validate_slot_target(slot, value)
    _REGISTERED_SLOT_HANDLERS.pop(key, None)


def clear_slot_handlers() -> None:
    """Remove all registered slot handlers, restoring the strictly empty-slot skeleton state."""
    _REGISTERED_SLOT_HANDLERS.clear()


def get_slot_handler(slot: str, value: str) -> Optional[SlotHandler]:
    return _REGISTERED_SLOT_HANDLERS.get((str(slot), str(value)))


def list_registered_slot_handlers() -> Tuple[Tuple[str, str], ...]:
    return tuple(sorted(_REGISTERED_SLOT_HANDLERS.keys()))


@contextlib.contextmanager
def temporary_slot_handler(slot: str, value: str, handler: SlotHandler) -> Iterator[None]:
    """RAII helper for tests: registers a temporary stub and guarantees clean unregistration."""
    register_slot_handler(slot, value, handler)
    try:
        yield
    finally:
        unregister_slot_handler(slot, value)


def resolve_slot_handler_or_raise(slot: str, value: str) -> SlotHandler:
    """Return registered handler for empty slot `(slot, value)` or raise `EmptySlotError` visibly."""
    fn = get_slot_handler(slot, value)
    if fn is None:
        spec = SLOT_SPECS.get(str(slot))
        detail = f"Contract: {spec.contract}" if spec is not None else ""
        raise EmptySlotError(slot, value, detail=detail)
    return fn


def slot_registry_fingerprint() -> str:
    """Deterministic fingerprint over currently registered slot handlers (for StageCache invalidation)."""
    h = hashlib.sha256()
    items = sorted(_REGISTERED_SLOT_HANDLERS.items(), key=lambda kv: kv[0])
    h.update(f"n={len(items)};".encode("utf-8"))
    for (slot, val), fn in items:
        h.update(f"{slot}:{val}:{getattr(fn, '__module__', '')}.{getattr(fn, '__qualname__', '')}:".encode("utf-8"))
        code = getattr(fn, "__code__", None)
        if code is not None:
            h.update(code.co_code)
            h.update(repr(code.co_consts).encode("utf-8"))
            h.update(repr(code.co_names).encode("utf-8"))
        closure = getattr(fn, "__closure__", None)
        if closure:
            def _hash_closure_val(tag: str, val_obj: Any, seen: set) -> None:
                if val_obj is None:
                    h.update(f"{tag}=None;".encode("utf-8"))
                elif torch.is_tensor(val_obj):
                    tc = val_obj.detach().cpu().contiguous()
                    h.update(f"{tag}:t:{tc.dtype}:{tuple(tc.shape)}:".encode("utf-8"))
                    if tc.numel() > 0:
                        if tc.dtype == torch.bfloat16:
                            h.update(tc.view(torch.int16).numpy().tobytes())
                        else:
                            h.update(tc.numpy().tobytes())
                elif isinstance(val_obj, np.ndarray):
                    ac = np.ascontiguousarray(val_obj)
                    h.update(f"{tag}:nd:{ac.dtype}:{ac.shape}:".encode("utf-8"))
                    if ac.size > 0:
                        if ac.dtype == object:
                            h.update(repr(ac.tolist()).encode("utf-8"))
                        else:
                            h.update(ac.tobytes())
                elif isinstance(val_obj, (bytes, bytearray)):
                    h.update(f"{tag}:b:{len(val_obj)}:".encode("utf-8"))
                    h.update(bytes(val_obj))
                elif isinstance(val_obj, dict):
                    oid = id(val_obj)
                    if oid in seen:
                        h.update(f"{tag}:cycle;".encode("utf-8"))
                        return
                    seen.add(oid)
                    try:
                        h.update(f"{tag}:d:{len(val_obj)}:".encode("utf-8"))
                        for dk in sorted(val_obj.keys(), key=repr):
                            _hash_closure_val(f"{tag}[{dk!r}]", val_obj[dk], seen)
                    finally:
                        seen.discard(oid)
                elif isinstance(val_obj, (list, tuple)):
                    oid = id(val_obj)
                    if oid in seen:
                        h.update(f"{tag}:cycle;".encode("utf-8"))
                        return
                    seen.add(oid)
                    try:
                        h.update(f"{tag}:{type(val_obj).__name__}:{len(val_obj)}:".encode("utf-8"))
                        for ei, ev in enumerate(val_obj):
                            _hash_closure_val(f"{tag}[{ei}]", ev, seen)
                    finally:
                        seen.discard(oid)
                elif isinstance(val_obj, (bool, int, float, str)):
                    h.update(f"{tag}={val_obj!r};".encode("utf-8"))

            for ci, cell in enumerate(closure):
                try:
                    cval = cell.cell_contents
                except ValueError:
                    continue
                _hash_closure_val(f"c{ci}", cval, set())
        h.update(b";")
    return h.hexdigest()[:24]
