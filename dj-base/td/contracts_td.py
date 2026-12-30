"""contracts_td.py: Explicit typed I/O contracts for TD Stations T1..T5 and pre-separated shared inputs.

Zero clip names, zero place IDs, and zero hardcoded image sizes belong here.
HARD RULE (SHARED-PRODUCTS.md & Owner Changes #12, #18, #20):
  - Clean picture + grain MUST arrive strictly from external shared separator files/tensors
    (`GrainSplitFrame`). Missing products raise `MissingSharedProductError` visibly; TD NEVER
    recalculates a grain separation privately.
  - Single-frame grain split is NEVER used anywhere in TD, not even as a fallback (Change #18).
"""
from __future__ import annotations

import json
import os
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Protocol, Tuple, runtime_checkable

import numpy as np
import torch

from contracts import FrameCutState


class MissingSharedProductError(RuntimeError):
    """Raised visibly whenever a mandatory shared product (e.g. kP10GrainSplit files) is absent."""


class IllegalMidSceneToggleError(ValueError):
    """Raised visibly when a TD schedule toggles OFF <-> active mid-scene without a scene cut (Entry #30)."""


_FORBIDDEN_SINGLE_FRAME_TOKENS: Tuple[str, ...] = (
    "single_frame",
    "single-frame",
    "singleframe",
    "ksplitlawsingle",
    "unit4_single",
)


def _reject_single_frame_tag(
    separator_tag: str,
    split_law: str,
    frame_idx: int,
    separator_mode: str = "",
) -> None:
    tl = str(separator_tag or "").lower()
    ll = str(split_law or "").lower()
    ml = str(separator_mode or "").lower()
    for tok in _FORBIDDEN_SINGLE_FRAME_TOKENS:
        if tok in tl or tok in ll or tok in ml:
            raise MissingSharedProductError(
                f"Forbidden single-frame grain split rejected for frame {frame_idx} "
                f"(separator_tag={separator_tag!r}, split_law={split_law!r}, separator_mode={separator_mode!r}). "
                "Owner Change #18: single-frame grain split is NEVER used anywhere in TD."
            )
    if "single" in ml:
        raise MissingSharedProductError(
            f"Forbidden single-frame separator_mode rejected for frame {frame_idx} "
            f"(separator_mode={separator_mode!r}). "
            "Owner Change #18: single-frame grain split is NEVER used anywhere in TD."
        )


# ==============================================================================
# Shared Grain-Separator Input Product (Read-Only Input to TD; NEVER Computed in td/)
# ==============================================================================
@dataclass
class GrainSplitFrame:
    """Pre-separated film frame produced externally by the shared grain separator (kP10GrainSplit).

    Contract:
      - `film_y`, `film_uv`: original untouched film frame planes (`(2H, 2W)` and `(2, H, W)` float32, 10/12-bit codes).
      - `clean_y`, `grain_y`: pre-separated clean base and present frame's own grain luma `(2H, 2W)`.
      - `clean_uv`, `grain_uv`: optional pre-separated chroma base and own chroma grain `(2, H, W)`.
        Note (GrainSplitVariantOwner.h:147, 372-385, 906): VP-V's multi-frame separator is luma-only;
        chroma is NEVER silently single-frame split for TD.
      - `grain_var_luma`: optional shared `kP10gGrainLevel` per-16x16-cell full-band grain variance `(CH, CW)`.
      - `grain_var_band`: optional shared per-16x16-cell per-band `[L, M, H]` grain variance `(CH, CW, 3)`.
      - `source_files`: provenance map of on-disk file paths read for this frame.
      - `separator_tag`: human/machine tag naming the producer (e.g. `vpv_multiframe_8back_4ahead` or `known_paired_*`).
      - `split_law`: explicit split-law token (e.g. `multi_frame_8back_4ahead` or `known_paired`; NEVER `single_frame`).
      - `separator_commit`: product git commit SHA (e.g. `985feb71c` for VP-V multi-frame separator).
    """

    frame_idx: int
    film_y: torch.Tensor
    film_uv: torch.Tensor
    clean_y: torch.Tensor
    grain_y: torch.Tensor
    clean_uv: Optional[torch.Tensor] = None
    grain_uv: Optional[torch.Tensor] = None
    grain_var_luma: Optional[torch.Tensor] = None
    grain_var_band: Optional[torch.Tensor] = None
    source_files: Dict[str, str] = field(default_factory=dict)
    separator_tag: str = "external_shared_separator"
    split_law: str = ""
    separator_commit: str = ""
    separator_mode: str = ""
    neighbours_used: int = 0
    mean_keff: float = 0.0
    back_frames: int = 0
    ahead_frames: int = 0
    law_version: int = 0
    nonfinite_pixels: int = 0
    fallback_pixels: int = 0
    dropped_repeat: bool = False
    psd_white: bool = False


