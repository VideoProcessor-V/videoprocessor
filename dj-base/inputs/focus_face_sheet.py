"""focus_face_sheet.py: Side-by-side contact sheet & quantitative diagnostics for Entry #34.

Reads dumped product `.bin` files verbatim via `focus_face_bridge.unpack_focus_map_bin` and
`focus_face_bridge.unpack_face_mask_bin` (NEVER recomputes!). Pure NumPy/OpenCV/stdlib
(zero PyTorch, zero CUDA, zero GPU).

Outputs:
  1. `inputs/sheets/focus_face_sheet.png` — 9-place, 4-column contact sheet (<= 1800 px wide):
     Picture | Focus Map (in_focus = 1 - defocus) | Focus Confidence | Face Mask (item 9)
  2. `inputs/sheets/focus_face_motion_blur_detail.png` — zoomed 4-place detail sheet
     (`Jockey_247`, `ReadySetGo_362`, `O04`, `O05`):
     Picture | Raw in_focus | Confidence | Confident-Only in_focus (conf >= 0.3)
  3. `inputs/sheets/focus_face_sheet_metrics.json` — full quantitative diagnostics per place,
     including face-vs-outside focus stats and owner-map foreground-vs-pan-background motion-blur
     leakage probe on `Jockey_247` & `ReadySetGo_362`.
"""
from __future__ import annotations

import argparse
from collections import OrderedDict
import io
import json
import os
import pickle
import sys
import zipfile
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import cv2
import numpy as np

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import focus_face_bridge as ffb

# Sheet layout constants matching dj-base/metrics.py (strictly <= 1800 px wide).
SHEET_MAX_W: int = 1800
PANEL_W: int = 436
GAP: int = 8
SHEET_W: int = 4 * PANEL_W + 5 * GAP  # 1784 px <= 1800 px

# Contract-derived focus thresholds (Rule 1 — strictly separated by physical quantity):
# - Confidence floor: FocusMap.h:60 (Params::minConfidence = 0.3).
CONF_MIN: float = ffb.FOCUS_MAP_MIN_CONFIDENCE
# - Edge-law sharp/defocused landmarks derived strictly from FocusMap.h:18, 64
#   (edgeLo = 0.05, edgeHi = 0.6, ratio(b) = 0.6 / b^2, in_focus = Ramp(ratio, edgeLo, edgeHi)):
#   * Sharp landmark: elementary 1/2 midpoint of [0, 1] (ratio = 0.325, b = sqrt(0.6 / 0.325) ~= 1.36 px).
#   * Defocused landmark: FocusMap.h:18 b = 2 px landmark (ratio = 0.6 / 2^2 = 0.15 -> Ramp = (0.15 - 0.05) / (0.6 - 0.05) = 2/11 ~= 0.1818).
FOCUS_DEFOCUS_B2_RATIO: float = ffb.FOCUS_EDGE_HI / (2.0 ** 2)  # 0.15 (FocusMap.h:18 b = 2 px)
IN_FOCUS_SHARP_MIN: float = 0.5
IN_FOCUS_SOFT_MAX: float = (FOCUS_DEFOCUS_B2_RATIO - ffb.FOCUS_EDGE_LO) / (ffb.FOCUS_EDGE_HI - ffb.FOCUS_EDGE_LO)
SHARP_SOFT_DERIVATION: str = (
    "IN_FOCUS_SHARP_MIN=0.5 (elementary midpoint of [0,1], b~=1.36px); "
    "IN_FOCUS_SOFT_MAX=(0.15-0.05)/(0.6-0.05)=2/11~=0.1818 (exact FocusMap.h:18,64 b=2px defocused landmark)."
)

# Existing dj-base owner-map directories (read-only) for zero-hardcoded-coordinate motion-blur probe.
OWNER_MAPS_V5_DIR: str = r"D:\codex\reviews-scratch\soft\owner\maps\v5"
REPAIR_FLD_DIR: str = r"D:\codex\reviews-scratch\soft\repair\fld"
# Exact station3_things_order.py:261 foreground cut threshold (ops.PLAIN_D0["tol"] = 3.0, 0.03 * |wa|).
OWNER_FG_TOL_PX: float = 3.0
OWNER_FG_REL_SLOPE: float = 0.03

_PT_DTYPE_MAP = {
    "HalfStorage": np.float16,
    "FloatStorage": np.float32,
    "DoubleStorage": np.float64,
    "IntStorage": np.int32,
    "LongStorage": np.int64,
    "ShortStorage": np.int16,
    "ByteStorage": np.uint8,
    "CharStorage": np.int8,
    "BoolStorage": np.bool_,
}


def _load_pt_numpy(path: str) -> Any:
    """Read a PyTorch zip `.pt` file into pure NumPy arrays with ZERO `torch` or CUDA import."""
    with zipfile.ZipFile(path, "r") as zf:
        names = zf.namelist()
        if not names:
            raise ValueError(f"Empty zip archive: {path}")
        prefix = names[0].split("/")[0]
        pkl_bytes = zf.read(f"{prefix}/data.pkl")

        def _rebuild_tensor_v2(storage, storage_offset, size, stride, _requires_grad, _backward_hooks):
            arr = storage[int(storage_offset) :]
            if len(size) == 0:
                return arr[:1].reshape(()).copy()
            itemsize = arr.dtype.itemsize
            byte_strides = tuple(int(s) * itemsize for s in stride)
            return np.lib.stride_tricks.as_strided(
                arr, shape=tuple(int(d) for d in size), strides=byte_strides
            ).copy()

        class _Unpickler(pickle.Unpickler):
            def find_class(self, module: str, name: str):
                if module == "torch._utils" and name == "_rebuild_tensor_v2":
                    return _rebuild_tensor_v2
                if module == "torch" and name in _PT_DTYPE_MAP:
                    return _PT_DTYPE_MAP[name]
                if module == "collections" and name == "OrderedDict":
                    return OrderedDict
                raise RuntimeError(f"Unsupported pickle symbol {module}.{name} in {path}")

            def persistent_load(self, pid: Any):
                tag, dtype, key, _loc, count = pid
                if tag != "storage":
                    raise RuntimeError(f"Unexpected persistent_load tag {tag!r} in {path}")
                raw = zf.read(f"{prefix}/data/{key}")
                return np.frombuffer(raw, dtype=dtype, count=int(count))

        return _Unpickler(io.BytesIO(pkl_bytes)).load()


def _percentiles_dict(vals: np.ndarray) -> Optional[Dict[str, float]]:
    if vals.size == 0:
        return None
    ps = np.percentile(vals.astype(np.float64), [10, 25, 50, 75, 90])
    return {
        "p10": round(float(ps[0]), 4),
        "p25": round(float(ps[1]), 4),
        "p50": round(float(ps[2]), 4),
        "p75": round(float(ps[3]), 4),
        "p90": round(float(ps[4]), 4),
    }


def _face_block_mask(boxes: Sequence[Mapping[str, float]], block_px: int, gw: int, gh: int) -> np.ndarray:
    """Boolean `(gh, gw)` mask of focus blocks overlapping any detected face box."""
    mask = np.zeros((gh, gw), dtype=bool)
    for b in boxes:
        bx0 = max(0, int(np.floor(float(b["x0"]) / block_px)))
        by0 = max(0, int(np.floor(float(b["y0"]) / block_px)))
        bx1 = min(gw, int(np.ceil(float(b["x1"]) / block_px)))
        by1 = min(gh, int(np.ceil(float(b["y1"]) / block_px)))
        if bx1 > bx0 and by1 > by0:
            mask[by0:by1, bx0:bx1] = True
    return mask


