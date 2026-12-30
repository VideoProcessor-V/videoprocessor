"""focus_face_dump.py: Pure-CPU dumper for unchanged VP-V product kFocusMap (id 32 v2) + kFaceMask (id 37 v1).

CLI:
    python -I -B focus_face_dump.py --subset sheet|all|place:<ID> [--workers 4] [--skip-existing] [--self-check-only]

ALWAYS runs `--self-check` on the compiled C++ bridge FIRST (fails closed on failure).
NEVER touches GPU / CUDA / DirectML and NEVER modifies `C:\\dev\\vp-train2-build`.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

import numpy as np

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
if _THIS_DIR not in sys.path:
    sys.path.insert(0, _THIS_DIR)

import focus_face_bridge as ffb


def _sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _focus_paths(base_dir: str, place_id: str, stored_idx: int) -> Tuple[str, str, str]:
    d = os.path.join(base_dir, "focus_maps", place_id)
    stem = f"frame_{int(stored_idx):04d}"
    return (
        os.path.join(d, f"{stem}.bin"),
        os.path.join(d, f"{stem}_in_focus_conf.npy"),
        os.path.join(d, f"{stem}_meta.json"),
    )


def _face_paths(base_dir: str, place_id: str, stored_idx: int) -> Tuple[str, str, str, str]:
    d = os.path.join(base_dir, "face_masks", place_id)
    stem = f"frame_{int(stored_idx):04d}"
    return (
        os.path.join(d, f"{stem}.bin"),
        os.path.join(d, f"{stem}_cells.npy"),
        os.path.join(d, f"{stem}_soft.npy"),
        os.path.join(d, f"{stem}_meta.json"),
    )


def _frame_complete(
    base_dir: str,
    place: Mapping[str, Any],
    stored_idx: int,
    prev_stored_idx: Optional[int],
    bridge_sig: str,
    model_sha256: str,
) -> bool:
    pid = str(place["id"])
    w = int(place["width"])
    h = int(place["height"])
    bits = int(place["bits"])
    hdr = bool(place["hdr"])
    src_path = str(place["path"])
    byte_off = ffb.frame_byte_offset(place, stored_idx)
    expected_step_gap = (int(stored_idx) - int(prev_stored_idx)) if prev_stored_idx is not None else None

    f_bin, f_npy, f_meta = _focus_paths(base_dir, pid, stored_idx)
    m_bin, m_cells, m_soft, m_meta = _face_paths(base_dir, pid, stored_idx)
    for p in (f_bin, f_npy, f_meta, m_bin, m_cells, m_soft, m_meta):
        if not os.path.isfile(p):
            return False

    block_px = ffb.focus_block_size_for(h)
    gw = (w + block_px - 1) // block_px
    gh = (h + block_px - 1) // block_px
    expected_focus_bytes = gw * gh * ffb.FOCUS_MAP_BYTES_PER_BLOCK

    cw = (w + ffb.FACE_MASK_CELL_PX - 1) // ffb.FACE_MASK_CELL_PX
    ch = (h + ffb.FACE_MASK_CELL_PX - 1) // ffb.FACE_MASK_CELL_PX
    sw = (w + ffb.FACE_MASK_SOFT_PX - 1) // ffb.FACE_MASK_SOFT_PX
    sh = (h + ffb.FACE_MASK_SOFT_PX - 1) // ffb.FACE_MASK_SOFT_PX
    expected_face_bytes = ffb.FACE_MASK_FIXED_BYTES + cw * ch + sw * sh

    try:
        if os.path.getsize(f_bin) != expected_focus_bytes or os.path.getsize(m_bin) != expected_face_bytes:
            return False
        with open(f_meta, "r", encoding="utf-8") as fh:
            fm = json.load(fh)
        with open(m_meta, "r", encoding="utf-8") as fh:
            mm = json.load(fh)
    except (OSError, ValueError):
        return False

    return (
        fm.get("product_commit") == ffb.VPV_PRODUCT_COMMIT
        and fm.get("unit_version") == ffb.FOCUS_MAP_UNIT_VERSION
        and fm.get("bridge_sig") == bridge_sig
        and fm.get("prev_stored_idx") == prev_stored_idx
        and fm.get("frame_step_gap") == expected_step_gap
        and fm.get("p2_p7_provided") is False
        and isinstance(fm.get("no_motion_blocks"), int)
        and fm.get("width") == w
        and fm.get("height") == h
        and fm.get("bits") == bits
        and fm.get("hdr") is hdr
        and fm.get("source_file") == src_path
        and fm.get("byte_offset") == byte_off
        and fm.get("produced_by") == "vpv_product_cpp"
        and mm.get("product_commit") == ffb.VPV_PRODUCT_COMMIT
        and mm.get("unit_version") == ffb.FACE_MASK_UNIT_VERSION
        and mm.get("bridge_sig") == bridge_sig
        and mm.get("model_sha256") == model_sha256
        and mm.get("width") == w
        and mm.get("height") == h
        and mm.get("bits") == bits
        and mm.get("source_file") == src_path
        and mm.get("byte_offset") == byte_off
        and mm.get("produced_by") == "vpv_product_cpp"
    )


def _select_place_frames(
    manifest: Mapping[str, Any],
    places_by_id: Mapping[str, Dict[str, Any]],
    subset: str,
    sheet_all_frames: bool = False,
) -> List[Tuple[Dict[str, Any], List[int]]]:
    """Resolve `--subset` into `(place_dict, chronological_stored_indices)` pairs."""
    if subset == "all":
        return [(p, [int(x) for x in p["dump_frames"]]) for p in manifest["places"]]

    if subset == "sheet":
        out: List[Tuple[Dict[str, Any], List[int]]] = []
        for pid in manifest["sheet_places"]:
            if pid not in places_by_id:
                raise ValueError(f"sheet_places references unknown place id {pid!r}")
            p = places_by_id[pid]
            all_fr = [int(x) for x in p["dump_frames"]]
            if sheet_all_frames:
                out.append((p, all_fr))
            else:
                target = int(p["sheet_frame_idx"])
                if target in all_fr:
                    pos = all_fr.index(target)
                    frames = [all_fr[pos - 1], target] if pos > 0 else [target]
                else:
                    frames = [target]
                out.append((p, frames))
        return out

    if subset.startswith("place:"):
        pid = subset.split(":", 1)[1].strip()
        if pid not in places_by_id:
            raise ValueError(f"Unknown place id {pid!r}; available={sorted(places_by_id)}")
        p = places_by_id[pid]
        return [(p, [int(x) for x in p["dump_frames"]])]

    raise ValueError(f"Invalid --subset {subset!r}; expected 'sheet', 'all', or 'place:<ID>'")


def _run_self_check(exe: str, runtime_dir: str, model_path: str) -> None:
    proc = subprocess.run(
        [exe, "--self-check", runtime_dir, model_path],
        capture_output=True,
        text=True,
        timeout=120,
    )
    if proc.returncode != 0 or "SELF_CHECK_OK" not in proc.stdout:
        raise RuntimeError(
            f"vpv_focus_face_bridge --self-check FAILED (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )


def _materialize_frame_outputs(
    base_dir: str,
    place: Mapping[str, Any],
    stored_idx: int,
    prev_stored_idx: Optional[int],
    bridge_sig: str,
    model_path: str,
    model_sha256: str,
) -> Dict[str, Any]:
    """Read back raw C++ `.bin` products, strictly unpack/validate, and write `.npy` + `_meta.json`."""
    pid = str(place["id"])
    w = int(place["width"])
    h = int(place["height"])
    bits = int(place["bits"])
    is_hdr = bool(place["hdr"])
    src_path = str(place["path"])
    byte_off = ffb.frame_byte_offset(place, stored_idx)

    f_bin, f_npy, f_meta = _focus_paths(base_dir, pid, stored_idx)
    with open(f_bin, "rb") as fh:
        focus_raw = fh.read()
    fm = ffb.unpack_focus_map_bin(focus_raw, w, h)

    in_focus_conf = np.stack([fm["in_focus"], fm["confidence"]], axis=-1).astype(np.float32)
    np.save(f_npy, in_focus_conf)

    valid_mask = fm["valid"]
    conf_mask = valid_mask & (fm["confidence"] >= np.float32(ffb.FOCUS_MAP_MIN_CONFIDENCE))
    valid_blocks = int(valid_mask.sum())
    confident_blocks = int(conf_mask.sum())
    no_motion_blocks = int(((fm["flags"] & np.uint16(ffb.FOCUS_FLAG_NO_MOTION)) != 0).sum())
    frame_step_gap = (int(stored_idx) - int(prev_stored_idx)) if prev_stored_idx is not None else None

    mean_in_focus = float(fm["in_focus"][valid_mask].mean()) if valid_blocks > 0 else None
    mean_defocus = float(fm["defocus"][valid_mask].mean()) if valid_blocks > 0 else None
    mean_conf = float(fm["confidence"][valid_mask].mean()) if valid_blocks > 0 else None
    conf_mean_in_focus = float(fm["in_focus"][conf_mask].mean()) if confident_blocks > 0 else None

    focus_meta = {
        "product_id": ffb.FOCUS_MAP_PRODUCT_ID,
        "product_token": ffb.FOCUS_MAP_PRODUCT_TOKEN,
        "product_commit": ffb.VPV_PRODUCT_COMMIT,
        "unit_version": ffb.FOCUS_MAP_UNIT_VERSION,
        "bridge_sig": bridge_sig,
        "place_id": pid,
        "stored_idx": int(stored_idx),
        "prev_stored_idx": int(prev_stored_idx) if prev_stored_idx is not None else None,
        "frame_step_gap": frame_step_gap,
        "p2_p7_provided": False,
        "no_motion_blocks": no_motion_blocks,
        "motion_note": ffb.FOCUS_ZERO_MOTION_NOTE,
        "width": w,
        "height": h,
        "bits": bits,
        "hdr": is_hdr,
        "block_px": int(fm["block_px"]),
        "gw": int(fm["gw"]),
        "gh": int(fm["gh"]),
        "valid_blocks": valid_blocks,
        "confident_blocks": confident_blocks,
        "mean_in_focus": round(mean_in_focus, 6) if mean_in_focus is not None else None,
        "mean_defocus": round(mean_defocus, 6) if mean_defocus is not None else None,
        "mean_confidence": round(mean_conf, 6) if mean_conf is not None else None,
        "confident_mean_in_focus": round(conf_mean_in_focus, 6) if conf_mean_in_focus is not None else None,
        "source_file": src_path,
        "byte_offset": int(byte_off),
        "produced_by": "vpv_product_cpp",
    }
    with open(f_meta, "w", encoding="utf-8") as fh:
        json.dump(focus_meta, fh, indent=2)

    m_bin, m_cells, m_soft, m_meta = _face_paths(base_dir, pid, stored_idx)
    with open(m_bin, "rb") as fh:
        face_raw = fh.read()
    face = ffb.unpack_face_mask_bin(face_raw, w, h)
    if not face["detector_ran"]:
        raise RuntimeError(
            f"FaceMask product for {pid}#{stored_idx} has kDetectorRan unset (flags={face['flags']})"
        )

    np.save(m_cells, face["cells"])
    np.save(m_soft, face["soft"])

    nonzero_cells = int((face["cells"] > 0).sum())
    face_meta = {
        "product_id": ffb.FACE_MASK_PRODUCT_ID,
        "product_token": ffb.FACE_MASK_PRODUCT_TOKEN,
        "product_commit": ffb.VPV_PRODUCT_COMMIT,
        "unit_version": ffb.FACE_MASK_UNIT_VERSION,
        "backend": "cpu",
        "model_file": model_path,
        "model_sha256": model_sha256,
        "bridge_sig": bridge_sig,
        "place_id": pid,
        "stored_idx": int(stored_idx),
        "width": w,
        "height": h,
        "bits": bits,
        "cw": int(face["cw"]),
        "ch": int(face["ch"]),
        "sw": int(face["sw"]),
        "sh": int(face["sh"]),
        "flags": int(face["flags"]),
        "detector_ran": bool(face["detector_ran"]),
        "truncated": bool(face["truncated"]),
        "face_count": len(face["boxes"]),
        "boxes": face["boxes"],
        "nonzero_cells": nonzero_cells,
        "source_file": src_path,
        "byte_offset": int(byte_off),
        "produced_by": "vpv_product_cpp",
    }
    with open(m_meta, "w", encoding="utf-8") as fh:
        json.dump(face_meta, fh, indent=2)

    return {
        "stored_idx": int(stored_idx),
        "prev_stored_idx": int(prev_stored_idx) if prev_stored_idx is not None else None,
        "valid_blocks": valid_blocks,
        "confident_blocks": confident_blocks,
        "mean_in_focus": focus_meta["mean_in_focus"],
        "confident_mean_in_focus": focus_meta["confident_mean_in_focus"],
        "face_count": len(face["boxes"]),
        "top_face_score": round(max((b["score"] for b in face["boxes"]), default=0.0), 6),
        "nonzero_cells": nonzero_cells,
    }


def _run_worker_batch(
    worker_id: int,
    exe: str,
    runtime_dir: str,
    model_path: str,
    model_sha256: str,
    bridge_sig: str,
    base_dir: str,
    assignments: Sequence[Tuple[Dict[str, Any], List[Tuple[int, Optional[int], bool]]]],
) -> Dict[str, Any]:
    """Run one CPU bridge worker over assigned places (each place strictly chronological)."""
    t0 = time.perf_counter()
    tsv_lines: List[str] = [
        "# place_id\tstored_idx\tsrc_path\tbyte_offset\twidth\theight\tbits\tis_hdr\treset_prev\tout_focus_bin\tout_face_bin"
    ]
    submitted: List[Tuple[Dict[str, Any], int, Optional[int], bool]] = []

    with tempfile.TemporaryDirectory(prefix=f"vpv_ff_w{worker_id}_") as tmp_dir:
        warmup_counter = 0
        for place, frame_plan in assignments:
            pid = str(place["id"])
            os.makedirs(os.path.join(base_dir, "focus_maps", pid), exist_ok=True)
            os.makedirs(os.path.join(base_dir, "face_masks", pid), exist_ok=True)
            prev_emitted_idx: Optional[int] = None
            is_y4m = bool(place.get("is_y4m", False))
            src_path = str(place["path"])
            for stored_idx, prev_idx, materialize in frame_plan:
                byte_off = ffb.frame_byte_offset(place, stored_idx)
                if is_y4m:
                    if byte_off < 6:
                        raise ValueError(f"Invalid y4m byte_offset={byte_off} (< 6) for {pid}#{stored_idx}")
                    with open(src_path, "rb") as yfh:
                        yfh.seek(byte_off - 6)
                        tag = yfh.read(6)
                    if tag != b"FRAME\n":
                        raise ValueError(
                            f"Corrupt y4m frame header for {pid}#{stored_idx} at offset {byte_off - 6} "
                            f"in {src_path}: expected b'FRAME\\n', got {tag!r}"
                        )
                reset_prev = 0 if (prev_idx is not None and prev_emitted_idx == prev_idx) else 1
                if materialize:
                    f_bin, _, _ = _focus_paths(base_dir, pid, stored_idx)
                    m_bin, _, _, _ = _face_paths(base_dir, pid, stored_idx)
                else:
                    # Warm-up frame strictly to populate prevP11/prevEdge for the next missing frame
                    warmup_counter += 1
                    f_bin = os.path.join(tmp_dir, f"warmup_{warmup_counter}.bin")
                    m_bin = "-"

                tsv_lines.append(
                    "\t".join(
                        [
                            pid,
                            str(stored_idx),
                            str(place["path"]),
                            str(byte_off),
                            str(int(place["width"])),
                            str(int(place["height"])),
                            str(int(place["bits"])),
                            "1" if bool(place["hdr"]) else "0",
                            str(reset_prev),
                            f_bin,
                            m_bin,
                        ]
                    )
                )
                submitted.append((place, stored_idx, prev_idx, materialize))
                prev_emitted_idx = stored_idx

        batch_tsv = os.path.join(tmp_dir, f"batch_w{worker_id}.tsv")
        with open(batch_tsv, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("\n".join(tsv_lines) + "\n")

        proc = subprocess.run(
            [exe, "--run-batch", batch_tsv, runtime_dir, model_path],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"Worker {worker_id} failed (rc={proc.returncode}):\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )

        ok_lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip().startswith("OK\t")]
        if len(ok_lines) != len(submitted):
            raise RuntimeError(
                f"Worker {worker_id} row count mismatch: submitted {len(submitted)}, got {len(ok_lines)} OK lines.\n"
                f"STDERR:\n{proc.stderr}"
            )

    place_summaries: Dict[str, Dict[str, Any]] = {}
    total_focus_ms = 0.0
    total_face_ms = 0.0
    materialized_count = 0

    for (place, stored_idx, prev_idx, materialize), ln in zip(submitted, ok_lines):
        cols = ln.split("\t")
        if len(cols) != 15:
            raise RuntimeError(f"Malformed bridge stdout row: {ln!r}")
        pid = str(place["id"])
        w = int(place["width"])
        h = int(place["height"])
        if cols[0] != "OK" or cols[1] != pid or int(cols[2]) != int(stored_idx) or int(cols[3]) != w or int(cols[4]) != h:
            raise RuntimeError(
                f"Worker {worker_id} bridge row mismatch: expected ({pid}, #{stored_idx}, {w}x{h}), "
                f"got ({cols[1]}, #{cols[2]}, {cols[3]}x{cols[4]}) in {ln!r}"
            )
        focus_ms = float(cols[13])
        face_ms = float(cols[14])
        total_focus_ms += focus_ms
        total_face_ms += face_ms
        if not materialize:
            continue
        frame_info = _materialize_frame_outputs(
            base_dir=base_dir,
            place=place,
            stored_idx=stored_idx,
            prev_stored_idx=prev_idx,
            bridge_sig=bridge_sig,
            model_path=model_path,
            model_sha256=model_sha256,
        )
        frame_info["focus_ms"] = round(focus_ms, 3)
        frame_info["face_ms"] = round(face_ms, 3)
        ps = place_summaries.setdefault(
            pid,
            {
                "group": place["group"],
                "width": int(place["width"]),
                "height": int(place["height"]),
                "bits": int(place["bits"]),
                "hdr": bool(place["hdr"]),
                "frames": {},
                "focus_ms_total": 0.0,
                "face_ms_total": 0.0,
            },
        )
        ps["frames"][str(stored_idx)] = frame_info
        ps["focus_ms_total"] = round(ps["focus_ms_total"] + focus_ms, 3)
        ps["face_ms_total"] = round(ps["face_ms_total"] + face_ms, 3)
        materialized_count += 1

    wall_s = time.perf_counter() - t0
    return {
        "worker_id": worker_id,
        "places": place_summaries,
        "materialized_frames": materialized_count,
        "focus_ms_total": round(total_focus_ms, 3),
        "face_ms_total": round(total_face_ms, 3),
        "wall_s": round(wall_s, 3),
    }


def dump_products(
    subset: str = "sheet",
    workers: int = 4,
    skip_existing: bool = False,
    self_check_only: bool = False,
    sheet_all_frames: bool = False,
    manifest_path: Optional[str] = None,
    out_dir: Optional[str] = None,
    repo_root: str = ffb.VPV_REPO_ROOT,
    runtime_dir: str = ffb.VPV_ORT_RUNTIME_DIR,
    model_path: str = ffb.VPV_YUNET_MODEL_PATH,
) -> Dict[str, Any]:
    """Compile/verify bridge, run mandatory `--self-check`, and dump requested focus/face products."""
    if workers < 1:
        raise ValueError(f"--workers must be >= 1, got {workers}")
    if not os.path.isdir(runtime_dir):
        raise FileNotFoundError(f"ONNX Runtime directory not found: {runtime_dir}")
    if not os.path.isfile(model_path):
        raise FileNotFoundError(f"YuNet model file not found: {model_path}")

    base_dir = os.path.abspath(out_dir or _THIS_DIR)
    exe = ffb.ensure_focus_face_bridge_exe(repo_root=repo_root, allow_compile=True)
    bridge_sig = ffb.bridge_source_signature(repo_root=repo_root)
    model_sha256 = _sha256_file(model_path)

    # Mandatory fail-closed self-check BEFORE dumping any footage
    t_sc0 = time.perf_counter()
    _run_self_check(exe, runtime_dir, model_path)
    self_check_s = round(time.perf_counter() - t_sc0, 3)

    if self_check_only:
        return {
            "self_check_passed": True,
            "self_check_s": self_check_s,
            "exe": exe,
            "bridge_sig": bridge_sig,
            "product_commit": ffb.VPV_PRODUCT_COMMIT,
            "model_sha256": model_sha256,
        }

    manifest, places_by_id = ffb.load_places_manifest(manifest_path)
    selected = _select_place_frames(manifest, places_by_id, subset, sheet_all_frames=sheet_all_frames)

    t_all0 = time.perf_counter()
    pending_places: List[Tuple[int, Dict[str, Any], List[Tuple[int, Optional[int], bool]]]] = []
    skipped_frames = 0
    skipped_places: List[str] = []

    for place, frames in selected:
        all_dump = [int(x) for x in place["dump_frames"]]
        pos_map = {f_idx: pos for pos, f_idx in enumerate(all_dump)}
        prev_for: Dict[int, Optional[int]] = {}
        for pos, f_idx in enumerate(frames):
            if f_idx in pos_map and pos_map[f_idx] > 0:
                prev_for[f_idx] = all_dump[pos_map[f_idx] - 1]
            else:
                prev_for[f_idx] = frames[pos - 1] if pos > 0 else None

        need_flags: List[bool] = []
        for f_idx in frames:
            if skip_existing and _frame_complete(base_dir, place, f_idx, prev_for[f_idx], bridge_sig, model_sha256):
                need_flags.append(False)
                skipped_frames += 1
            else:
                need_flags.append(True)

        if not any(need_flags):
            skipped_places.append(str(place["id"]))
            continue

        frame_plan: List[Tuple[int, Optional[int], bool]] = []
        scheduled_set = set()
        for pos, f_idx in enumerate(frames):
            if not need_flags[pos]:
                continue
            p_idx = prev_for[f_idx]
            if p_idx is not None and p_idx not in scheduled_set:
                # Include predecessor as focus-only warm-up so prevP11/prevEdge is exact
                p_prev = all_dump[pos_map[p_idx] - 1] if (p_idx in pos_map and pos_map[p_idx] > 0) else None
                frame_plan.append((p_idx, p_prev, False))
                scheduled_set.add(p_idx)
            frame_plan.append((f_idx, p_idx, True))
            scheduled_set.add(f_idx)

        weight = len(frame_plan) * int(place["width"]) * int(place["height"])
        pending_places.append((weight, place, frame_plan))

    # LPT bin packing across workers (whole places stay intact and chronological inside one worker)
    pending_places.sort(key=lambda item: item[0], reverse=True)
    n_workers = min(workers, max(1, len(pending_places)))
    bins: List[List[Tuple[Dict[str, Any], List[Tuple[int, Optional[int], bool]]]]] = [[] for _ in range(n_workers)]
    bin_weights = [0] * n_workers
    for weight, place, frame_plan in pending_places:
        wi = min(range(n_workers), key=lambda k: bin_weights[k])
        bins[wi].append((place, frame_plan))
        bin_weights[wi] += weight

    worker_results: List[Dict[str, Any]] = []
    if pending_places:
        with ThreadPoolExecutor(max_workers=n_workers) as pool:
            futs = [
                pool.submit(
                    _run_worker_batch,
                    wi,
                    exe,
                    runtime_dir,
                    model_path,
                    model_sha256,
                    bridge_sig,
                    base_dir,
                    assignments,
                )
                for wi, assignments in enumerate(bins)
                if assignments
            ]
            for fut in as_completed(futs):
                worker_results.append(fut.result())

    wall_total_s = round(time.perf_counter() - t_all0, 3)

    # Load & merge top-level dump index strictly (Rule 4: fail loudly if existing index is corrupt)
    index_path = os.path.join(base_dir, "focus_face_dump_index.json")
    existing_places: Dict[str, Any] = {}
    if os.path.isfile(index_path):
        try:
            with open(index_path, "r", encoding="utf-8") as fh:
                prev_idx_doc = json.load(fh)
        except (OSError, ValueError) as exc:
            raise ValueError(f"Corrupt or unreadable dump index {index_path}: {exc}") from exc
        if not isinstance(prev_idx_doc, dict) or not isinstance(prev_idx_doc.get("places"), dict):
            raise ValueError(
                f"Invalid schema in existing dump index {index_path}: expected JSON object with 'places' dict"
            )
        existing_places = prev_idx_doc["places"]

    newly_dumped_frames = 0
    for wr in worker_results:
        newly_dumped_frames += int(wr["materialized_frames"])
        for pid, pinfo in wr["places"].items():
            prev_entry = existing_places.get(pid)
            if isinstance(prev_entry, dict) and isinstance(prev_entry.get("frames"), dict):
                merged_frames = dict(prev_entry["frames"])
                merged_frames.update(pinfo["frames"])
            else:
                merged_frames = dict(pinfo["frames"])
            pinfo_merged = dict(pinfo)
            sorted_frames = dict(sorted(merged_frames.items(), key=lambda kv: int(kv[0])))
            pinfo_merged["frames"] = sorted_frames
            pinfo_merged["dumped_frame_count"] = len(sorted_frames)
            pinfo_merged["focus_ms_total"] = round(
                sum(float(fr.get("focus_ms", 0.0)) for fr in sorted_frames.values()), 3
            )
            pinfo_merged["face_ms_total"] = round(
                sum(float(fr.get("face_ms", 0.0)) for fr in sorted_frames.values()), 3
            )
            pinfo_merged["verified"] = True
            existing_places[pid] = pinfo_merged

    total_indexed_frames = sum(int(v.get("dumped_frame_count", 0)) for v in existing_places.values())
    total_focus_ms_indexed = round(sum(float(v.get("focus_ms_total", 0.0)) for v in existing_places.values()), 3)
    total_face_ms_indexed = round(sum(float(v.get("face_ms_total", 0.0)) for v in existing_places.values()), 3)
    index_doc = {
        "schema_version": 1,
        "product_commit": ffb.VPV_PRODUCT_COMMIT,
        "focus_map_product_id": ffb.FOCUS_MAP_PRODUCT_ID,
        "focus_map_unit_version": ffb.FOCUS_MAP_UNIT_VERSION,
        "face_mask_product_id": ffb.FACE_MASK_PRODUCT_ID,
        "face_mask_unit_version": ffb.FACE_MASK_UNIT_VERSION,
        "face_backend": "cpu",
        "bridge_sig": bridge_sig,
        "model_file": model_path,
        "model_sha256": model_sha256,
        "self_check_passed": True,
        "self_check_s": self_check_s,
        "last_run": {
            "subset": subset,
            "workers": workers,
            "skip_existing": bool(skip_existing),
            "newly_dumped_frames": newly_dumped_frames,
            "skipped_frames": skipped_frames,
            "skipped_places": skipped_places,
            "wall_s": wall_total_s,
        },
        "total_places_indexed": len(existing_places),
        "total_frames_indexed": total_indexed_frames,
        "total_focus_ms_indexed": total_focus_ms_indexed,
        "total_face_ms_indexed": total_face_ms_indexed,
        "places": dict(sorted(existing_places.items())),
    }
    with open(index_path, "w", encoding="utf-8") as fh:
        json.dump(index_doc, fh, indent=2)

    return index_doc


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Dump unchanged VP-V product kFocusMap (v2) + kFaceMask (v1 CPU EP) binaries."
    )
    parser.add_argument(
        "--subset",
        default="sheet",
        help="Subset to dump: 'sheet', 'all', or 'place:<ID>' (default: sheet)",
    )
    parser.add_argument("--workers", type=int, default=4, help="Parallel CPU bridge worker processes (default: 4)")
    parser.add_argument("--skip-existing", action="store_true", help="Skip already-verified frame outputs")
    parser.add_argument("--self-check-only", action="store_true", help="Run only bridge --self-check and exit")
    parser.add_argument(
        "--sheet-all-frames",
        action="store_true",
        help="When --subset sheet is set, dump all stored frames of the 9 sheet places (default: sheet_frame_idx + prev)",
    )
    parser.add_argument("--manifest", default=None, help="Path to focus_face_places.json")
    parser.add_argument("--out-dir", default=None, help="Output base directory (default: inputs/)")
    args = parser.parse_args(argv)

    result = dump_products(
        subset=args.subset,
        workers=args.workers,
        skip_existing=args.skip_existing,
        self_check_only=args.self_check_only,
        sheet_all_frames=args.sheet_all_frames,
        manifest_path=args.manifest,
        out_dir=args.out_dir,
    )
    if args.self_check_only:
        print(
            f"SELF_CHECK_OK | commit={result['product_commit']} sig={result['bridge_sig']} "
            f"time={result['self_check_s']}s"
        )
    else:
        lr = result["last_run"]
        print(
            f"DUMP_OK | subset={lr['subset']} new_frames={lr['newly_dumped_frames']} "
            f"skipped_frames={lr['skipped_frames']} wall={lr['wall_s']}s "
            f"indexed={result['total_places_indexed']} places / {result['total_frames_indexed']} frames"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