def save_grain_split_files(
    out_dir: str,
    frame_idx: int,
    *,
    film_y: torch.Tensor,
    film_uv: torch.Tensor,
    clean_y: torch.Tensor,
    grain_y: torch.Tensor,
    clean_uv: Optional[torch.Tensor] = None,
    grain_uv: Optional[torch.Tensor] = None,
    grain_var_luma: Optional[torch.Tensor] = None,
    grain_var_band: Optional[torch.Tensor] = None,
    separator_tag: str = "external_shared_separator",
    split_law: str = "",
    separator_commit: str = "",
    separator_mode: str = "",
    neighbours_used: int = 0,
    mean_keff: float = 0.0,
    back_frames: int = 0,
    ahead_frames: int = 0,
    law_version: int = 0,
    nonfinite_pixels: int = 0,
    fallback_pixels: int = 0,
    dropped_repeat: bool = False,
    psd_white: bool = False,
) -> Dict[str, str]:
    """Persist pre-separated planes as individual read-only input files for T4."""
    _reject_single_frame_tag(separator_tag, split_law, int(frame_idx), separator_mode=separator_mode)
    os.makedirs(out_dir, exist_ok=True)
    stem = f"frame_{int(frame_idx):06d}"
    paths: Dict[str, str] = {}

    def _save_arr(key: str, t: Optional[torch.Tensor]) -> None:
        if t is None:
            return
        fp = os.path.join(out_dir, f"{stem}_{key}.npy")
        np.save(fp, t.detach().cpu().numpy().astype(np.float32))
        paths[key] = fp

    _save_arr("film_y", film_y)
    _save_arr("film_uv", film_uv)
    _save_arr("clean_y", clean_y)
    _save_arr("grain_y", grain_y)
    _save_arr("clean_uv", clean_uv)
    _save_arr("grain_uv", grain_uv)
    _save_arr("grain_var_luma", grain_var_luma)
    _save_arr("grain_var_band", grain_var_band)

    meta_path = os.path.join(out_dir, f"{stem}_meta.json")
    with open(meta_path, "w", encoding="utf-8") as fh:
        json.dump(
            {
                "frame_idx": int(frame_idx),
                "separator_tag": str(separator_tag),
                "split_law": str(split_law),
                "separator_commit": str(separator_commit),
                "separator_mode": str(separator_mode),
                "neighbours_used": int(neighbours_used),
                "mean_keff": float(mean_keff),
                "back_frames": int(back_frames),
                "ahead_frames": int(ahead_frames),
                "law_version": int(law_version),
                "nonfinite_pixels": int(nonfinite_pixels),
                "fallback_pixels": int(fallback_pixels),
                "dropped_repeat": bool(dropped_repeat),
                "psd_white": bool(psd_white),
                "files": paths,
            },
            fh,
            indent=2,
        )
    paths["meta"] = meta_path
    return paths


