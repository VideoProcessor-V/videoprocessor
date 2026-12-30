"""inputs_td.py: Authoritative 13 shared input-file contracts & fail-closed validation (Entries #18, #20, #37, #38).

HARD RULE (SHARED-PRODUCTS.md / Owner 2026-12-23 & Changes #18/#20/#37/#38):
  - Every shared input product comes strictly from its owner in the product as read-only files/tensors;
    TD NEVER computes any of these 13 products privately.
  - Missing any required shared input for a switched-on slot raises `MissingSharedProductError`
    visibly naming the exact missing product.
  - Single-frame grain separation is NEVER allowed anywhere in TD, not even as a fallback (Change #18).
  - Product multi-frame grain separator (`GrainLevel.h` / `kP10GrainSplit kSplitLawMulti`, 8 back / 4 ahead,
    commit `985feb71c`) is luma-only (`GrainSplitVariantOwner.h:147, 372-385, 906`); chroma is
    NEVER silently single-frame split.
"""
from __future__ import annotations

import json
import math
import os
from dataclasses import dataclass
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

import numpy as np
import torch

from td.contracts_td import GrainSplitFrame, MissingSharedProductError

TD_INPUTS_CONTRACT_PATH = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "manifests", "td_inputs_contract.json"
)

VPV_MULTIFRAME_SEPARATOR_NAME: str = (
    "VP-V multi-frame grain separator (GrainLevel.h + kP10GrainSplit kSplitLawMulti, 8 back / 4 ahead)"
)
VPV_MULTIFRAME_SEPARATOR_COMMIT: str = "985feb71c"
VPV_MULTIFRAME_SPLIT_LAW_TAG: str = "multi_frame_8back_4ahead"
VPV_MULTIFRAME_LUMA_ONLY_CITATION: str = "GrainSplitVariantOwner.h:147, 372-385, 906"

SHARED_INPUT_ORDER: Tuple[str, ...] = (
    "face_mask",
    "blur_width",
    "edge_map",
    "coding_evidence",
    "brightness_change",
    "cuts",
    "grain_split_multiframe",
    "thing_numbers",
    "motion_trust",
    "layer_behind",
    "keyframe_distance",
    "grain_split_chroma_multiframe",
    "chroma_grid",
)

SINGLE_FRAME_FORBIDDEN_TOKENS: Tuple[str, ...] = (
    "single_frame",
    "single-frame",
    "singleframe",
    "ksplitlawsingle",
    "unit4_single",
)


@dataclass(frozen=True)
class SharedProductSpec:
    """Declarative contract for one shared product read (never computed) by TD."""

    key: str
    product_name: str
    product_id: Optional[int]
    product_token: str
    form: str
    dtype: str
    size: str
    owner: str
    test_producer: str
    notes: str = ""


def load_inputs_contract_manifest(path: str = TD_INPUTS_CONTRACT_PATH) -> Dict[str, Any]:
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def _build_shared_input_contracts(path: str = TD_INPUTS_CONTRACT_PATH) -> Tuple[Dict[str, SharedProductSpec], Dict[str, Dict[str, Tuple[str, ...]]]]:
    raw = load_inputs_contract_manifest(path)
    specs: Dict[str, SharedProductSpec] = {}
    for entry in raw["shared_inputs"]:
        k = str(entry["key"])
        if k in specs:
            raise ValueError(f"Duplicate shared input contract key: {k!r}")
        pid_raw = entry.get("product_id")
        specs[k] = SharedProductSpec(
            key=k,
            product_name=str(entry["product_name"]),
            product_id=int(pid_raw) if pid_raw is not None else None,
            product_token=str(entry["product_token"]),
            form=str(entry["form"]),
            dtype=str(entry["dtype"]),
            size=str(entry["size"]),
            owner=str(entry["owner"]),
            test_producer=str(entry["test_producer"]),
            notes=str(entry.get("notes", "")),
        )
    if tuple(specs.keys()) != SHARED_INPUT_ORDER:
        raise ValueError(
            f"Shared input contract keys {tuple(specs.keys())} do not match required contract order {SHARED_INPUT_ORDER}"
        )

    slot_req: Dict[str, Dict[str, Tuple[str, ...]]] = {}
    for slot_name, mapping in raw["slot_required_inputs"].items():
        slot_req[str(slot_name)] = {}
        for sw_val, req_list in mapping.items():
            if not isinstance(req_list, list):
                raise TypeError(
                    f"Slot {slot_name!r}={sw_val!r} must map to a list of shared-input keys, got {type(req_list).__name__}"
                )
            req_tup = tuple(str(x) for x in req_list)
            for rk in req_tup:
                if rk not in specs:
                    raise ValueError(f"Slot {slot_name!r}={sw_val!r} references unknown shared input {rk!r}")
            slot_req[str(slot_name)][str(sw_val)] = req_tup
    return specs, slot_req