def resolve_race_film_k(place: Mapping[str, Any], frame_idx: int) -> int:
    """Resolve exact race film-frame index `k` for `(place, frame_idx)`.

    When `place` defines numeric `start_frame` and `spacing`, validates exact divisibility
    and computes `k = (frame_idx - start_frame) // spacing`; otherwise returns `int(frame_idx)`.
    Never hardcodes `k = 0`.
    """
    pid = str(place["id"])
    fi = int(frame_idx)
    if place.get("start_frame") is not None and place.get("spacing") is not None:
        sf = int(place["start_frame"])
        sp = int(place["spacing"])
        if sp <= 0:
            raise ValueError(f"Invalid non-positive spacing={sp} for place {pid!r}")
        delta = fi - sf
        if delta % sp != 0:
            raise ValueError(
                f"frame_idx={fi} for place {pid!r} is misaligned with "
                f"start_frame={sf}, spacing={sp} (remainder={delta % sp})"
            )
        return delta // sp
    return fi


def resolve_owner_map_path(
    place: Mapping[str, Any],
    frame_idx: int,
    owner_maps_dir: str = OWNER_MAPS_V5_DIR,
) -> Tuple[str, int]:
    """Resolve exact race owner-map path `<pid>_<k>.pt` and film-frame index `k`."""
    pid = str(place["id"])
    k = resolve_race_film_k(place, frame_idx)
    return os.path.join(owner_maps_dir, f"{pid}_{k}.pt"), k


def resolve_t2_mask_path(
    place: Mapping[str, Any],
    frame_idx: int,
    t2_dir: str = REPAIR_FLD_DIR,
) -> Tuple[str, int]:
    """Resolve exact `T2_v5` thing-label path for `(place, frame_idx)` and film-frame index `k`."""
    pid = str(place["id"])
    k = resolve_race_film_k(place, frame_idx)
    return os.path.join(t2_dir, f"T2_v5_{pid}_{k}_3.0_0.04_3.0_0.03_24_1.5.pt"), k