def load_grain_split_files(
    split_dir: str,
    frame_idx: int,
    device: torch.device = torch.device("cpu"),
) -> GrainSplitFrame:
    """Load pre-separated shared separator files for `frame_idx`. Raises visibly if any required file is absent
    or if the file is tagged as a forbidden single-frame split (Owner Change #18)."""
    stem = f"frame_{int(frame_idx):06d}"
    meta_path = os.path.join(split_dir, f"{stem}_meta.json")
    if not os.path.isfile(meta_path):
        raise MissingSharedProductError(
            f"Missing shared grain-separator manifest for frame {frame_idx}: {meta_path}"
        )
    with open(meta_path, "r", encoding="utf-8") as fh:
        meta = json.load(fh)
    sep_tag_raw = meta.get("separator_tag", None)
    if sep_tag_raw is None or not str(sep_tag_raw).strip():
        raise MissingSharedProductError(
            f"Shared grain-separator manifest for frame {frame_idx} is missing or has blank 'separator_tag' "
            f"(got {sep_tag_raw!r}); refusing silent default substitution (M15)."
        )
    sep_tag = str(sep_tag_raw).strip()
    split_law = str(meta.get("split_law", ""))
    sep_commit = str(meta.get("separator_commit", ""))
    sep_mode = str(meta.get("separator_mode", ""))
    neighbours_used = int(meta.get("neighbours_used", 0))
    mean_keff = float(meta.get("mean_keff", 0.0))
    back_frames = int(meta.get("back_frames", 0))
    ahead_frames = int(meta.get("ahead_frames", 0))
    law_version = int(meta.get("law_version", 0))
    nonfinite_pixels = int(meta.get("nonfinite_pixels", 0))
    fallback_pixels = int(meta.get("fallback_pixels", 0))
    dropped_repeat = bool(meta.get("dropped_repeat", False))
    psd_white = bool(meta.get("psd_white", False))
    if nonfinite_pixels != 0:
        raise MissingSharedProductError(
            f"Shared grain-separator manifest for frame {frame_idx} reports nonfinite_pixels={nonfinite_pixels} "
            "(must be 0)."
        )
    if neighbours_used < 0 or back_frames < 0 or ahead_frames < 0:
        raise MissingSharedProductError(
            f"Shared grain-separator manifest for frame {frame_idx} has negative frame counts "
            f"(neighbours_used={neighbours_used}, back_frames={back_frames}, ahead_frames={ahead_frames})."
        )
    _reject_single_frame_tag(sep_tag, split_law, int(frame_idx), separator_mode=sep_mode)

    files = dict(meta.get("files", {}))

    def _load_req(key: str) -> torch.Tensor:
        fp = files.get(key) or os.path.join(split_dir, f"{stem}_{key}.npy")
        if not os.path.isfile(fp):
            raise MissingSharedProductError(
                f"Missing required shared separator file {key!r} for frame {frame_idx}: {fp}"
            )
        arr = np.load(fp).astype(np.float32, copy=False)
        if not np.isfinite(arr).all():
            nf_cnt = int(np.count_nonzero(~np.isfinite(arr)))
            raise MissingSharedProductError(
                f"Shared separator file {key!r} for frame {frame_idx} contains {nf_cnt} non-finite elements: {fp}"
            )
        files[key] = fp
        return torch.from_numpy(np.ascontiguousarray(arr)).to(device)

    def _load_opt(key: str) -> Optional[torch.Tensor]:
        fp = files.get(key) or os.path.join(split_dir, f"{stem}_{key}.npy")
        if not os.path.isfile(fp):
            return None
        arr = np.load(fp).astype(np.float32, copy=False)
        if not np.isfinite(arr).all():
            nf_cnt = int(np.count_nonzero(~np.isfinite(arr)))
            raise MissingSharedProductError(
                f"Shared separator file {key!r} for frame {frame_idx} contains {nf_cnt} non-finite elements: {fp}"
            )
        files[key] = fp
        return torch.from_numpy(np.ascontiguousarray(arr)).to(device)

    files["meta"] = meta_path
    return GrainSplitFrame(
        frame_idx=int(frame_idx),
        film_y=_load_req("film_y"),
        film_uv=_load_req("film_uv"),
        clean_y=_load_req("clean_y"),
        grain_y=_load_req("grain_y"),
        clean_uv=_load_opt("clean_uv"),
        grain_uv=_load_opt("grain_uv"),
        grain_var_luma=_load_opt("grain_var_luma"),
        grain_var_band=_load_opt("grain_var_band"),
        source_files=files,
        separator_tag=sep_tag,
        split_law=split_law,
        separator_commit=sep_commit,
        separator_mode=sep_mode,
        neighbours_used=neighbours_used,
        mean_keff=mean_keff,
        back_frames=back_frames,
        ahead_frames=ahead_frames,
        law_version=law_version,
        nonfinite_pixels=nonfinite_pixels,
        fallback_pixels=fallback_pixels,
        dropped_repeat=dropped_repeat,
        psd_white=psd_white,
    )