SHARED_INPUT_CONTRACTS, SLOT_REQUIRED_INPUTS = _build_shared_input_contracts()


def assert_not_single_frame_grain_split(
    split: Optional[GrainSplitFrame],
    *,
    frame_idx: Optional[int] = None,
) -> None:
    """Owner Change #18 hard guard: single-frame grain split is NEVER allowed anywhere in TD, not even as fallback."""
    if split is None:
        raise MissingSharedProductError(
            f"Missing required shared product 'grain_split_multiframe' for frame {frame_idx}."
        )
    tag_low = str(getattr(split, "separator_tag", "") or "").lower()
    law_low = str(getattr(split, "split_law", "") or "").lower()
    mode_low = str(getattr(split, "separator_mode", "") or "").lower()
    for tok in SINGLE_FRAME_FORBIDDEN_TOKENS:
        if tok in tag_low or tok in law_low or tok in mode_low:
            raise MissingSharedProductError(
                f"Forbidden single-frame grain split rejected for frame {split.frame_idx} "
                f"(separator_tag={split.separator_tag!r}, split_law={getattr(split, 'split_law', '')!r}, "
                f"separator_mode={getattr(split, 'separator_mode', '')!r}). "
                "Owner Change #18: TD NEVER uses single-frame grain split, not even as a fallback; "
                f"supply {VPV_MULTIFRAME_SEPARATOR_NAME} (commit {VPV_MULTIFRAME_SEPARATOR_COMMIT})."
            )
    if "single" in mode_low:
        raise MissingSharedProductError(
            f"Forbidden single-frame separator_mode rejected for frame {split.frame_idx} "
            f"(separator_mode={getattr(split, 'separator_mode', '')!r}). "
            "Owner Change #18: TD NEVER uses single-frame grain split, not even as a fallback."
        )