def _compute_motion_blur_leakage_probe(
    place_id: str,
    full_w: int,
    full_h: int,
    fm: Mapping[str, Any],
    owner_maps_dir: str = OWNER_MAPS_V5_DIR,
    repair_fld_dir: str = REPAIR_FLD_DIR,
    *,
    place: Optional[Mapping[str, Any]] = None,
    frame_idx: Optional[int] = None,
) -> Dict[str, Any]:
    """Measure foreground (moving rider/horse) vs background (camera-panned wall) focus-map stats
    using the existing `dj-base` stored owner maps (ZERO hardcoded clip coordinates or frame index)."""
    place_rec: Mapping[str, Any] = place if place is not None else {"id": place_id}
    if frame_idx is not None:
        fi = int(frame_idx)
    elif place is not None and place.get("sheet_frame_idx") is not None:
        fi = int(place["sheet_frame_idx"])
    elif place is not None and place.get("start_frame") is not None:
        fi = int(place["start_frame"])
    else:
        raise ValueError(
            f"_compute_motion_blur_leakage_probe({place_id!r}) requires frame_idx or place with "
            "sheet_frame_idx/start_frame (never hardcodes k=0)"
        )
    om_path, resolved_k = resolve_owner_map_path(place_rec, fi, owner_maps_dir=owner_maps_dir)
    t2_path, _ = resolve_t2_mask_path(place_rec, fi, t2_dir=repair_fld_dir)
    in_focus = fm["in_focus"]
    conf = fm["confidence"]
    valid = fm["valid"]
    gh, gw = int(fm["gh"]), int(fm["gw"])
    block_px = int(fm["block_px"])
    expected_half = (full_h // 2, full_w // 2)
    conf_mask = valid & (conf >= np.float32(CONF_MIN))

    def _summarize_split(
        fg_half: np.ndarray,
        source_label: str,
        finite_half: Optional[np.ndarray] = None,
    ) -> Dict[str, Any]:
        if fg_half.shape != expected_half:
            return {
                "status": f"shape_mismatch (got {tuple(fg_half.shape)}, expected {expected_half})",
                "source": source_label,
            }
        if finite_half is not None:
            if finite_half.shape != expected_half:
                return {
                    "status": f"shape_mismatch (finite_half={tuple(finite_half.shape)}, expected {expected_half})",
                    "source": source_label,
                }
            fin_mask = finite_half.astype(bool)
        else:
            fin_mask = np.ones(expected_half, dtype=bool)

        # Map half-res (H/2, W/2) finite & foreground masks onto focus block grid (gh, gw).
        # Require finite_frac >= FocusMap::Params::minCoverage (0.5) so non-finite/NaN blocks
        # are excluded from BOTH fg_blk and bg_blk (never silently counted as background).
        hh, hw = expected_half
        hb = max(1, block_px // 2)
        finite_frac = np.zeros((gh, gw), dtype=np.float64)
        fg_frac = np.zeros((gh, gw), dtype=np.float64)
        bg_frac = np.zeros((gh, gw), dtype=np.float64)
        fg_counts = np.zeros((gh, gw), dtype=np.int64)
        enough_finite = np.zeros((gh, gw), dtype=bool)
        for by in range(gh):
            y0 = by * hb
            y1 = min(hh, (by + 1) * hb)
            if y1 <= y0:
                continue
            for bx in range(gw):
                x0 = bx * hb
                x1 = min(hw, (bx + 1) * hb)
                if x1 <= x0:
                    continue
                fin_sub = fin_mask[y0:y1, x0:x1]
                fg_sub = fg_half[y0:y1, x0:x1]
                tot_cnt = int(fin_sub.size)
                fin_cnt = int(fin_sub.sum())
                finite_frac[by, bx] = fin_cnt / float(tot_cnt)
                if fin_cnt > 0 and float(fin_cnt) >= ffb.FOCUS_MAP_MIN_COVERAGE * float(tot_cnt):
                    enough_finite[by, bx] = True
                if fin_cnt > 0:
                    fg_cnt = int((fg_sub & fin_sub).sum())
                    bg_cnt = int((fin_sub & (~fg_sub)).sum())
                    fg_counts[by, bx] = fg_cnt
                    fg_frac[by, bx] = fg_cnt / float(fin_cnt)
                    bg_frac[by, bx] = bg_cnt / float(fin_cnt)

        excluded_nonfinite_blocks = int((conf_mask & (~enough_finite)).sum())

        # Pure foreground (>= 50% of finite pixels fg) vs pure background (0% fg / 100% bg among finite pixels)
        fg_blk = conf_mask & enough_finite & (fg_frac >= 0.5)
        bg_blk = conf_mask & enough_finite & (fg_counts == 0) & (bg_frac >= 1.0)
        fg_vals = in_focus[fg_blk]
        bg_vals = in_focus[bg_blk]
        fg_vals = fg_vals[np.isfinite(fg_vals)]
        bg_vals = bg_vals[np.isfinite(bg_vals)]

        fg_mean = float(fg_vals.mean()) if fg_vals.size > 0 else None
        bg_mean = float(bg_vals.mean()) if bg_vals.size > 0 else None
        return {
            "source": source_label,
            "fg_confident_blocks": int(fg_vals.size),
            "bg_confident_blocks": int(bg_vals.size),
            "excluded_nonfinite_blocks": excluded_nonfinite_blocks,
            "fg_mean_in_focus": round(fg_mean, 4) if fg_mean is not None else None,
            "fg_median_in_focus": round(float(np.median(fg_vals)), 4) if fg_vals.size > 0 else None,
            "fg_sharp_frac": round(float((fg_vals >= IN_FOCUS_SHARP_MIN).mean()), 4) if fg_vals.size > 0 else None,
            "fg_soft_frac": round(float((fg_vals <= IN_FOCUS_SOFT_MAX).mean()), 4) if fg_vals.size > 0 else None,
            "bg_mean_in_focus": round(bg_mean, 4) if bg_mean is not None else None,
            "bg_median_in_focus": round(float(np.median(bg_vals)), 4) if bg_vals.size > 0 else None,
            "bg_sharp_frac": round(float((bg_vals >= IN_FOCUS_SHARP_MIN).mean()), 4) if bg_vals.size > 0 else None,
            "bg_soft_frac": round(float((bg_vals <= IN_FOCUS_SOFT_MAX).mean()), 4) if bg_vals.size > 0 else None,
            "fg_minus_bg_mean_in_focus": (
                round(fg_mean - bg_mean, 4) if (fg_mean is not None and bg_mean is not None) else None
            ),
        }

    def _upsample_bilinear_2ch(arr_2hw: np.ndarray, dst_h: int, dst_w: int) -> np.ndarray:
        c0 = cv2.resize(arr_2hw[0].astype(np.float32), (dst_w, dst_h), interpolation=cv2.INTER_LINEAR)
        c1 = cv2.resize(arr_2hw[1].astype(np.float32), (dst_w, dst_h), interpolation=cv2.INTER_LINEAR)
        return np.stack([c0, c1], axis=0)

    result: Dict[str, Any] = {"place_id": place_id, "frame_idx": fi, "film_k": int(resolved_k)}

    if os.path.isfile(om_path):
        try:
            om = _load_pt_numpy(om_path)
            va = om["va"].astype(np.float32)
            vb = om["vb"].astype(np.float32)
            wa_raw = om["wa"].astype(np.float32)
            wb_raw = om["wb"].astype(np.float32)
            q_raw = om["q"].astype(np.float32)
            hh, hw = expected_half
            exp_coarse = (hh // 4, hw // 4)
            if (
                (hh % 4) != 0
                or (hw % 4) != 0
                or va.shape != (2, hh, hw)
                or vb.shape != (2, hh, hw)
                or wa_raw.shape != (2, exp_coarse[0], exp_coarse[1])
                or wb_raw.shape != (2, exp_coarse[0], exp_coarse[1])
                or q_raw.shape != exp_coarse
            ):
                result["owner_map_v5"] = {
                    "status": (
                        f"shape_mismatch (va={tuple(va.shape)}, vb={tuple(vb.shape)}, "
                        f"wa={tuple(wa_raw.shape)}, wb={tuple(wb_raw.shape)}, q={tuple(q_raw.shape)}, "
                        f"expected half={(2, hh, hw)}, coarse={exp_coarse})"
                    ),
                    "source": om_path,
                }
            else:
                wa = _upsample_bilinear_2ch(wa_raw, hh, hw)
                wb = _upsample_bilinear_2ch(wb_raw, hh, hw)
                # Exact ops.u4(P.q) nearest-neighbor 4x repeat (station3_things_order.py:262, zero bilinear smearing)
                q_up = np.repeat(np.repeat(q_raw, 4, axis=0), 4, axis=1)
                wa_norm = np.linalg.norm(wa, axis=0)
                d = np.minimum(np.linalg.norm(va - wa, axis=0), np.linalg.norm(vb - wb, axis=0))
                thr = OWNER_FG_TOL_PX + OWNER_FG_REL_SLOPE * wa_norm
                finite_px = np.isfinite(d) & np.isfinite(thr) & np.isfinite(q_up)
                fg_mask = finite_px & (d > thr) & (q_up > 0.0)
                bg_px = finite_px & (~fg_mask)
                split = _summarize_split(fg_mask, om_path, finite_half=finite_px)
                if "status" not in split:
                    wa_bg = wa_norm[bg_px]
                    split["bg_camera_pan_speed_4k_px_per_step"] = (
                        round(float(2.0 * np.median(wa_bg)), 2) if wa_bg.size > 0 else None
                    )
                    if bool(fg_mask.any()):
                        va_fg_norm = np.linalg.norm(va[:, fg_mask], axis=0)
                        va_fg_fin = va_fg_norm[np.isfinite(va_fg_norm)]
                        split["fg_speed_4k_px_per_step"] = (
                            round(float(2.0 * np.median(va_fg_fin)), 2) if va_fg_fin.size > 0 else None
                        )
                    else:
                        split["fg_speed_4k_px_per_step"] = None
                    split["status"] = "ok"
                result["owner_map_v5"] = split
        except Exception as exc:
            result["owner_map_v5"] = {"status": f"unavailable ({exc})", "source": om_path}
    else:
        result["owner_map_v5"] = {"status": f"unavailable (missing {om_path})", "source": om_path}

    if os.path.isfile(t2_path):
        try:
            t2 = _load_pt_numpy(t2_path)
            if t2.shape != expected_half:
                result["thing_labels_T2_v5"] = {
                    "status": f"shape_mismatch (got {tuple(t2.shape)}, expected {expected_half})",
                    "source": t2_path,
                }
            else:
                split_t2 = _summarize_split(t2 > 0, t2_path, finite_half=np.isfinite(t2))
                if "status" not in split_t2:
                    split_t2["status"] = "ok"
                result["thing_labels_T2_v5"] = split_t2
        except Exception as exc:
            result["thing_labels_T2_v5"] = {"status": f"unavailable ({exc})", "source": t2_path}
    else:
        result["thing_labels_T2_v5"] = {"status": f"unavailable (missing {t2_path})", "source": t2_path}

    return result


def _verify_optional_sibling_meta(
    meta_path: str,
    expected_product_id: int,
    expected_unit_version: int,
    place_id: str,
    stored_idx: int,
    width: int,
    height: int,
) -> Optional[Dict[str, Any]]:
    """If sibling `_meta.json` exists alongside `.bin`, strictly verify provenance (fail loudly on mismatch)."""
    if not os.path.isfile(meta_path):
        return None
    with open(meta_path, "r", encoding="utf-8") as fh:
        meta = json.load(fh)
    checks = [
        ("product_commit", ffb.VPV_PRODUCT_COMMIT),
        ("product_id", expected_product_id),
        ("unit_version", expected_unit_version),
        ("place_id", place_id),
        ("stored_idx", int(stored_idx)),
        ("width", int(width)),
        ("height", int(height)),
    ]
    for key, exp in checks:
        got = meta.get(key)
        if got != exp:
            raise ValueError(
                f"Provenance mismatch in {meta_path}: {key}={got!r} != expected {exp!r}"
            )
    return meta


def _compute_place_metrics(
    place: Mapping[str, Any],
    stored_idx: int,
    fm: Mapping[str, Any],
    face: Mapping[str, Any],
    focus_meta: Optional[Mapping[str, Any]] = None,
    face_meta: Optional[Mapping[str, Any]] = None,
    owner_maps_dir: str = OWNER_MAPS_V5_DIR,
    repair_fld_dir: str = REPAIR_FLD_DIR,
) -> Dict[str, Any]:
    """Compute quantitative diagnostics for one sheet place from unpacked product maps."""
    in_focus = fm["in_focus"]
    defocus = fm["defocus"]
    conf = fm["confidence"]
    valid = fm["valid"]
    gw, gh, block_px = int(fm["gw"]), int(fm["gh"]), int(fm["block_px"])
    total_blocks = gw * gh

    valid_blocks = int(valid.sum())
    conf_mask = valid & (conf >= np.float32(CONF_MIN))
    confident_blocks = int(conf_mask.sum())
    no_motion_blocks = int(((fm["flags"] & np.uint16(ffb.FOCUS_FLAG_NO_MOTION)) != 0).sum())

    prev_stored_idx: Optional[int] = None
    frame_step_gap: Optional[int] = None
    if focus_meta is not None:
        raw_prev = focus_meta.get("prev_stored_idx")
        prev_stored_idx = int(raw_prev) if raw_prev is not None else None
        raw_gap = focus_meta.get("frame_step_gap")
        if raw_gap is not None:
            frame_step_gap = int(raw_gap)
        elif prev_stored_idx is not None:
            frame_step_gap = int(stored_idx) - prev_stored_idx
    else:
        dump_fr = [int(x) for x in place.get("dump_frames", [])]
        if int(stored_idx) in dump_fr:
            pos = dump_fr.index(int(stored_idx))
            if pos > 0:
                prev_stored_idx = dump_fr[pos - 1]
                frame_step_gap = int(stored_idx) - prev_stored_idx

    valid_inf = in_focus[valid]
    conf_inf = in_focus[conf_mask]
    p_valid = _percentiles_dict(valid_inf)
    p_conf = _percentiles_dict(conf_inf)
    spatial_contrast = round(p_conf["p90"] - p_conf["p10"], 4) if p_conf is not None else None

    focus_stats: Dict[str, Any] = {
        "block_px": block_px,
        "gw": gw,
        "gh": gh,
        "total_blocks": total_blocks,
        "valid_blocks": valid_blocks,
        "valid_frac": round(valid_blocks / float(max(1, total_blocks)), 4),
        "confident_blocks": confident_blocks,
        "confident_frac": round(confident_blocks / float(max(1, total_blocks)), 4),
        "p2_p7_provided": False,
        "no_motion_blocks": no_motion_blocks,
        "prev_stored_idx": prev_stored_idx,
        "frame_step_gap": frame_step_gap,
        "motion_note": ffb.FOCUS_ZERO_MOTION_NOTE,
        "mean_in_focus_valid": round(float(valid_inf.mean()), 4) if valid_blocks > 0 else None,
        "mean_defocus_valid": round(float(defocus[valid].mean()), 4) if valid_blocks > 0 else None,
        "mean_confidence_valid": round(float(conf[valid].mean()), 4) if valid_blocks > 0 else None,
        "all_valid_in_focus_percentiles": p_valid,
        "confident_in_focus_percentiles": p_conf,
        "confident_spatial_contrast_p90_minus_p10": spatial_contrast,
        "confident_sharp_frac": (
            round(float((conf_inf >= IN_FOCUS_SHARP_MIN).mean()), 4) if confident_blocks > 0 else None
        ),
        "confident_soft_frac": (
            round(float((conf_inf <= IN_FOCUS_SOFT_MAX).mean()), 4) if confident_blocks > 0 else None
        ),
        "confident_mid_frac": (
            round(float(((conf_inf > IN_FOCUS_SOFT_MAX) & (conf_inf < IN_FOCUS_SHARP_MIN)).mean()), 4)
            if confident_blocks > 0
            else None
        ),
    }

    boxes = face["boxes"]
    if boxes:
        fmask = _face_block_mask(boxes, block_px, gw, gh)
        in_f = in_focus[conf_mask & fmask]
        out_f = in_focus[conf_mask & (~fmask)]
        in_mean = float(in_f.mean()) if in_f.size > 0 else None
        out_mean = float(out_f.mean()) if out_f.size > 0 else None
        focus_stats["face_roi_focus_stats"] = {
            "inside_face_confident_blocks": int(in_f.size),
            "outside_face_confident_blocks": int(out_f.size),
            "mean_in_focus_inside_face": round(in_mean, 4) if in_mean is not None else None,
            "mean_in_focus_outside_face": round(out_mean, 4) if out_mean is not None else None,
            "median_in_focus_inside_face": round(float(np.median(in_f)), 4) if in_f.size > 0 else None,
            "median_in_focus_outside_face": round(float(np.median(out_f)), 4) if out_f.size > 0 else None,
            "delta_inside_minus_outside": (
                round(in_mean - out_mean, 4) if (in_mean is not None and out_mean is not None) else None
            ),
        }
    else:
        focus_stats["face_roi_focus_stats"] = None

    cells = face["cells"]
    soft = face["soft"]
    face_stats = {
        "detector_ran": bool(face["detector_ran"]),
        "soft_mask_present": bool(face["soft_mask_present"]),
        "truncated": bool(face["truncated"]),
        "face_count": len(boxes),
        "top_score": round(max((float(b["score"]) for b in boxes), default=0.0), 4),
        "boxes": boxes,
        "nonzero_cell_frac": round(float((cells > 0).mean()), 4),
        "max_cell_conf": int(cells.max()) if cells.size > 0 else 0,
        "nonzero_soft_frac": round(float((soft > 0).mean()), 4),
    }

    entry: Dict[str, Any] = {
        "place_id": str(place["id"]),
        "group": str(place["group"]),
        "stored_idx": int(stored_idx),
        "width": int(place["width"]),
        "height": int(place["height"]),
        "bits": int(place["bits"]),
        "hdr": bool(place["hdr"]),
        "meta_verified": bool(focus_meta is not None and face_meta is not None),
        "focus_meta_verified": bool(focus_meta is not None),
        "face_meta_verified": bool(face_meta is not None),
        "focus_map": focus_stats,
        "face_mask": face_stats,
    }
    if str(place["group"]) == "races":
        entry["motion_blur_leakage_probe"] = _compute_motion_blur_leakage_probe(
            str(place["id"]),
            int(place["width"]),
            int(place["height"]),
            fm,
            owner_maps_dir=owner_maps_dir,
            repair_fld_dir=repair_fld_dir,
            place=place,
            frame_idx=stored_idx,
        )
    return entry


def _draw_top_bar(panel: np.ndarray, line1: str, line2: str = "") -> np.ndarray:
    bar_h = 34 if line2 else 20
    bar_h = min(bar_h, panel.shape[0])
    out = panel.copy()
    out[:bar_h, :] = (out[:bar_h, :].astype(np.float32) * 0.30).astype(np.uint8)
    cv2.putText(out, line1[:58], (6, 14), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (255, 255, 255), 1, cv2.LINE_AA)
    if line2 and bar_h >= 30:
        cv2.putText(out, line2[:64], (6, 29), cv2.FONT_HERSHEY_SIMPLEX, 0.35, (205, 235, 255), 1, cv2.LINE_AA)
    return out


def _render_focus_rgb(in_focus: np.ndarray, valid: np.ndarray, conf_mask: Optional[np.ndarray] = None) -> np.ndarray:
    u8 = np.clip(np.rint(in_focus * 255.0), 0.0, 255.0).astype(np.uint8)
    colored = cv2.applyColorMap(u8, cv2.COLORMAP_INFERNO)
    colored[~valid] = (0, 0, 0)
    if conf_mask is not None:
        colored[valid & (~conf_mask)] = (48, 48, 48)
    return colored


def _render_conf_bgr(conf: np.ndarray, valid: np.ndarray) -> np.ndarray:
    u8 = np.clip(np.rint(np.where(valid, conf, 0.0) * 255.0), 0.0, 255.0).astype(np.uint8)
    return cv2.cvtColor(u8, cv2.COLOR_GRAY2BGR)


def _render_face_panel(
    y10: np.ndarray,
    face: Mapping[str, Any],
    panel_w: int,
    panel_h: int,
) -> np.ndarray:
    src_h, src_w = y10.shape
    # Dimmed source luma mapped from studio 10-bit [64, 940] -> [0, 255] * 0.55
    gray = np.clip((y10.astype(np.float32) - 64.0) * (255.0 / 876.0), 0.0, 255.0)
    dim = (gray * 0.55).astype(np.uint8)
    dim_rs = cv2.resize(dim, (panel_w, panel_h), interpolation=cv2.INTER_AREA)
    panel = cv2.cvtColor(dim_rs, cv2.COLOR_GRAY2BGR).astype(np.float32)

    soft = face["soft"]
    soft_rs = _crop_grid_view(
        soft, src_w, src_h, (0, 0, src_w, src_h), panel_w, panel_h, ffb.FACE_MASK_SOFT_PX
    ).astype(np.float32)
    nz = soft_rs > 0.0
    if bool(nz.any()):
        # Red/orange soft-mask heat overlay (BGR order)
        panel[:, :, 2] = np.clip(panel[:, :, 2] + 0.78 * soft_rs, 0.0, 255.0)
        panel[:, :, 1] = np.clip(panel[:, :, 1] + 0.30 * soft_rs, 0.0, 255.0)
    out = panel.astype(np.uint8)

    sx = panel_w / float(src_w)
    sy = panel_h / float(src_h)
    boxes = face["boxes"]
    for b in boxes:
        x0 = int(round(float(b["x0"]) * sx))
        y0 = int(round(float(b["y0"]) * sy))
        x1 = int(round(float(b["x1"]) * sx))
        y1 = int(round(float(b["y1"]) * sy))
        cv2.rectangle(out, (x0, y0), (x1, y1), (255, 255, 0), 2)
        sc_txt = f"{float(b['score']):.2f}"
        ty = max(14, y0 - 4) if y0 > 24 else min(panel_h - 4, y1 + 14)
        cv2.putText(out, sc_txt, (max(2, x0), ty), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (255, 255, 0), 1, cv2.LINE_AA)

    if not face["detector_ran"]:
        cv2.rectangle(out, (8, panel_h - 32), (240, panel_h - 8), (0, 0, 180), -1)
        cv2.putText(
            out,
            "DETECTOR DID NOT RUN",
            (14, panel_h - 15),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.46,
            (255, 255, 255),
            1,
            cv2.LINE_AA,
        )
    elif not boxes:
        cv2.rectangle(out, (8, panel_h - 30), (218, panel_h - 8), (36, 36, 36), -1)
        cv2.rectangle(out, (8, panel_h - 30), (218, panel_h - 8), (140, 140, 140), 1)
        cv2.putText(
            out,
            "0 faces (detector ran)",
            (14, panel_h - 14),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.43,
            (225, 225, 225),
            1,
            cv2.LINE_AA,
        )

    top_sc = max((float(b["score"]) for b in boxes), default=0.0)
    lbl2 = (
        f"faces={len(boxes)} top={top_sc:.2f} cells>0={100.0 * float((face['cells'] > 0).mean()):.1f}%"
        if boxes
        else "0 faces (kDetectorRan=1)"
    )
    return _draw_top_bar(out, "Face Mask (kFaceMask id=37 v1)", lbl2)


def _make_header_banner(title: str, subtitle: str) -> np.ndarray:
    hdr = np.full((96, SHEET_W, 3), 20, dtype=np.uint8)
    cv2.putText(hdr, title[:150], (12, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.56, (255, 242, 185), 1, cv2.LINE_AA)
    cv2.putText(hdr, subtitle[:175], (12, 44), cv2.FONT_HERSHEY_SIMPLEX, 0.40, (205, 220, 230), 1, cv2.LINE_AA)

    # Colorbar 1: In-Focus (1 - defocus), INFERNO
    cb_y0, cb_y1 = 62, 78
    cb1_x0, cb1_w = 12, 300
    ramp = np.linspace(0, 255, cb1_w, dtype=np.uint8)[None, :]
    ramp2d = np.repeat(ramp, cb_y1 - cb_y0, axis=0)
    hdr[cb_y0:cb_y1, cb1_x0 : cb1_x0 + cb1_w] = cv2.applyColorMap(ramp2d, cv2.COLORMAP_INFERNO)
    cv2.rectangle(hdr, (cb1_x0, cb_y0), (cb1_x0 + cb1_w - 1, cb_y1 - 1), (110, 110, 110), 1)
    cv2.putText(
        hdr,
        "In-Focus (1-defocus): 0.0=defocused -> 1.0=sharp",
        (cb1_x0, cb_y0 - 4),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.36,
        (235, 235, 235),
        1,
        cv2.LINE_AA,
    )
    cv2.putText(hdr, "0.0", (cb1_x0, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, "0.5", (cb1_x0 + cb1_w // 2 - 10, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, "1.0", (cb1_x0 + cb1_w - 20, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (200, 200, 200), 1, cv2.LINE_AA)

    # Colorbar 2: Confidence (grayscale) + green tick at minConfidence=0.3
    cb2_x0, cb2_w = 370, 300
    hdr[cb_y0:cb_y1, cb2_x0 : cb2_x0 + cb2_w] = cv2.cvtColor(ramp2d, cv2.COLOR_GRAY2BGR)
    cv2.rectangle(hdr, (cb2_x0, cb_y0), (cb2_x0 + cb2_w - 1, cb_y1 - 1), (110, 110, 110), 1)
    tick_x = cb2_x0 + int(round(CONF_MIN * (cb2_w - 1)))
    cv2.line(hdr, (tick_x, cb_y0 - 2), (tick_x, cb_y1 + 2), (0, 255, 0), 2)
    cv2.putText(
        hdr,
        f"Confidence: 0.0 -> 1.0 (green = minConfidence {CONF_MIN:.1f})",
        (cb2_x0, cb_y0 - 4),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.36,
        (235, 235, 235),
        1,
        cv2.LINE_AA,
    )
    cv2.putText(hdr, "0.0", (cb2_x0, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (200, 200, 200), 1, cv2.LINE_AA)
    cv2.putText(hdr, f"{CONF_MIN:.1f}", (tick_x - 8, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (80, 255, 80), 1, cv2.LINE_AA)
    cv2.putText(hdr, "1.0", (cb2_x0 + cb2_w - 20, cb_y1 + 12), cv2.FONT_HERSHEY_SIMPLEX, 0.33, (200, 200, 200), 1, cv2.LINE_AA)

    # Legend 3: Face mask & invalid/low-conf swatches
    lg_x = 730
    cv2.rectangle(hdr, (lg_x, cb_y0), (lg_x + 18, cb_y1), (0, 0, 0), -1)
    cv2.rectangle(hdr, (lg_x, cb_y0), (lg_x + 18, cb_y1), (150, 150, 150), 1)
    cv2.putText(hdr, "Invalid block", (lg_x + 24, cb_y1 - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (220, 220, 220), 1, cv2.LINE_AA)

    lg_x2 = 860
    cv2.rectangle(hdr, (lg_x2, cb_y0), (lg_x2 + 18, cb_y1), (48, 48, 48), -1)
    cv2.rectangle(hdr, (lg_x2, cb_y0), (lg_x2 + 18, cb_y1), (150, 150, 150), 1)
    cv2.putText(hdr, "conf < 0.3 (detail)", (lg_x2 + 24, cb_y1 - 3), cv2.FONT_HERSHEY_SIMPLEX, 0.36, (220, 220, 220), 1, cv2.LINE_AA)

    lg_x3 = 1030
    cv2.rectangle(hdr, (lg_x3, cb_y0), (lg_x3 + 18, cb_y1), (0, 80, 210), -1)
    cv2.rectangle(hdr, (lg_x3, cb_y0), (lg_x3 + 18, cb_y1), (255, 255, 0), 2)
    cv2.putText(
        hdr,
        "Face Mask: red/orange soft ellipse + cyan box & score (YuNet CPU EP)",
        (lg_x3 + 24, cb_y1 - 3),
        cv2.FONT_HERSHEY_SIMPLEX,
        0.36,
        (220, 240, 255),
        1,
        cv2.LINE_AA,
    )
    return hdr


def _derive_face_or_center_crop(
    w: int,
    h: int,
    boxes: Sequence[Mapping[str, float]],
) -> Tuple[Tuple[int, int, int, int], str]:
    """Derive a zoomed detail crop around the detected face union (or centered half-frame if 0 faces)."""
    # Keep 16:9-ish / native aspect crop roughly 1/2 frame width so face + surrounding blur/background show clearly.
    target_cw = min(w, max(320, w // 2))
    target_ch = min(h, max(200, int(round(target_cw * (h / float(w))))))
    if not boxes:
        x0 = (w - target_cw) // 2
        y0 = (h - target_ch) // 2
        return (x0, y0, target_cw, target_ch), "center_half_fallback(0_faces)"

    ux0 = min(float(b["x0"]) for b in boxes)
    uy0 = min(float(b["y0"]) for b in boxes)
    ux1 = max(float(b["x1"]) for b in boxes)
    uy1 = max(float(b["y1"]) for b in boxes)
    uw = max(1.0, ux1 - ux0)
    uh = max(1.0, uy1 - uy0)
    cx = 0.5 * (ux0 + ux1)
    cy = 0.5 * (uy0 + uy1)

    # Expand by 1.5x margin on each side (total span 4x face union) so both face and background are visible
    cw = int(round(min(float(w), max(float(target_cw), 4.0 * uw))))
    ch = int(round(min(float(h), max(float(target_ch), 4.0 * uh))))
    # Keep crop aspect close to native aspect
    desired_ch = int(round(cw * (h / float(w))))
    if desired_ch <= h:
        ch = max(ch, desired_ch)
        cw = min(w, int(round(ch * (w / float(h)))))
    x0 = max(0, min(w - cw, int(round(cx - 0.5 * cw))))
    y0 = max(0, min(h - ch, int(round(cy - 0.5 * ch))))
    return (x0, y0, cw, ch), "face_union_4x"


def _crop_grid_view(
    grid_img: np.ndarray,
    full_w: int,
    full_h: int,
    crop: Tuple[int, int, int, int],
    out_w: int,
    out_h: int,
    cell_px: int,
) -> np.ndarray:
    """Crop a block/cell-grid visualization aligned to pixel `crop = (x, y, cw, ch)` with exact
    partial edge-block indexing (`floor(px / cell_px)`, zero edge-stretch drift)."""
    _ = (full_w, full_h)
    x, y, cw, ch = crop
    if cw <= 0 or ch <= 0 or out_w <= 0 or out_h <= 0 or cell_px <= 0:
        raise ValueError(
            f"Invalid _crop_grid_view arguments: crop=({x},{y},{cw},{ch}), "
            f"out=({out_w},{out_h}), cell_px={cell_px}"
        )
    gh, gw = grid_img.shape[:2]
    px = float(x) + (np.arange(out_w, dtype=np.float64) + 0.5) * (float(cw) / float(out_w))
    py = float(y) + (np.arange(out_h, dtype=np.float64) + 0.5) * (float(ch) / float(out_h))
    gx = np.clip(np.floor(px / float(cell_px)).astype(np.int64), 0, gw - 1)
    gy = np.clip(np.floor(py / float(cell_px)).astype(np.int64), 0, gh - 1)
    return grid_img[np.ix_(gy, gx)].copy()


def build_sheets_and_metrics(
    manifest_path: Optional[str] = None,
    base_dir: Optional[str] = None,
    out_png: Optional[str] = None,
    out_detail_png: Optional[str] = None,
    out_metrics: Optional[str] = None,
    owner_maps_dir: str = OWNER_MAPS_V5_DIR,
    repair_fld_dir: str = REPAIR_FLD_DIR,
) -> Dict[str, Any]:
    """Read dumped `.bin` files verbatim, render both PNG sheets, and write quantitative metrics JSON."""
    inp_dir = os.path.abspath(base_dir or _THIS_DIR)
    manifest, places_by_id = ffb.load_places_manifest(manifest_path)
    sheet_ids: List[str] = list(manifest["sheet_places"])
    sheet_notes: Mapping[str, str] = manifest.get("sheet_notes", {})

    sheets_dir = os.path.join(inp_dir, "sheets")
    os.makedirs(sheets_dir, exist_ok=True)
    png_path = os.path.abspath(out_png or os.path.join(sheets_dir, "focus_face_sheet.png"))
    detail_path = os.path.abspath(out_detail_png or os.path.join(sheets_dir, "focus_face_motion_blur_detail.png"))
    metrics_path = os.path.abspath(out_metrics or os.path.join(sheets_dir, "focus_face_sheet_metrics.json"))
    for p in (png_path, detail_path, metrics_path):
        os.makedirs(os.path.dirname(p), exist_ok=True)

    canvas: List[np.ndarray] = [
        _make_header_banner(
            f"Entry #34: VP-V Product kFocusMap (id=32 v2) + kFaceMask (id=37 v1, YuNet CPU) | commit {ffb.VPV_PRODUCT_COMMIT}",
            "BlockSizeFor(h): 16px <=1080p, 32px @4K | Source luma: 10-bit studio (8-bit << 2) | Nearest-neighbor product blocks (zero recompute)",
        )
    ]

    metrics_by_place: Dict[str, Any] = {}
    loaded_for_detail: Dict[str, Tuple[Dict[str, Any], int, np.ndarray, Dict[str, Any], Dict[str, Any]]] = {}

    for row_num, pid in enumerate(sheet_ids, start=1):
        place = places_by_id[pid]
        stored_idx = int(place["sheet_frame_idx"])
        w, h = int(place["width"]), int(place["height"])
        bits = int(place["bits"])
        is_hdr = bool(place["hdr"])

        focus_bin = os.path.join(inp_dir, "focus_maps", pid, f"frame_{stored_idx:04d}.bin")
        focus_meta_path = os.path.join(inp_dir, "focus_maps", pid, f"frame_{stored_idx:04d}_meta.json")
        face_bin = os.path.join(inp_dir, "face_masks", pid, f"frame_{stored_idx:04d}.bin")
        face_meta_path = os.path.join(inp_dir, "face_masks", pid, f"frame_{stored_idx:04d}_meta.json")
        if not os.path.isfile(focus_bin):
            raise FileNotFoundError(
                f"Missing dumped FocusMap binary: {focus_bin}. Run focus_face_dump.py --subset sheet first."
            )
        if not os.path.isfile(face_bin):
            raise FileNotFoundError(
                f"Missing dumped FaceMask binary: {face_bin}. Run focus_face_dump.py --subset sheet first."
            )

        focus_meta = _verify_optional_sibling_meta(
            focus_meta_path,
            ffb.FOCUS_MAP_PRODUCT_ID,
            ffb.FOCUS_MAP_UNIT_VERSION,
            pid,
            stored_idx,
            w,
            h,
        )
        face_meta = _verify_optional_sibling_meta(
            face_meta_path,
            ffb.FACE_MASK_PRODUCT_ID,
            ffb.FACE_MASK_UNIT_VERSION,
            pid,
            stored_idx,
            w,
            h,
        )

        with open(focus_bin, "rb") as fh:
            fm = ffb.unpack_focus_map_bin(fh.read(), w, h)
        with open(face_bin, "rb") as fh:
            face = ffb.unpack_face_mask_bin(fh.read(), w, h)

        y10, uv10 = ffb.read_native_yuv420_frame(place, stored_idx)
        pic_bgr = ffb.yuv10_to_bgr8(y10, uv10, hdr=is_hdr)

        m_entry = _compute_place_metrics(
            place,
            stored_idx,
            fm,
            face,
            focus_meta=focus_meta,
            face_meta=face_meta,
            owner_maps_dir=owner_maps_dir,
            repair_fld_dir=repair_fld_dir,
        )
        metrics_by_place[pid] = m_entry

        if pid in ("Jockey_247", "ReadySetGo_362", "O04", "O05"):
            loaded_for_detail[pid] = (place, stored_idx, pic_bgr, fm, face)

        panel_h = max(120, int(round(PANEL_W * (h / float(w)))))
        hdr_tag = "HDR" if is_hdr else "SDR"
        note = sheet_notes.get(pid, place.get("description") or place.get("kind") or "")
        fc = m_entry["face_mask"]["face_count"]
        top_sc = m_entry["face_mask"]["top_score"]
        row_title = (
            f"#{row_num} {pid} [f{stored_idx}] | {w}x{h} {bits}b {hdr_tag} | "
            f"B={fm['block_px']}px ({fm['gw']}x{fm['gh']}) | faces={fc} (top={top_sc:.2f}) | {note}"
        )
        rhdr = np.full((26, SHEET_W, 3), 38, dtype=np.uint8)
        cv2.putText(rhdr, row_title[:195], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.41, (240, 245, 240), 1, cv2.LINE_AA)
        canvas.append(rhdr)

        # Panel 1: Picture
        p1_raw = cv2.resize(pic_bgr, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA)
        p1 = _draw_top_bar(p1_raw, f"Picture ({w}x{h} {hdr_tag})", f"{pid} frame={stored_idx}")

        # Panel 2: Focus Map (in_focus = 1 - defocus), exact partial-edge block indexing
        f_rgb = _render_focus_rgb(fm["in_focus"], fm["valid"])
        p2_raw = _crop_grid_view(f_rgb, w, h, (0, 0, w, h), PANEL_W, panel_h, fm["block_px"])
        fstats = m_entry["focus_map"]
        pconf = fstats["confident_in_focus_percentiles"]
        if pconf is not None:
            f_line2 = (
                f"conf>=0.3:{100.0 * fstats['confident_frac']:.0f}% | "
                f"med={pconf['p50']:.2f} p90-p10={fstats['confident_spatial_contrast_p90_minus_p10']:.2f}"
            )
        else:
            f_line2 = "0 confident blocks (conf < 0.3 everywhere)"
        p2 = _draw_top_bar(p2_raw, "Focus Map (in_focus = 1 - defocus)", f_line2)

        # Panel 3: Focus Confidence, exact partial-edge block indexing
        c_bgr = _render_conf_bgr(fm["confidence"], fm["valid"])
        p3_raw = _crop_grid_view(c_bgr, w, h, (0, 0, w, h), PANEL_W, panel_h, fm["block_px"])
        mc = fstats["mean_confidence_valid"]
        c_line2 = (
            f"mean={mc:.2f} | >=0.3:{100.0 * fstats['confident_frac']:.1f}% "
            f"sharp:{100.0 * (fstats['confident_sharp_frac'] or 0.0):.0f}% soft:{100.0 * (fstats['confident_soft_frac'] or 0.0):.0f}%"
            if mc is not None
            else "no valid blocks"
        )
        p3 = _draw_top_bar(p3_raw, "Focus Confidence (0..1)", c_line2)

        # Panel 4: Face Mask
        p4 = _render_face_panel(y10, face, PANEL_W, panel_h)

        gap_c = np.full((panel_h, GAP, 3), 18, dtype=np.uint8)
        strip = np.hstack([gap_c, p1, gap_c, p2, gap_c, p3, gap_c, p4, gap_c])
        if strip.shape[1] != SHEET_W or strip.shape[1] > SHEET_MAX_W:
            raise AssertionError(f"Unexpected sheet width {strip.shape[1]} (expected {SHEET_W} <= {SHEET_MAX_W})")
        canvas.append(strip)
        canvas.append(np.full((GAP, SHEET_W, 3), 18, dtype=np.uint8))

    main_sheet = np.vstack(canvas)
    if not cv2.imwrite(png_path, main_sheet):
        raise RuntimeError(f"Failed to write main sheet PNG: {png_path}")

    # Detail sheet: Jockey_247, ReadySetGo_362, O04, O05
    detail_canvas: List[np.ndarray] = [
        _make_header_banner(
            f"Entry #34 Detail: Motion-Blur Leakage & Face/Background Focus | commit {ffb.VPV_PRODUCT_COMMIT}",
            "Columns: Picture (crop) | Raw in_focus | Focus Confidence | Confident-Only in_focus (conf < 0.3 masked dark gray)",
        )
    ]
    detail_crops_recorded: Dict[str, Any] = {}
    for d_pid in ("Jockey_247", "ReadySetGo_362", "O04", "O05"):
        if d_pid not in loaded_for_detail:
            continue
        place, stored_idx, pic_bgr, fm, face = loaded_for_detail[d_pid]
        w, h = int(place["width"]), int(place["height"])
        if place.get("crop") is not None:
            crop = tuple(int(v) for v in place["crop"])
            crop_src = "manifest_crop"
        else:
            crop, crop_src = _derive_face_or_center_crop(w, h, face["boxes"])
        cx, cy, cw, ch = crop
        detail_crops_recorded[d_pid] = {"crop": [cx, cy, cw, ch], "derivation": crop_src}

        panel_h = max(140, int(round(PANEL_W * (ch / float(cw)))))
        m_e = metrics_by_place[d_pid]
        extra = ""
        if "motion_blur_leakage_probe" in m_e:
            om = m_e["motion_blur_leakage_probe"].get("owner_map_v5", {})
            if om.get("status") == "ok":
                fg_s = f"{om['fg_mean_in_focus']:.3f}" if om["fg_mean_in_focus"] is not None else "n/a"
                bg_s = f"{om['bg_mean_in_focus']:.3f}" if om["bg_mean_in_focus"] is not None else "n/a"
                df_s = (
                    f"{om['fg_minus_bg_mean_in_focus']:+.3f}"
                    if om["fg_minus_bg_mean_in_focus"] is not None
                    else "n/a"
                )
                pan_s = (
                    f"{om['bg_camera_pan_speed_4k_px_per_step']:.0f}px"
                    if om.get("bg_camera_pan_speed_4k_px_per_step") is not None
                    else "n/a"
                )
                extra = f" | fg_in_focus={fg_s} bg_pan_in_focus={bg_s} diff={df_s} (pan={pan_s})"
            else:
                extra = f" | probe={om.get('status', 'unavailable')}"
        elif m_e["focus_map"].get("face_roi_focus_stats"):
            fr = m_e["focus_map"]["face_roi_focus_stats"]
            if fr["mean_in_focus_inside_face"] is not None and fr["mean_in_focus_outside_face"] is not None:
                extra = (
                    f" | face_in_focus={fr['mean_in_focus_inside_face']:.3f} "
                    f"outside={fr['mean_in_focus_outside_face']:.3f} "
                    f"diff={fr['delta_inside_minus_outside']:+.3f}"
                )

        rhdr = np.full((26, SHEET_W, 3), 38, dtype=np.uint8)
        rtitle = f"{d_pid} [f{stored_idx}] | crop=[{cx},{cy},{cw},{ch}] ({crop_src}) | B={fm['block_px']}px{extra}"
        cv2.putText(rhdr, rtitle[:195], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.41, (240, 245, 240), 1, cv2.LINE_AA)
        detail_canvas.append(rhdr)

        pic_crop = pic_bgr[cy : cy + ch, cx : cx + cw]
        dp1 = _draw_top_bar(
            cv2.resize(pic_crop, (PANEL_W, panel_h), interpolation=cv2.INTER_AREA),
            f"Picture Crop ({cw}x{ch})",
            f"{d_pid} frame={stored_idx}",
        )

        raw_focus_rgb = _render_focus_rgb(fm["in_focus"], fm["valid"])
        dp2 = _draw_top_bar(
            _crop_grid_view(raw_focus_rgb, w, h, crop, PANEL_W, panel_h, fm["block_px"]),
            "Raw in_focus (nearest block)",
        )

        conf_bgr = _render_conf_bgr(fm["confidence"], fm["valid"])
        dp3 = _draw_top_bar(
            _crop_grid_view(conf_bgr, w, h, crop, PANEL_W, panel_h, fm["block_px"]),
            "Focus Confidence (0..1)",
        )

        conf_mask = fm["valid"] & (fm["confidence"] >= np.float32(CONF_MIN))
        conf_only_rgb = _render_focus_rgb(fm["in_focus"], fm["valid"], conf_mask=conf_mask)
        dp4 = _draw_top_bar(
            _crop_grid_view(conf_only_rgb, w, h, crop, PANEL_W, panel_h, fm["block_px"]),
            "Confident-Only in_focus (conf >= 0.3)",
            "dark gray = conf < 0.3",
        )

        gap_c = np.full((panel_h, GAP, 3), 18, dtype=np.uint8)
        strip = np.hstack([gap_c, dp1, gap_c, dp2, gap_c, dp3, gap_c, dp4, gap_c])
        detail_canvas.append(strip)
        detail_canvas.append(np.full((GAP, SHEET_W, 3), 18, dtype=np.uint8))

    detail_sheet = np.vstack(detail_canvas)
    if not cv2.imwrite(detail_path, detail_sheet):
        raise RuntimeError(f"Failed to write detail sheet PNG: {detail_path}")

    metrics_doc = {
        "schema_version": 1,
        "product_commit": ffb.VPV_PRODUCT_COMMIT,
        "focus_map_product_id": ffb.FOCUS_MAP_PRODUCT_ID,
        "focus_map_unit_version": ffb.FOCUS_MAP_UNIT_VERSION,
        "face_mask_product_id": ffb.FACE_MASK_PRODUCT_ID,
        "face_mask_unit_version": ffb.FACE_MASK_UNIT_VERSION,
        "p2_p7_provided": False,
        "motion_note": ffb.FOCUS_ZERO_MOTION_NOTE,
        "min_confidence": CONF_MIN,
        "sharp_in_focus_min": IN_FOCUS_SHARP_MIN,
        "soft_in_focus_max": round(IN_FOCUS_SOFT_MAX, 6),
        "sharp_soft_derivation": SHARP_SOFT_DERIVATION,
        "sheet_png": png_path,
        "sheet_shape": list(main_sheet.shape),
        "detail_png": detail_path,
        "detail_shape": list(detail_sheet.shape),
        "detail_crops": detail_crops_recorded,
        "sheet_order": sheet_ids,
        "places": metrics_by_place,
    }
    with open(metrics_path, "w", encoding="utf-8") as fh:
        json.dump(metrics_doc, fh, indent=2)

    return metrics_doc


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Render Entry #34 Focus-Map + Face-Mask contact sheets and quantitative metrics."
    )
    parser.add_argument("--manifest", default=None, help="Path to focus_face_places.json")
    parser.add_argument("--base-dir", default=None, help="Base inputs directory holding focus_maps/ and face_masks/")
    parser.add_argument("--out-png", default=None, help="Output path for main 9-place contact sheet PNG")
    parser.add_argument("--out-detail-png", default=None, help="Output path for motion-blur / face detail sheet PNG")
    parser.add_argument("--out-metrics", default=None, help="Output path for focus_face_sheet_metrics.json")
    args = parser.parse_args(argv)

    doc = build_sheets_and_metrics(
        manifest_path=args.manifest,
        base_dir=args.base_dir,
        out_png=args.out_png,
        out_detail_png=args.out_detail_png,
        out_metrics=args.out_metrics,
    )
    print(
        f"SHEET_OK | main={doc['sheet_png']} {tuple(doc['sheet_shape'])} | "
        f"detail={doc['detail_png']} {tuple(doc['detail_shape'])} | "
        f"metrics={args.out_metrics or os.path.join(_THIS_DIR, 'sheets', 'focus_face_sheet_metrics.json')}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