# ==============================================================================
# Unified Generic Sequence Source Protocol for TD
# ==============================================================================
@runtime_checkable
class TdFrameSource(Protocol):
    """Generic sequence interface consumed by Stations T1..T5 (zero clip names or hardcoded sizes).

    Optional extended shared-input accessors (checked dynamically when present; see `inputs_td.py`):
      - `shared_input(product_key: str, frame_idx: int) -> Any`
      - `frame_quality(frame_idx: int) -> Optional[Dict[str, Any]]`
      - `brightness_change(frame_idx: int, donor_idx: Optional[int] = None) -> Optional[Dict[str, Any]]`
    """

    lo: int
    hi: int
    source_id: str
    source_bits: int
    cuts: Tuple[int, ...]

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        """Return untouched original film frame (Y_full [2H, 2W], UV_half [2, H, W], I_half [3, H, W])."""
        ...

    def queue_range(self, cur_idx: int) -> Tuple[int, int]:
        """Return available [queue_lo, queue_hi] inclusive frame indices currently in buffer around cur_idx."""
        ...

    def grain_split(self, i: int) -> Optional[GrainSplitFrame]:
        """Return pre-separated GrainSplitFrame from shared separator files, or None if unavailable."""
        ...

    def motion_pair(
        self,
        k: int,
        motion_source: str,
        thing: int = 0,
    ) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Return half-res motion pair (fwd_k_to_k1, bwd_k1_to_k), each (2, H, W) in half-px units, or None."""
        ...

    def motion_uncertainty(
        self,
        k: int,
        motion_source: str,
    ) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Optional per-16x16-cell uncertainty (unc_fwd, unc_bwd) in 4K source pixels, shape (CH, CW)."""
        ...

    def cut_state(self, i: int) -> Optional[FrameCutState]:
        """Return FrameCutState (fg, zone, un, unk, ...) for frame i for shared fetch_frame_place."""
        ...

    def thing_labels(self, i: int) -> Optional[torch.Tensor]:
        """Optional half-res (H, W) int64 thing-ID map (0 = background, >0 = foreground things)."""
        ...

    def expected_coding_error(self, i: int) -> Optional[torch.Tensor]:
        """Optional per-16x16-cell per-band expected coding error variance (CH, CW, 3) in code^2."""
        ...


# ==============================================================================
# Station T1 — Frames (Slots: `chooser`, `carry`)
# ==============================================================================
@dataclass
class T1FramesOutput:
    """Output of Station T1 (which neighbour frames to use)."""

    cur_idx: int
    selected_donors: Tuple[int, ...]
    spans: Tuple[int, ...]               # cur_idx - donor_idx (>0 past, <0 future)
    scene_lo: int
    scene_hi: int
    queue_lo: int
    queue_hi: int
    eff_max_back: int
    eff_max_ahead: int
    neighbour_n: int
    clamped_by_cut: bool
    clamped_by_queue: bool
    rejected: Dict[int, str] = field(default_factory=dict)
    chooser_used: str = "nearest"
    carry_used: str = "none"
    carry_reset_at_cut: bool = False
    carry_extra_donors: Tuple[int, ...] = ()
    carry_addresses: Optional[Dict[str, Any]] = None
    carry_state_out: Any = None
    donor_kinds: Dict[int, str] = field(default_factory=dict)
    slot_time_ms: Dict[str, float] = field(default_factory=dict)