def assert_multiframe_grain_split(
    split: Optional[GrainSplitFrame],
    *,
    frame_idx: Optional[int] = None,
    require_commit: Optional[str] = VPV_MULTIFRAME_SEPARATOR_COMMIT,
) -> None:
    """Strict MAIN-column check (Owner Change #18): requires real VP-V multi-frame luma-only separator files."""
    assert_not_single_frame_grain_split(split, frame_idx=frame_idx)
    assert split is not None
    if split.clean_y is None or split.grain_y is None:
        raise MissingSharedProductError(
            f"Incomplete shared product 'grain_split_multiframe' for frame {split.frame_idx}: "
            "both clean_y and grain_y are required."
        )
    tag_raw = str(getattr(split, "separator_tag", "") or "").strip()
    law_raw = str(getattr(split, "split_law", "") or "").strip()
    if not tag_raw:
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} has blank separator_tag (M15)."
        )
    if not law_raw:
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} has blank split_law (M15)."
        )
    tag_low = tag_raw.lower()
    law_low = law_raw.lower()
    if "known_paired" in tag_low or "known_paired" in law_low:
        raise MissingSharedProductError(
            f"MAIN column rejects known_paired split for frame {split.frame_idx} "
            f"(separator_tag={split.separator_tag!r}, split_law={getattr(split, 'split_law', '')!r}); "
            "known-grain files belong strictly in the side column."
        )
    is_mf = law_low == VPV_MULTIFRAME_SPLIT_LAW_TAG.lower()
    if not is_mf:
        raise MissingSharedProductError(
            f"MAIN column requires shared product 'grain_split_multiframe' from {VPV_MULTIFRAME_SEPARATOR_NAME} "
            f"(split_law={VPV_MULTIFRAME_SPLIT_LAW_TAG!r}, commit {VPV_MULTIFRAME_SEPARATOR_COMMIT}), "
            f"but frame {split.frame_idx} has separator_tag={split.separator_tag!r}, "
            f"split_law={getattr(split, 'split_law', '')!r}. Known-grain files belong strictly in the side column."
        )
    if split.clean_uv is not None or split.grain_uv is not None:
        raise MissingSharedProductError(
            f"VP-V multi-frame grain separator is strictly luma-only ({VPV_MULTIFRAME_LUMA_ONLY_CITATION}), "
            f"but frame {split.frame_idx} supplied non-None clean_uv/grain_uv!"
        )
    if require_commit:
        commit_val = str(getattr(split, "separator_commit", "") or "").strip()
        exp_commit = str(require_commit).strip()
        if not commit_val or commit_val != exp_commit:
            raise MissingSharedProductError(
                f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} has invalid "
                f"separator_commit provenance {commit_val!r} (expected exact {exp_commit!r})."
            )
    sep_mode = str(getattr(split, "separator_mode", "") or "").strip()
    if not sep_mode or "single" in sep_mode.lower() or sep_mode.lower() in ("singleframe", "single-frame", "single_frame"):
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} is missing valid multi-frame "
            f"separator_mode provenance (got {sep_mode!r})."
        )
    nb_used = int(getattr(split, "neighbours_used", 0))
    back_f = int(getattr(split, "back_frames", 0))
    ahead_f = int(getattr(split, "ahead_frames", 0))
    if back_f < 0 or ahead_f < 0:
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} has negative "
            f"back_frames={back_f} or ahead_frames={ahead_f} (M15)."
        )
    if nb_used <= 0:
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} reports neighbours_used={nb_used} "
            "(must be > 0 to prove multi-frame temporal separation, not a relabeled single-frame/known split)."
        )
    if (back_f + ahead_f) <= 0 or nb_used > (back_f + ahead_f):
        raise MissingSharedProductError(
            f"Shared product 'grain_split_multiframe' for frame {split.frame_idx} reports inconsistent "
            f"neighbours_used={nb_used} vs back_frames({back_f}) + ahead_frames({ahead_f}) (M15)."
        )


def assert_multiframe_chroma_grain_split(
    split: Optional[GrainSplitFrame],
    *,
    frame_idx: Optional[int] = None,
    require_commit: Optional[str] = VPV_MULTIFRAME_SEPARATOR_COMMIT,
) -> GrainSplitFrame:
    """Strict Entry #37 check for multi-frame chroma grain separation (`grain_split_chroma_multiframe`)."""
    if split is None or not isinstance(split, GrainSplitFrame):
        raise MissingSharedProductError(
            f"Entry #37 chroma requires a valid multi-frame GrainSplitFrame in "
            f"'grain_split_chroma_multiframe' for frame {frame_idx}, got {type(split).__name__}."
        )
    assert_not_single_frame_grain_split(split, frame_idx=frame_idx)
    tag_raw = str(getattr(split, "separator_tag", "") or "").strip()
    law_raw = str(getattr(split, "split_law", "") or "").strip()
    if not tag_raw or not law_raw:
        raise MissingSharedProductError(
            f"Entry #37 chroma split for frame {frame_idx} has blank separator_tag ({tag_raw!r}) or split_law ({law_raw!r})."
        )
    if "known_paired" in tag_raw.lower() or "known_paired" in law_raw.lower():
        raise MissingSharedProductError(
            f"Entry #37 chroma rejects known_paired split for frame {frame_idx} "
            f"(separator_tag={tag_raw!r}, split_law={law_raw!r})."
        )
    if law_raw.lower() != VPV_MULTIFRAME_SPLIT_LAW_TAG.lower():
        raise MissingSharedProductError(
            f"Entry #37 chroma requires split_law={VPV_MULTIFRAME_SPLIT_LAW_TAG!r} at frame {frame_idx}, got {law_raw!r}."
        )
    if require_commit:
        commit_val = str(getattr(split, "separator_commit", "") or "").strip()
        exp_commit = str(require_commit).strip()
        if not commit_val or commit_val != exp_commit:
            raise MissingSharedProductError(
                f"Entry #37 chroma split for frame {frame_idx} has invalid separator_commit {commit_val!r} "
                f"(expected exact {exp_commit!r})."
            )
    sep_mode = str(getattr(split, "separator_mode", "") or "").strip()
    if not sep_mode or "single" in sep_mode.lower():
        raise MissingSharedProductError(
            f"Entry #37 chroma split for frame {frame_idx} has invalid separator_mode {sep_mode!r}."
        )
    nb_used = int(getattr(split, "neighbours_used", 0))
    back_f = int(getattr(split, "back_frames", 0))
    ahead_f = int(getattr(split, "ahead_frames", 0))
    if back_f < 0 or ahead_f < 0 or nb_used <= 0 or (back_f + ahead_f) <= 0 or nb_used > (back_f + ahead_f):
        raise MissingSharedProductError(
            f"Entry #37 chroma split for frame {frame_idx} requires valid multi-frame counts "
            f"(got neighbours_used={nb_used}, back_frames={back_f}, ahead_frames={ahead_f})."
        )
    if split.clean_uv is None or split.grain_uv is None:
        raise MissingSharedProductError(
            f"Entry #37 chroma split for frame {frame_idx} requires non-None clean_uv and grain_uv."
        )
    return split


def assert_entry37_chroma_detail_allowed(source: Any, cur_idx: int) -> Tuple[GrainSplitFrame, Any]:
    """H5 hard gate: refuse legacy `chroma_detail=True` raw OR `known_paired` bypass unless full Entry #37
    multi-frame chroma separation guards pass."""
    cgs_raw = get_source_shared_input(source, "grain_split_chroma_multiframe", int(cur_idx))
    if cgs_raw is None:
        raise MissingSharedProductError(
            f"Legacy chroma_detail=True is locked behind Entry #37: missing required shared input "
            f"'grain_split_chroma_multiframe' at frame {cur_idx} (no raw or known_paired bypass allowed)."
        )
    if hasattr(cgs_raw, "get") and not isinstance(cgs_raw, GrainSplitFrame):
        cgs_cur = cgs_raw.get(int(cur_idx))
        if cgs_cur is None:
            cgs_cur = cgs_raw.get(str(int(cur_idx)))
    else:
        cgs_cur = cgs_raw
    cgs_valid = assert_multiframe_chroma_grain_split(cgs_cur, frame_idx=cur_idx)
    if get_source_shared_input(source, "keyframe_distance", int(cur_idx)) is None:
        raise MissingSharedProductError(
            f"Legacy chroma_detail=True requires Entry #37 'keyframe_distance' at frame {cur_idx}."
        )
    if get_source_shared_input(source, "coding_evidence", int(cur_idx)) is None:
        raise MissingSharedProductError(
            f"Legacy chroma_detail=True requires Entry #37 'coding_evidence' at frame {cur_idx}."
        )
    cg = get_source_shared_input(source, "chroma_grid", int(cur_idx))
    if cg is None:
        cg = getattr(source, "chroma_grid", None)
    if cg is None or not bool(getattr(cg, "is_known", False)):
        raise MissingSharedProductError(
            f"Legacy chroma_detail=True requires known Entry #37 'chroma_grid' (allowlisted subsampling & siting) "
            f"at frame {cur_idx}, got {cg!r}."
        )
    return cgs_valid, cg