# ==============================================================================
# Station T2 — Align (strictly via shared stations.frame_fetch.fetch_frame_place)
# ==============================================================================
@dataclass
class AlignedDonorView:
    """One neighbour frame aligned to moment=0.0 on `cur_idx` via shared `fetch_frame_place`."""

    donor_idx: int
    span: int
    luma_clean: torch.Tensor             # (2H, 2W) float32 aligned clean luma
    chroma_clean: Optional[torch.Tensor] # (2, H, W) float32 aligned clean chroma, or None if luma-only split
    visibility: torch.Tensor             # (2H, 2W) uint8 FrameFetchVisibility (0=VIS, 1=HID, 2=OUT, 3=UNKNOWN)
    trust: torch.Tensor                  # (2H, 2W) float32 in [0, 1]
    position_x4: torch.Tensor            # (2H, 2W) float32 source X in donor
    position_y4: torch.Tensor            # (2H, 2W) float32 source Y in donor
    visible_mask: torch.Tensor           # (2H, 2W) bool (visibility == VISIBLE)
    uncertainty_px: torch.Tensor         # (CH, CW) float32 per-16x16-cell uncertainty (source px, <0 = unknown)
    fb_error_px: torch.Tensor            # (CH, CW) float32 per-16x16-cell chained FB error (source px, <0 = unknown)
    motion_source_used: str
    per_thing_fetch_calls: int
    motion_source_actual: str = ""
    donor_kind: str = "neighbour"


@dataclass
class T2AlignOutput:
    """Output of Station T2 (aligned neighbour frames at moment=0.0)."""

    cur_idx: int
    motion_source: str
    part_pixel: bool
    same_thing_only: bool
    donors: Tuple[AlignedDonorView, ...]
    dropped_donors: Dict[int, str] = field(default_factory=dict)
    total_fetch_calls: int = 0
    motion_source_actual: str = ""
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Station T3 — Weights (Slots: `band_max`, `carry`)
# ==============================================================================
@dataclass
class T3WeightsOutput:
    """Output of Station T3 (per-donor weights per band & pixel)."""

    cur_idx: int
    weight_mode: str                     # "mean" | "engine"
    donor_indices: Tuple[int, ...]
    weights_band: torch.Tensor           # (3, K, 2H, 2W) float32 per-band [L, M, H] pixel weights
    cell_weights: torch.Tensor           # (3, K, CH, CW) float32 per-band [L, M, H] 16x16 cell weights
    diff_bands: torch.Tensor             # (3, K, 2H, 2W) float32 [L, M, H] bands of (cur_clean - donor_clean)
    chroma_weights: torch.Tensor         # (K, H, W) float32 per-donor half-res chroma weights
    diagnostics: Dict[str, Any] = field(default_factory=dict)
    band_max_applied: Dict[str, float] = field(default_factory=lambda: {"H": 1.0, "M": 1.0, "L": 1.0})
    slot_time_ms: Dict[str, float] = field(default_factory=dict)


# ==============================================================================
# Station T4 — Detail & Grain
# ==============================================================================
@dataclass
class T4DetailOutput:
    """Output of Station T4 (detail added to clean picture + present frame's own pre-separated grain)."""

    cur_idx: int
    out_y: torch.Tensor                  # (2H, 2W) float32 final T4 luma
    out_uv: torch.Tensor                 # (2, H, W) float32 final T4 chroma
    clean_out_y: torch.Tensor            # (2H, 2W) float32 clean luma after detail add, before grain add-back
    clean_out_uv: torch.Tensor           # (2, H, W) float32 clean chroma after detail add, before grain add-back
    detail_delta_y: torch.Tensor         # (2H, 2W) float32 clean_out_y - cur_clean_y
    detail_delta_uv: torch.Tensor        # (2, H, W) float32 clean_out_uv - cur_clean_uv
    grain_source_files: Dict[str, str] = field(default_factory=dict)
    diagnostics: Dict[str, Any] = field(default_factory=dict)
    detail_delta_bands_y: Optional[torch.Tensor] = None  # (3, 2H, 2W) float32 [L, M, H] clean deltas