def validate_blur_width_cells(
    x: Any,
    *,
    expected_shape: Optional[Tuple[int, int]] = None,
) -> Dict[str, Any]:
    """Entry #36 fail-closed validator for per-16px-cell `blur_width` shared input.

    Accepts either:
      - `CellBlurGrid` (duck-typed via `cell_px`, `width_px`, `confidence`, `valid`), OR
      - `(CH, CW, 2)` float array / torch.Tensor storing `[typical_width_px, confidence]`.
    Enforces:
      - `cell_px == 16` for `CellBlurGrid`;
      - optional `expected_shape == (CH, CW)` cell-grid check (M17);
      - rejection of boolean dtypes (M17);
      - unknown cells MUST carry `width_px = NaN` and `confidence = 0.0` (never masquerading as sharp!);
      - finite `width_px >= 0.0` (no negative or +/-inf widths);
      - `confidence` finite and strictly in `[0.0, 1.0]`.
    """
    if x is None:
        raise MissingSharedProductError("Missing required shared input 'blur_width'.")

    # Duck-typed stations.blur_width.CellBlurGrid
    if all(hasattr(x, attr) for attr in ("cell_px", "width_px", "confidence", "valid")):
        cpx = getattr(x, "cell_px")
        if isinstance(cpx, bool) or not isinstance(cpx, (int, np.integer)) or int(cpx) != 16:
            raise ValueError(f"blur_width CellBlurGrid must use 16-px cells (cell_px=16), got {cpx!r}")
        w_raw = getattr(x, "width_px")
        c_raw = getattr(x, "confidence")
        w_np_raw = w_raw.detach().cpu().numpy() if torch.is_tensor(w_raw) else np.asarray(w_raw)
        c_np_raw = c_raw.detach().cpu().numpy() if torch.is_tensor(c_raw) else np.asarray(c_raw)
        if w_np_raw.dtype == np.bool_ or not np.issubdtype(w_np_raw.dtype, np.number):
            raise ValueError(f"blur_width CellBlurGrid width_px must have numeric dtype, got {w_np_raw.dtype}")
        if c_np_raw.dtype == np.bool_ or not np.issubdtype(c_np_raw.dtype, np.number):
            raise ValueError(f"blur_width CellBlurGrid confidence must have numeric dtype, got {c_np_raw.dtype}")
        w_arr = w_np_raw.astype(np.float64, copy=False)
        c_arr = c_np_raw.astype(np.float64, copy=False)
        v_arr = np.asarray(getattr(x, "valid"), dtype=bool)
        if w_arr.ndim != 2 or w_arr.size == 0:
            raise ValueError(f"blur_width CellBlurGrid width_px must be non-empty 2D, got shape {w_arr.shape}")
        if c_arr.shape != w_arr.shape or v_arr.shape != w_arr.shape:
            raise ValueError(
                f"blur_width CellBlurGrid shape mismatch: width={w_arr.shape}, conf={c_arr.shape}, valid={v_arr.shape}"
            )
        if expected_shape is not None and (int(w_arr.shape[0]), int(w_arr.shape[1])) != (int(expected_shape[0]), int(expected_shape[1])):
            raise ValueError(
                f"blur_width CellBlurGrid shape {w_arr.shape} != expected_shape {tuple(expected_shape)}"
            )
        if np.any((~v_arr) & (~np.isnan(w_arr))):
            raise ValueError(
                "Invalid blur_width CellBlurGrid: valid=False cell carries non-NaN width_px "
                "(Entry #36: unknown cells must stay NaN, never masquerading as sharp!)."
            )
        if np.any((~v_arr) & (c_arr > 0.0)):
            raise ValueError("Invalid blur_width CellBlurGrid: valid=False cell has confidence > 0.0.")
        if np.any(v_arr & (~np.isfinite(w_arr))):
            raise ValueError("Invalid blur_width CellBlurGrid: valid=True cell has non-finite width_px.")
        if np.any(v_arr & (w_arr < 0.0)):
            raise ValueError("Invalid blur_width CellBlurGrid: negative width_px is forbidden.")
        if np.any((~np.isfinite(c_arr)) | (c_arr < 0.0) | (c_arr > 1.0)):
            raise ValueError("Invalid blur_width CellBlurGrid: confidence must be finite and in [0.0, 1.0].")
        return {
            "shape": (int(w_arr.shape[0]), int(w_arr.shape[1])),
            "cell_px": 16,
            "valid_cells": int(np.count_nonzero(v_arr)),
            "unknown_cells": int(np.count_nonzero(~v_arr)),
        }

    # (CH, CW, 2) numpy array or torch tensor
    if torch.is_tensor(x):
        arr = x.detach().cpu().numpy()
    elif isinstance(x, np.ndarray):
        arr = x
    else:
        raise ValueError(
            f"Invalid blur_width payload type {type(x).__name__}; expected (CH, CW, 2) array/tensor or CellBlurGrid."
        )

    if arr.ndim != 3 or arr.shape[2] != 2 or arr.shape[0] <= 0 or arr.shape[1] <= 0:
        raise ValueError(
            f"blur_width grid must have non-empty shape (CH, CW, 2) for (typical_width_px, confidence), got {arr.shape}"
        )
    if expected_shape is not None and (int(arr.shape[0]), int(arr.shape[1])) != (int(expected_shape[0]), int(expected_shape[1])):
        raise ValueError(
            f"blur_width grid shape {(int(arr.shape[0]), int(arr.shape[1]))} != expected_shape {tuple(expected_shape)}"
        )
    if arr.dtype == np.bool_ or not np.issubdtype(arr.dtype, np.number):
        raise ValueError(f"blur_width grid must have numeric dtype, got {arr.dtype}")

    w_arr = arr[:, :, 0].astype(np.float64, copy=False)
    c_arr = arr[:, :, 1].astype(np.float64, copy=False)

    if np.any(np.isinf(w_arr)):
        raise ValueError("Invalid blur_width grid: width_px contains +/-inf.")
    finite_w = ~np.isnan(w_arr)
    if np.any(finite_w & (w_arr < 0.0)):
        raise ValueError("Invalid blur_width grid: negative width_px is forbidden.")
    if np.any((~np.isfinite(c_arr)) | (c_arr < 0.0) | (c_arr > 1.0)):
        raise ValueError("Invalid blur_width grid: confidence must be finite and in [0.0, 1.0].")
    if np.any(np.isnan(w_arr) & (c_arr > 0.0)):
        raise ValueError("Invalid blur_width grid: unknown (NaN) width_px cell carries positive confidence.")

    return {
        "shape": (int(arr.shape[0]), int(arr.shape[1])),
        "cell_px": 16,
        "valid_cells": int(np.count_nonzero(finite_w)),
        "unknown_cells": int(np.count_nonzero(~finite_w)),
    }


def required_inputs_for_switches(
    switches: Dict[str, Any],
    *,
    slot_filter: Optional[Sequence[str]] = None,
) -> List[Tuple[str, str, str]]:
    """Return list of `(slot_name, active_value_label, product_key)` required by active slots in `switches`."""
    want_slots = set(slot_filter) if slot_filter is not None else None
    reqs: List[Tuple[str, str, str]] = []

    def _wanted(slot_name: str) -> bool:
        return want_slots is None or slot_name in want_slots

    if _wanted("chooser"):
        ch_val = str(switches.get("chooser", "nearest"))
        for pk in SLOT_REQUIRED_INPUTS["chooser"].get(ch_val, ()):
            reqs.append(("chooser", ch_val, pk))

    if _wanted("carry"):
        ca_val = str(switches.get("carry", "none"))
        for pk in SLOT_REQUIRED_INPUTS["carry"].get(ca_val, ()):
            reqs.append(("carry", ca_val, pk))

    if _wanted("motion_dial"):
        md_raw = switches.get("motion_dial", "none")
        if isinstance(md_raw, (list, tuple, set)):
            md_modes = [str(x).strip() for x in md_raw if str(x).strip() and str(x).strip() != "none"]
            md_vals = md_modes if md_modes else ["none"]
        else:
            md_str = str(md_raw).strip()
            md_vals = [p.strip() for p in md_str.split("+") if p.strip()] if "+" in md_str else [md_str]
        seen_md_pks = set()
        for md_val in md_vals:
            for pk in SLOT_REQUIRED_INPUTS["motion_dial"].get(md_val, ()):
                if pk not in seen_md_pks:
                    seen_md_pks.add(pk)
                    reqs.append(("motion_dial", md_val, pk))

    if _wanted("protect"):
        for pflag, pk_tuple in SLOT_REQUIRED_INPUTS["protect"].items():
            if bool(switches.get(pflag, False)):
                for pk in pk_tuple:
                    reqs.append(("protect", pflag, pk))

    if _wanted("chroma"):
        cm_val = str(switches.get("chroma", "none"))
        for pk in SLOT_REQUIRED_INPUTS.get("chroma", {}).get(cm_val, ()):
            reqs.append(("chroma", cm_val, pk))

    if _wanted("pulse"):
        pl_val = str(switches.get("pulse", "none"))
        for pk in SLOT_REQUIRED_INPUTS.get("pulse", {}).get(pl_val, ()):
            reqs.append(("pulse", pl_val, pk))

    if _wanted("after"):
        af_val = str(switches.get("after", "none"))
        for pk in SLOT_REQUIRED_INPUTS["after"].get(af_val, ()):
            reqs.append(("after", af_val, pk))

    return reqs