# ==============================================================================
# Station T5 — Guards & Clean-Picture Post Slots (`motion_dial`, `protect`, `chroma`, `pulse`, `after`)
# ==============================================================================
@dataclass
class T5GuardsOutput:
    """Output of Station T5 (empty hook registry + Entry #20/#37/#38 slots `motion_dial`, `protect`, `chroma`, `pulse`, `after`)."""

    cur_idx: int
    out_y: torch.Tensor                  # (2H, 2W) float32
    out_uv: torch.Tensor                 # (2, H, W) float32
    hooks_run: Tuple[str, ...] = ()
    modified: bool = False
    diagnostics: Dict[str, Any] = field(default_factory=dict)
    clean_out_y: Optional[torch.Tensor] = None
    clean_out_uv: Optional[torch.Tensor] = None
    chroma_applied: str = "none"
    pulse_applied: str = "none"
    after_applied: str = "none"
    combined_limit_summary: Dict[str, Any] = field(default_factory=dict)
    slot_time_ms: Dict[str, float] = field(default_factory=dict)


# ==============================================================================
# Top-level TD Pipeline Output
# ==============================================================================
def _zero_slot_times() -> Dict[str, float]:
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


@dataclass
class TdFinalOutput:
    """Final output returned by TdPipeline.run() for OFF, CORE, or ENGINE presets."""

    cur_idx: int
    preset: str
    engine: str
    out_y: torch.Tensor                  # (2H, 2W) float32
    out_uv: torch.Tensor                 # (2, H, W) float32
    clean_out_y: Optional[torch.Tensor]
    passthrough: bool
    selected_donors: Tuple[int, ...] = ()
    station_time_ms: Dict[int, float] = field(default_factory=dict)
    station_cache_hit: Dict[int, bool] = field(default_factory=dict)
    slot_time_ms: Dict[str, float] = field(default_factory=_zero_slot_times)
    t1: Optional[T1FramesOutput] = None
    t2: Optional[T2AlignOutput] = None
    t3: Optional[T3WeightsOutput] = None
    t4: Optional[T4DetailOutput] = None
    t5: Optional[T5GuardsOutput] = None
    carry_state_out: Any = None
    chosen_donors: Tuple[Dict[str, Any], ...] = ()
    diagnostics: Dict[str, Any] = field(default_factory=dict)


# ==============================================================================
# Shown-Order 10-Picture Row Contract (Change #13: Film + Drawn Interleaved)
# ==============================================================================
@dataclass
class ShownPictureSample:
    """One picture in a 10-shown-picture sequence (mixing film frames and drawn de-judder pictures).

    Supports Change #13 (2026-12-29 13:15): verifying that temporal detail stays on its thing
    across ten shown pictures and that sharpness does not pulse between film frames and drawn pictures.
    """

    shown_idx: int
    luma: torch.Tensor                         # (2H, 2W) float32 10-bit luma
    chroma: Optional[torch.Tensor] = None      # (2, H, W) float32 10-bit chroma
    is_film_frame: bool = True                 # True = real film frame (moment=0); False = drawn picture
    film_idx: Optional[int] = None             # Source film frame or pair index
    moment: float = 0.0                        # 0.0 on film frames, (0, 1) on drawn in-between pictures
    thing_offset_xy: Tuple[float, float] = (0.0, 0.0)  # Tracked thing (dx, dy) in 4K px relative to shown_idx=0
    label: str = ""