def get_source_shared_input(
    source: Any,
    product_key: str,
    cur_idx: int,
    *,
    motion_source: Optional[str] = None,
) -> Any:
    """Read a declared shared input product from `source` (returns None if absent, NEVER recomputes)."""
    if product_key not in SHARED_INPUT_CONTRACTS:
        raise KeyError(f"Unknown shared input product key: {product_key!r}")

    forced_missing = getattr(source, "missing_shared_inputs", None)
    if forced_missing is not None and product_key in forced_missing:
        return None

    shared_fn = getattr(source, "shared_input", None)
    if callable(shared_fn):
        val = shared_fn(product_key, int(cur_idx))
        if val is not None:
            return val

    if product_key == "cuts":
        cuts = getattr(source, "cuts", None)
        return cuts if cuts is not None else None

    if product_key == "grain_split_multiframe":
        gs_fn = getattr(source, "grain_split", None)
        if not callable(gs_fn):
            return None
        sp = gs_fn(int(cur_idx))
        if sp is None or sp.clean_y is None or sp.grain_y is None:
            return None
        assert_not_single_frame_grain_split(sp, frame_idx=cur_idx)
        return sp

    if product_key == "thing_numbers":
        tl_fn = getattr(source, "thing_labels", None)
        return tl_fn(int(cur_idx)) if callable(tl_fn) else None

    if product_key == "coding_evidence":
        fq_fn = getattr(source, "frame_quality", None)
        if callable(fq_fn):
            fq = fq_fn(int(cur_idx))
            if fq is not None:
                return fq
        ce_fn = getattr(source, "expected_coding_error", None)
        if callable(ce_fn):
            ce = ce_fn(int(cur_idx))
            if ce is not None:
                return ce
        return None

    if product_key == "brightness_change":
        bc_fn = getattr(source, "brightness_change", None)
        if callable(bc_fn):
            return bc_fn(int(cur_idx))
        return None

    if product_key == "motion_trust":
        mu_fn = getattr(source, "motion_uncertainty", None)
        if callable(mu_fn):
            lo = int(getattr(source, "lo", cur_idx))
            hi = int(getattr(source, "hi", cur_idx))
            probes = (str(motion_source),) if motion_source is not None else ("exact", "ours", "raw_nvidia")
            for cand_k in (int(cur_idx), int(cur_idx) - 1):
                if lo <= cand_k < hi:
                    for ms_probe in probes:
                        try:
                            u = mu_fn(cand_k, ms_probe)
                            if u is not None:
                                return u
                        except MissingSharedProductError:
                            continue
        return None

    # face_mask, blur_width, edge_map, layer_behind, keyframe_distance, grain_split_chroma_multiframe
    # MUST come explicitly from shared_input(...)
    return None


def validate_slot_shared_inputs(
    source: Any,
    cur_idx: int,
    switches: Dict[str, Any],
    *,
    slot_filter: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Fail-closed validation of all shared input products required by active slots.

    Raises `MissingSharedProductError` naming the exact missing product key, its VP-V product name,
    and which active slot required it. Returns a dict of loaded shared inputs when all are present.
    """
    loaded: Dict[str, Any] = {}
    ms_opt = switches.get("motion_source")
    ms_arg = str(ms_opt) if ms_opt is not None else None
    exp_blur_shape: Optional[Tuple[int, int]] = None
    for slot_name, active_val, pk in required_inputs_for_switches(switches, slot_filter=slot_filter):
        if pk in loaded:
            continue
        val = get_source_shared_input(source, pk, int(cur_idx), motion_source=ms_arg)
        if val is None:
            spec = SHARED_INPUT_CONTRACTS[pk]
            raise MissingSharedProductError(
                f"Missing required shared input product {pk!r} ({spec.product_name}, owner={spec.owner}) "
                f"for active slot {slot_name!r}={active_val!r} at frame {cur_idx}. "
                f"TD never computes {pk!r} privately; test producer: {spec.test_producer}."
            )
        if pk == "blur_width":
            if exp_blur_shape is None:
                gs_fn = getattr(source, "grain_split", None)
                if callable(gs_fn):
                    try:
                        sp_ref = gs_fn(int(cur_idx))
                    except Exception:
                        sp_ref = None
                    if sp_ref is not None and getattr(sp_ref, "clean_y", None) is not None:
                        H4_r, W4_r = int(sp_ref.clean_y.shape[-2]), int(sp_ref.clean_y.shape[-1])
                        exp_blur_shape = ((H4_r + 15) // 16, (W4_r + 15) // 16)
            validate_blur_width_cells(val, expected_shape=exp_blur_shape)
        loaded[pk] = val
    return loaded


def format_shared_inputs_markdown_table(keys: Optional[Iterable[str]] = None) -> str:
    """Format the 13 shared input contracts as a Markdown table."""
    selected = list(keys) if keys is not None else list(SHARED_INPUT_ORDER)
    lines = [
        "| # | Input Key | Product Name | Form & Dtype | Resolution / Size | Product Owner | Who Makes the Test File |",
        "|---:|---|---|---|---|---|---|",
    ]
    for idx, k in enumerate(selected, start=1):
        s = SHARED_INPUT_CONTRACTS[k]
        lines.append(
            f"| {idx} | `{s.key}` | {s.product_name} | {s.form} (`{s.dtype}`) | {s.size} | `{s.owner}` | {s.test_producer} |"
        )
    return "\n".join(lines)
