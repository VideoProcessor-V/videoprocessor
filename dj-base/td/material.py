"""material.py: Part 2 Test Material with Known Answer (2a Exact Motion, 2b Real Motion, 2c Local Soft Films).

Part 2a (Exact motion):
  - Deterministic sharp scene generator (4K 3840x2160 default for CLI; fast small resolution for CPU tests)
    containing 6 explicit labeled regions: `skin`, `hair`, `cloth`, `lettering`, `moving_edge`, `plain_wall`.
  - 5 exact analytic motion generators:
      1. `slow_part_pixel_pan`
      2. `turn`
      3. `zoom`
      4. `two_things_crossing` (multi-layer with exact occlusion and thing masks!)
      5. `bending_cloth` (smooth non-rigid wave warp)
  - Deterministic spoiling (bitrates read from `td_material.json`):
      (i) Optical Gaussian softening,
      (ii) Real ffmpeg encoding at ordinary & poor film bitrates with TWO codecs (`libx264`, `libx265`)
           and explicit keyframes (`-g`),
      (iii) Real 35mm film grain plates loaded from existing local grainy film files on disk (MUST-FIX #6,
            strictly split between build and fresh_held_out!) added BEFORE spoiling and, separately, AFTER
            spoiling. Synthetic Gaussian noise is strictly restricted to an explicit unit-test-only flag
            (`allow_synthetic_grain_for_unit_test=True`, default `False`).
  - Preserves sharp original AND persists pre-separated `(clean, grain)` files so T4 reads them
    strictly as external input files (ZERO grain separation ever computed inside TD runtime `t1..t5`).

Part 2b & 2c:
  - Reads `td/manifests/td_material.json` (strictly local files, ZERO downloads!), validates strict
    disjointness across IDs, paths, clips, AND `source_film` (cross-checked against `dj-base/manifests/test_sets.json`).
  - Provides raw `.yuv` (8-bit & 10-bit), `.y4m`, and ffmpeg-backed `.mkv`/`.mp4` readers, real `.nvf`
    raw NVIDIA optical flow wiring matching `soft/n/data.py:nvof`, offline Part 2b spoiling, and
    `RealClipTdSource` (NO silent motion-source substitution — missing flows raise `MissingSharedProductError`!).
"""
from __future__ import annotations

import json
import math
import os
import struct
import subprocess
import tempfile
import warnings
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

from contracts import FRAME_FETCH_THING_BG, FrameCutState
import ops
from td.contracts_td import (
    GrainSplitFrame,
    MissingSharedProductError,
    TdFrameSource,
    load_grain_split_files,
    save_grain_split_files,
)

TD_MATERIAL_MANIFEST_PATH = os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "manifests", "td_material.json"
)
DEFAULT_FFMPEG_EXE = r"D:\tools\ffmpeg\bin\ffmpeg.exe"
DEFAULT_DJ_BASE_TEST_SETS = r"D:\codex\reviews-scratch\dj-base\manifests\test_sets.json"

BANDING_CATEGORIES: Tuple[str, ...] = ("sky", "dark_wall", "fog", "slow_fade", "lamp_glow")
CHROMA_PREPARED_CATEGORIES: Tuple[str, ...] = ("saturated_edges", "red_on_dark", "skin", "equal_brightness_edge")

# Canonical film-ID mapping for dj-base O01..O18 & B01..B26 so cross-manifest checks catch film leakage cleanly
_OWNER_FACE_FILM_MAP: Dict[str, str] = {
    **{f"O{i:02d}": "meridian" for i in (1, 2, 3, 4, 8, 9, 10, 11, 12, 13)},
    **{f"O{i:02d}": "tos" for i in (5, 6, 7, 14, 15, 16)},
    **{f"O{i:02d}": "cosmos" for i in (17, 18)},
}


def load_td_material_manifest(path: str = TD_MATERIAL_MANIFEST_PATH) -> Dict[str, Any]:
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def _load_dj_base_build_clips_and_films(
    dj_base_test_sets_path: Optional[str] = None,
) -> Tuple[set, set, set]:
    """Read `dj-base/manifests/test_sets.json` (strictly read-only) to extract build race clips,
    place IDs, and canonical `source_film` names for cross-manifest leak checking (MUST-FIX #8)."""
    if dj_base_test_sets_path is not None:
        p = str(dj_base_test_sets_path)
        if not os.path.isfile(p):
            raise FileNotFoundError(f"Explicit dj_base_test_sets_path does not exist: {p}")
    else:
        p = DEFAULT_DJ_BASE_TEST_SETS
        if not os.path.isfile(p):
            return set(), set(), set()
    with open(p, "r", encoding="utf-8") as fh:
        dj = json.load(fh)
    full = dj.get("full", {})
    dj_race_clips = {str(r["clip"]).strip().lower() for r in full.get("races", [])}
    dj_place_ids = {str(pl["id"]).strip() for pl in full.get("film_places", [])}

    stock_places_path = dj.get("paths", {}).get("stock_places_json", "")
    stock_films: Dict[str, str] = {}
    if stock_places_path and os.path.isfile(stock_places_path):
        with open(stock_places_path, "r", encoding="utf-8") as fh:
            sp = json.load(fh)
        for pid, info in sp.items():
            stock_films[str(pid)] = str(info.get("film", "")).strip().lower()

    dj_films = set()
    for pid in dj_place_ids:
        if pid in _OWNER_FACE_FILM_MAP:
            dj_films.add(_OWNER_FACE_FILM_MAP[pid])
        elif pid in stock_films and stock_films[pid]:
            dj_films.add(stock_films[pid])
    return dj_race_clips, dj_place_ids, dj_films


def validate_build_fresh_disjoint(
    manifest: Dict[str, Any],
    dj_base_test_sets_path: Optional[str] = None,
) -> Dict[str, Any]:
    """Assert ZERO overlap between `build` (including `dj-base/manifests/test_sets.json`) and
    `fresh_held_out` across IDs, seeds, paths, race clips, AND `source_film` (MUST-FIX #8)."""
    p2a = manifest["part_2a_exact_motion"]
    b_2a_ids = {x["id"] for x in p2a["build"]}
    f_2a_ids = {x["id"] for x in p2a["fresh_held_out"]}
    b_2a_seeds = {int(x["seed"]) for x in p2a["build"]}
    f_2a_seeds = {int(x["seed"]) for x in p2a["fresh_held_out"]}
    assert not (b_2a_ids & f_2a_ids), f"2a ID overlap: {b_2a_ids & f_2a_ids}"
    assert not (b_2a_seeds & f_2a_seeds), f"2a seed overlap: {b_2a_seeds & f_2a_seeds}"

    p2b = manifest["part_2b_real_motion"]
    b_race_ids = {x["id"] for x in p2b["races"]["build"]}
    f_race_ids = {x["id"] for x in p2b["races"]["fresh_held_out"]}
    b_race_clips = {str(x["clip"]).strip().lower() for x in p2b["races"]["build"]}
    f_race_clips = {str(x["clip"]).strip().lower() for x in p2b["races"]["fresh_held_out"]}
    assert not (b_race_ids & f_race_ids), f"2b race ID overlap: {b_race_ids & f_race_ids}"
    assert not (b_race_clips & f_race_clips), f"2b race clip leakage into fresh_held_out: {b_race_clips & f_race_clips}"

    b_pl_ids = {x["id"] for x in p2b["ordinary_film_places"]["build"]}
    f_pl_ids = {x["id"] for x in p2b["ordinary_film_places"]["fresh_held_out"]}
    b_pl_films = {str(x["source_film"]).strip().lower() for x in p2b["ordinary_film_places"]["build"]}
    f_pl_films = {str(x["source_film"]).strip().lower() for x in p2b["ordinary_film_places"]["fresh_held_out"]}
    assert not (b_pl_ids & f_pl_ids), f"2b film-place ID overlap: {b_pl_ids & f_pl_ids}"
    assert not (b_pl_films & f_pl_films), f"2b source_film leakage into fresh_held_out: {b_pl_films & f_pl_films}"
    req_cats = {"faces", "cloth", "lettering", "hair", "dark_scene", "calm_scene"}
    assert {x["category"] for x in p2b["ordinary_film_places"]["build"]} == req_cats
    assert {x["category"] for x in p2b["ordinary_film_places"]["fresh_held_out"]} == req_cats

    p2c = manifest["part_2c_really_soft_films"]
    b_soft_ids = {x["id"] for x in p2c["build"]}
    f_soft_ids = {x["id"] for x in p2c["fresh_held_out"]}
    b_soft_p = {os.path.normcase(x["path"]) for x in p2c["build"]}
    f_soft_p = {os.path.normcase(x["path"]) for x in p2c["fresh_held_out"]}
    b_soft_films = {str(x["source_film"]).strip().lower() for x in p2c["build"]}
    f_soft_films = {str(x["source_film"]).strip().lower() for x in p2c["fresh_held_out"]}
    assert not (b_soft_ids & f_soft_ids), f"2c soft ID overlap: {b_soft_ids & f_soft_ids}"
    assert not (b_soft_p & f_soft_p), f"2c soft path overlap: {b_soft_p & f_soft_p}"
    assert not (b_soft_films & f_soft_films), f"2c source_film leakage into fresh_held_out: {b_soft_films & f_soft_films}"

    # Real grain plate split check
    gp = manifest.get("real_grain_plates", {})
    b_gp_films = {str(gp["build"]["source_film"]).strip().lower()} if "build" in gp else set()
    f_gp_films = {str(gp["fresh_held_out"]["source_film"]).strip().lower()} if "fresh_held_out" in gp else set()
    b_gp_paths = {os.path.normcase(gp["build"]["path"])} if "build" in gp else set()
    f_gp_paths = {os.path.normcase(gp["fresh_held_out"]["path"])} if "fresh_held_out" in gp else set()
    assert not (b_gp_films & f_gp_films), f"Grain plate source_film overlap: {b_gp_films & f_gp_films}"

    # Part 2d banding split check (Entry #19: made 10/12-bit->8-bit poor + real local streams)
    assert "part_2d_banding" in manifest, "Manifest missing required part_2d_banding section (Entry #19)"
    p2d = manifest["part_2d_banding"]
    req_band_cats = set(BANDING_CATEGORIES)

    p2d_made = p2d["made_10_12bit_to_8bit_poor"]
    b_2d_made_ids = {x["id"] for x in p2d_made["build"]}
    f_2d_made_ids = {x["id"] for x in p2d_made["fresh_held_out"]}
    assert len(b_2d_made_ids) == len(p2d_made["build"]), "Duplicate IDs in part_2d_banding.made.build"
    assert len(f_2d_made_ids) == len(p2d_made["fresh_held_out"]), "Duplicate IDs in part_2d_banding.made.fresh_held_out"
    assert not (b_2d_made_ids & f_2d_made_ids), f"2d made ID overlap: {b_2d_made_ids & f_2d_made_ids}"
    assert {x["category"] for x in p2d_made["build"]} == req_band_cats, (
        f"2d made build categories mismatch: expected {req_band_cats}"
    )
    assert {x["category"] for x in p2d_made["fresh_held_out"]} == req_band_cats, (
        f"2d made fresh_held_out categories mismatch: expected {req_band_cats}"
    )
    b_2d_made_seeds = {int(x["seed"]) for x in p2d_made["build"]}
    f_2d_made_seeds = {int(x["seed"]) for x in p2d_made["fresh_held_out"]}
    assert len(b_2d_made_seeds) == len(p2d_made["build"]), "Duplicate seeds in part_2d_banding.made.build"
    assert len(f_2d_made_seeds) == len(p2d_made["fresh_held_out"]), "Duplicate seeds in part_2d_banding.made.fresh_held_out"
    assert not (b_2d_made_seeds & f_2d_made_seeds), f"2d made seed overlap: {b_2d_made_seeds & f_2d_made_seeds}"
    assert not ((b_2d_made_seeds | f_2d_made_seeds) & (b_2a_seeds | f_2a_seeds)), (
        f"2d made seeds overlap Part 2a seeds: {(b_2d_made_seeds | f_2d_made_seeds) & (b_2a_seeds | f_2a_seeds)}"
    )
    for x in p2d_made["build"] + p2d_made["fresh_held_out"]:
        assert int(x.get("source_bits", 0)) in (10, 12), f"2d made scene {x['id']!r} must be 10- or 12-bit"

    p2d_real = p2d["real_local_streams"]
    b_2d_real_ids = {x["id"] for x in p2d_real["build"]}
    f_2d_real_ids = {x["id"] for x in p2d_real["fresh_held_out"]}
    assert len(b_2d_real_ids) == len(p2d_real["build"]), "Duplicate IDs in part_2d_banding.real.build"
    assert len(f_2d_real_ids) == len(p2d_real["fresh_held_out"]), "Duplicate IDs in part_2d_banding.real.fresh_held_out"
    assert not (b_2d_real_ids & f_2d_real_ids), f"2d real ID overlap: {b_2d_real_ids & f_2d_real_ids}"
    assert {x["category"] for x in p2d_real["build"]} == req_band_cats, (
        f"2d real build categories mismatch: expected {req_band_cats}"
    )
    assert {x["category"] for x in p2d_real["fresh_held_out"]} == req_band_cats, (
        f"2d real fresh_held_out categories mismatch: expected {req_band_cats}"
    )
    b_2d_real_paths = {os.path.normcase(x["path"]) for x in p2d_real["build"]}
    f_2d_real_paths = {os.path.normcase(x["path"]) for x in p2d_real["fresh_held_out"]}
    b_2d_real_films = {str(x["source_film"]).strip().lower() for x in p2d_real["build"]}
    f_2d_real_films = {str(x["source_film"]).strip().lower() for x in p2d_real["fresh_held_out"]}
    assert not (b_2d_real_paths & f_2d_real_paths), f"2d real path overlap: {b_2d_real_paths & f_2d_real_paths}"
    assert not (b_2d_real_films & f_2d_real_films), f"2d real source_film overlap: {b_2d_real_films & f_2d_real_films}"

    # Part 2e prepared chroma split check (Entry #37)
    b_2e_ids: set = set()
    f_2e_ids: set = set()
    b_2e_paths: set = set()
    f_2e_paths: set = set()
    b_2e_films: set = set()
    f_2e_films: set = set()
    if "part_2e_chroma_prepared" in manifest:
        p2e = manifest["part_2e_chroma_prepared"]
        req_chroma_cats = set(CHROMA_PREPARED_CATEGORIES)
        b_2e_list = list(p2e.get("build", []))
        f_2e_list = list(p2e.get("fresh_held_out", []))
        b_2e_ids = {x["id"] for x in b_2e_list}
        f_2e_ids = {x["id"] for x in f_2e_list}
        assert len(b_2e_ids) == len(b_2e_list), "Duplicate IDs in part_2e_chroma_prepared.build"
        assert len(f_2e_ids) == len(f_2e_list), "Duplicate IDs in part_2e_chroma_prepared.fresh_held_out"
        assert not (b_2e_ids & f_2e_ids), f"2e chroma ID overlap: {b_2e_ids & f_2e_ids}"
        assert {x["category"] for x in b_2e_list} == req_chroma_cats, (
            f"2e chroma build categories mismatch: expected {req_chroma_cats}"
        )
        assert {x["category"] for x in f_2e_list} == req_chroma_cats, (
            f"2e chroma fresh_held_out categories mismatch: expected {req_chroma_cats}"
        )
        b_2e_paths = {os.path.normcase(x["path"]) for x in b_2e_list if x.get("path")}
        f_2e_paths = {os.path.normcase(x["path"]) for x in f_2e_list if x.get("path")}
        b_2e_films = {str(x["source_film"]).strip().lower() for x in b_2e_list if x.get("source_film")}
        f_2e_films = {str(x["source_film"]).strip().lower() for x in f_2e_list if x.get("source_film")}
        assert not (b_2e_paths & f_2e_paths), f"2e chroma path overlap: {b_2e_paths & f_2e_paths}"
        assert not (b_2e_films & f_2e_films), f"2e chroma source_film overlap: {b_2e_films & f_2e_films}"

    # Part 2f prepared pulse/breathing split check (Entry #38)
    b_2f_ids: set = set()
    f_2f_ids: set = set()
    b_2f_paths: set = set()
    f_2f_paths: set = set()
    b_2f_films: set = set()
    f_2f_films: set = set()
    if "part_2f_pulse_breathing_prepared" in manifest:
        p2f = manifest["part_2f_pulse_breathing_prepared"]
        b_2f_raw = p2f.get("build", [])
        f_2f_raw = p2f.get("fresh_held_out", [])
        b_2f_list = [b_2f_raw] if isinstance(b_2f_raw, dict) else list(b_2f_raw)
        f_2f_list = [f_2f_raw] if isinstance(f_2f_raw, dict) else list(f_2f_raw)
        b_2f_ids = {x["id"] for x in b_2f_list if "id" in x}
        f_2f_ids = {x["id"] for x in f_2f_list if "id" in x}
        assert len(b_2f_ids) == len(b_2f_list), "Duplicate IDs in part_2f_pulse_breathing_prepared.build"
        assert len(f_2f_ids) == len(f_2f_list), "Duplicate IDs in part_2f_pulse_breathing_prepared.fresh_held_out"
        assert not (b_2f_ids & f_2f_ids), f"2f pulse ID overlap: {b_2f_ids & f_2f_ids}"
        _p2f_path_keys = ("path", "master_path", "ordinary_path", "ordinary_types_csv", "poor_path", "poor_types_csv")
        b_2f_paths = {
            os.path.normcase(x[k]) for x in b_2f_list for k in _p2f_path_keys if isinstance(x.get(k), str) and x.get(k)
        }
        f_2f_paths = {
            os.path.normcase(x[k]) for x in f_2f_list for k in _p2f_path_keys if isinstance(x.get(k), str) and x.get(k)
        }
        b_2f_films = {str(x["source_film"]).strip().lower() for x in b_2f_list if x.get("source_film")}
        f_2f_films = {str(x["source_film"]).strip().lower() for x in f_2f_list if x.get("source_film")}
        assert not (b_2f_paths & f_2f_paths), f"2f pulse path overlap: {b_2f_paths & f_2f_paths}"
        assert not (b_2f_films & f_2f_films), f"2f pulse source_film overlap: {b_2f_films & f_2f_films}"

    # Include races source_film & global cross-section ID/file-path/film disjointness across all sections
    b_race_films = {str(x.get("source_film", x["clip"])).strip().lower() for x in p2b["races"]["build"]}
    f_race_films = {str(x.get("source_film", x["clip"])).strip().lower() for x in p2b["races"]["fresh_held_out"]}
    b_race_paths = {os.path.normcase(x["path"]) for x in p2b["races"]["build"]}
    f_race_paths = {os.path.normcase(x["path"]) for x in p2b["races"]["fresh_held_out"]}
    b_pl_paths = {os.path.normcase(x["path"]) for x in p2b["ordinary_film_places"]["build"]}
    f_pl_paths = {os.path.normcase(x["path"]) for x in p2b["ordinary_film_places"]["fresh_held_out"]}

    all_build_ids = b_2a_ids | b_race_ids | b_pl_ids | b_soft_ids | b_2d_made_ids | b_2d_real_ids | b_2e_ids | b_2f_ids
    all_fresh_ids = f_2a_ids | f_race_ids | f_pl_ids | f_soft_ids | f_2d_made_ids | f_2d_real_ids | f_2e_ids | f_2f_ids
    assert not (all_build_ids & all_fresh_ids), f"Cross-part ID leakage between build and fresh_held_out: {all_build_ids & all_fresh_ids}"

    all_build_films = b_race_films | b_pl_films | b_soft_films | b_gp_films | b_2d_real_films | b_2e_films | b_2f_films
    all_fresh_films = f_race_films | f_pl_films | f_soft_films | f_gp_films | f_2d_real_films | f_2e_films | f_2f_films
    assert not (all_build_films & all_fresh_films), (
        f"Cross-part source_film leakage between build and fresh_held_out: {all_build_films & all_fresh_films}"
    )

    all_build_paths = b_race_paths | b_pl_paths | b_soft_p | b_gp_paths | b_2d_real_paths | b_2e_paths | b_2f_paths
    all_fresh_paths = f_race_paths | f_pl_paths | f_soft_p | f_gp_paths | f_2d_real_paths | f_2e_paths | f_2f_paths
    assert not (all_build_paths & all_fresh_paths), (
        f"Cross-section file-path leakage between build and fresh_held_out: {all_build_paths & all_fresh_paths}"
    )

    # Cross-check against dj-base/manifests/test_sets.json so fresh_held_out is truly unseen!
    dj_path = (
        dj_base_test_sets_path
        if dj_base_test_sets_path is not None
        else manifest.get("local_tools", {}).get("dj_base_test_sets")
    )
    dj_race_clips, dj_place_ids, dj_films = _load_dj_base_build_clips_and_films(dj_path)
    assert not (f_race_clips & dj_race_clips), (
        f"fresh_held_out races leak dj-base clips: {f_race_clips & dj_race_clips}"
    )
    assert not ((f_pl_ids | f_2d_real_ids | f_2e_ids | f_2f_ids) & dj_place_ids), (
        f"fresh_held_out film places leak dj-base place IDs: {(f_pl_ids | f_2d_real_ids | f_2e_ids | f_2f_ids) & dj_place_ids}"
    )
    assert not (all_fresh_films & dj_films), (
        f"fresh_held_out source_films leak dj-base build films: {all_fresh_films & dj_films}"
    )

    return {
        "part_2a": {"build": sorted(b_2a_ids), "fresh_held_out": sorted(f_2a_ids)},
        "part_2b_races": {
            "build": sorted(b_race_ids),
            "fresh_held_out": sorted(f_race_ids),
            "build_clips": sorted(b_race_clips),
            "fresh_clips": sorted(f_race_clips),
        },
        "part_2b_places": {
            "build": sorted(b_pl_ids),
            "fresh_held_out": sorted(f_pl_ids),
            "build_films": sorted(b_pl_films),
            "fresh_films": sorted(f_pl_films),
        },
        "part_2c_soft": {
            "build": sorted(b_soft_ids),
            "fresh_held_out": sorted(f_soft_ids),
            "build_films": sorted(b_soft_films),
            "fresh_films": sorted(f_soft_films),
        },
        "part_2d_banding": {
            "made_build": sorted(b_2d_made_ids),
            "made_fresh_held_out": sorted(f_2d_made_ids),
            "real_build": sorted(b_2d_real_ids),
            "real_fresh_held_out": sorted(f_2d_real_ids),
            "real_build_films": sorted(b_2d_real_films),
            "real_fresh_films": sorted(f_2d_real_films),
        },
        "part_2e_chroma_prepared": {
            "build": sorted(b_2e_ids),
            "fresh_held_out": sorted(f_2e_ids),
            "build_films": sorted(b_2e_films),
            "fresh_films": sorted(f_2e_films),
        },
        "part_2f_pulse_breathing_prepared": {
            "build": sorted(b_2f_ids),
            "fresh_held_out": sorted(f_2f_ids),
            "build_films": sorted(b_2f_films),
            "fresh_films": sorted(f_2f_films),
        },
        "dj_base_cross_checked": bool(dj_race_clips or dj_films),
    }


def scan_local_soft_candidates(manifest: Optional[Dict[str, Any]] = None) -> Dict[str, List[Dict[str, Any]]]:
    """Verify ONLY existing local files on this machine (ZERO downloads!) for Part 2c soft films."""
    m = manifest or load_td_material_manifest()
    out: Dict[str, List[Dict[str, Any]]] = {"build": [], "fresh_held_out": []}
    for split in ("build", "fresh_held_out"):
        for item in m["part_2c_really_soft_films"][split]:
            p = str(item["path"])
            exists = os.path.isfile(p)
            size_bytes = os.path.getsize(p) if exists else 0
            out[split].append(
                {
                    "id": item["id"],
                    "source_film": item.get("source_film", ""),
                    "path": p,
                    "exists": exists,
                    "size_bytes": size_bytes,
                    "reason": item["reason"],
                }
            )
    return out


# ==============================================================================
# Read-Only Raw Media & .nvf Readers (Part 2b Real Motion — MUST-FIX #7)
# ==============================================================================
def read_yuv420_frame(
    path: str,
    frame_idx: int,
    width: int,
    height: int,
    *,
    bits: int = 10,
    scale_8bit_to_10bit: str = "full",
    crop: Optional[Tuple[int, int, int, int]] = None,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Read one planar 4:2:0 frame from a local `.yuv` file into float32 10-bit code space `(Y4, UV_h)`.

    Matches `soft/n/data.py:planes` (10-bit `<u2` verbatim; 8-bit scaled by `*(1023.0 / 255.0)` by default,
    or `scale_8bit_to_10bit="shift2"` when legacy `<< 2` is explicitly requested).
    """
    if not os.path.isfile(path):
        raise FileNotFoundError(f"Local YUV file not found: {path}")
    W, H = int(width), int(height)
    Wc, Hc = (W + 1) // 2, (H + 1) // 2
    n_y = W * H
    n_uv = Wc * Hc
    n_samples = n_y + 2 * n_uv
    bpe = 2 if int(bits) > 8 else 1
    frame_bytes = n_samples * bpe

    with open(path, "rb") as fh:
        fh.seek(int(frame_idx) * frame_bytes)
        buf = fh.read(frame_bytes)
    if len(buf) != frame_bytes:
        raise EOFError(f"Truncated YUV frame {frame_idx} in {path}: got {len(buf)} of {frame_bytes} bytes")

    if bpe == 2:
        arr = np.frombuffer(buf, dtype="<u2").astype(np.float32)
    else:
        scale = (1023.0 / 255.0) if scale_8bit_to_10bit == "full" else 4.0
        arr = np.frombuffer(buf, dtype=np.uint8).astype(np.float32) * scale

    Y = torch.from_numpy(arr[:n_y].reshape(H, W).copy())
    U = torch.from_numpy(arr[n_y : n_y + n_uv].reshape(Hc, Wc).copy())
    V = torch.from_numpy(arr[n_y + n_uv :].reshape(Hc, Wc).copy())
    UV = torch.stack([U, V], dim=0)

    if crop is not None:
        cx, cy, cw, ch = (int(v) for v in crop)
        cx, cy = (cx // 2) * 2, (cy // 2) * 2
        cw, ch = (cw // 2) * 2, (ch // 2) * 2
        Y = Y[cy : cy + ch, cx : cx + cw].contiguous()
        UV = UV[:, cy // 2 : (cy + ch) // 2, cx // 2 : (cx + cw) // 2].contiguous()
    return Y, UV


def parse_y4m_header(path: str) -> Dict[str, Any]:
    """Parse `YUV4MPEG2` stream header without decoding frames."""
    if not os.path.isfile(path):
        raise FileNotFoundError(f"Local Y4M file not found: {path}")
    with open(path, "rb") as fh:
        line = fh.readline()
    if not line.startswith(b"YUV4MPEG2"):
        raise ValueError(f"Not a valid YUV4MPEG2 file: {path}")
    header_len = len(line)
    toks = line.decode("ascii", errors="replace").strip().split()
    width = height = 0
    colorspace = "420"
    for tok in toks[1:]:
        if tok.startswith("W"):
            width = int(tok[1:])
        elif tok.startswith("H"):
            height = int(tok[1:])
        elif tok.startswith("C"):
            colorspace = tok[1:]
    bits = 10 if "p10" in colorspace.lower() else 8
    bpe = 2 if bits > 8 else 1
    frame_payload = (width * height + 2 * (width // 2) * (height // 2)) * bpe
    file_size = os.path.getsize(path)
    n_frames = max(0, (file_size - header_len) // (frame_payload + 6))
    return {
        "width": width,
        "height": height,
        "bits": bits,
        "colorspace": colorspace,
        "header_len": header_len,
        "frame_payload_bytes": frame_payload,
        "n_frames": n_frames,
    }


def read_y4m_frame(
    path: str,
    frame_idx: int,
    *,
    crop: Optional[Tuple[int, int, int, int]] = None,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Read one frame from a local `.y4m` file into float32 10-bit code space matching `soft/n/data.py:planes`."""
    hdr = parse_y4m_header(path)
    W, H = int(hdr["width"]), int(hdr["height"])
    bits = int(hdr["bits"])
    Wc, Hc = (W + 1) // 2, (H + 1) // 2
    n_y = W * H
    n_uv = Wc * Hc
    payload_bytes = int(hdr["frame_payload_bytes"])
    offset = int(hdr["header_len"]) + int(frame_idx) * (payload_bytes + 6)

    with open(path, "rb") as fh:
        fh.seek(offset)
        f_hdr = fh.read(6)
        if not f_hdr.startswith(b"FRAME"):
            raise ValueError(f"Expected Y4M FRAME marker at frame {frame_idx} in {path}, got {f_hdr!r}")
        buf = fh.read(payload_bytes)
    if len(buf) != payload_bytes:
        raise EOFError(f"Truncated Y4M frame {frame_idx} in {path}")

    if bits > 8:
        arr = np.frombuffer(buf, dtype="<u2").astype(np.float32)
    else:
        # Exact `soft/n/data.py:planes` conversion for 8-bit y4m
        arr = np.frombuffer(buf, dtype=np.uint8).astype(np.float32) * (1023.0 / 255.0)

    Y = torch.from_numpy(arr[:n_y].reshape(H, W).copy())
    U = torch.from_numpy(arr[n_y : n_y + n_uv].reshape(Hc, Wc).copy())
    V = torch.from_numpy(arr[n_y + n_uv :].reshape(Hc, Wc).copy())
    UV = torch.stack([U, V], dim=0)

    if crop is not None:
        cx, cy, cw, ch = (int(v) for v in crop)
        cx, cy = (cx // 2) * 2, (cy // 2) * 2
        cw, ch = (cw // 2) * 2, (ch // 2) * 2
        Y = Y[cy : cy + ch, cx : cx + cw].contiguous()
        UV = UV[:, cy // 2 : (cy + ch) // 2, cx // 2 : (cx + cw) // 2].contiguous()
    return Y, UV


def read_nvf_motion_pair(
    nvf_path: str,
    pair_k: int,
    lo: int,
    device: torch.device = torch.device("cpu"),
    *,
    crop: Optional[Tuple[int, int, int, int]] = None,
    full_size: Tuple[int, int] = (3840, 2160),
) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
    """Read raw NVIDIA optical flow pair `(fwd_half, bwd_half)` in half-px units from a `.nvf` file.

    Matches `soft/n/data.py:nvof` (`V_4k = raw * 4.0` -> half-px units `V_half = V_4k / 2.0 = raw * 2.0`).
    When `crop=(x, y, w, h)` is given on a full-frame `.nvf`, slices the coarse flow grid cleanly
    over the cropped region so spatial coordinates align with cropped frames.
    """
    if not nvf_path or not os.path.isfile(nvf_path):
        return None
    with open(nvf_path, "rb") as fh:
        fh.read(4)
        N, _w, _h, _g, cw, ch = struct.unpack("<6i", fh.read(24))
        t = int(pair_k) - int(lo)
        if not (0 <= t < N):
            return None
        fh.seek(28 + t * 18 * cw * ch)
        # data.py multiplies by 4 for 4K px; half-px units = 4K px / 2 = * 2.0
        V = np.fromfile(fh, np.float32, 4 * cw * ch).reshape(4, ch, cw) * 2.0
    fwd = torch.from_numpy(V[:2].copy()).to(device=device, dtype=torch.float32)
    bwd = torch.from_numpy(V[2:].copy()).to(device=device, dtype=torch.float32)

    if crop is not None:
        fw_full, fh_full = int(full_size[0]), int(full_size[1])
        cx, cy, crop_w, crop_h = (int(v) for v in crop)
        step_x = fw_full / float(cw)
        step_y = fh_full / float(ch)
        for dim_name, val, step in (("x", cx, step_x), ("y", cy, step_y), ("w", crop_w, step_x), ("h", crop_h, step_y)):
            rem = abs((val / step) - round(val / step))
            if rem > 1e-4:
                warnings.warn(
                    f"read_nvf_motion_pair crop.{dim_name}={val} is not aligned to NVOF grid step {step:g} px "
                    f"(grid={cw}x{ch} over {fw_full}x{fh_full}); rounding to nearest NVOF cell.",
                    UserWarning,
                    stacklevel=2,
                )
        gx0 = max(0, min(cw - 1, int(round(cx / step_x))))
        gy0 = max(0, min(ch - 1, int(round(cy / step_y))))
        gx1 = max(gx0 + 1, min(cw, int(round((cx + crop_w) / step_x))))
        gy1 = max(gy0 + 1, min(ch, int(round((cy + crop_h) / step_y))))
        fwd = fwd[:, gy0:gy1, gx0:gx1].contiguous()
        bwd = bwd[:, gy0:gy1, gx0:gx1].contiguous()
    return fwd, bwd


def load_part2b_clip_frames(
    entry: Dict[str, Any],
    *,
    max_frames: int = 6,
    crop: Optional[Tuple[int, int, int, int]] = None,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
) -> Tuple[List[Tuple[torch.Tensor, torch.Tensor]], List[int]]:
    """Load real local Part 2b frames (`.yuv`, `.y4m`, or `.mkv`/`.mp4`) into float32 10-bit `(Y4, UV_h)` pairs.

    Returns `(frames_yu, logical_frame_indices)` where `logical_frame_indices` matches the race `lo..hi`
    index scheme when `lo`/`hi`/`spacing` are present, else `0..N-1`.
    """
    path = str(entry["path"])
    if not os.path.isfile(path):
        raise FileNotFoundError(f"Part 2b local clip not found: {path}")
    eff_crop = crop if crop is not None else (tuple(entry["crop"]) if entry.get("crop") else None)
    ext = os.path.splitext(path)[1].lower()

    if "lo" in entry and "hi" in entry and "spacing" in entry:
        lo = int(entry["lo"])
        hi = int(entry["hi"])
        start = int(entry.get("start_frame", 0))
        spacing = int(entry["spacing"])
        rel_indices = list(range(lo, hi + 1))[: int(max_frames)]
        abs_indices = [start + k * spacing for k in rel_indices]
    else:
        rel_indices = list(range(int(max_frames)))
        abs_indices = rel_indices

    frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
    if ext == ".y4m":
        for fi in abs_indices:
            frames.append(read_y4m_frame(path, fi, crop=eff_crop))
        return frames, rel_indices

    if ext == ".yuv":
        W, H = int(entry["width"]), int(entry["height"])
        bits = int(entry.get("bits", 10))
        for fi in abs_indices:
            frames.append(read_yuv420_frame(path, fi, W, H, bits=bits, crop=eff_crop))
        return frames, rel_indices

    # Container formats (.mkv / .mp4): decode first N frames via local ffmpeg into yuv420p10le
    if not os.path.isfile(ffmpeg_exe):
        raise FileNotFoundError(f"Local ffmpeg missing for decoding {path}: {ffmpeg_exe}")
    W, H = int(entry["width"]), int(entry["height"])
    n_dec = len(abs_indices)
    with tempfile.TemporaryDirectory(prefix="td_dec2b_") as tmpd:
        raw_out = os.path.join(tmpd, "frames.yuv")
        cmd = [
            ffmpeg_exe,
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-i",
            path,
            "-frames:v",
            str(n_dec),
            "-pix_fmt",
            "yuv420p10le",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            "-f",
            "rawvideo",
            raw_out,
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if proc.returncode != 0:
            raise RuntimeError(f"ffmpeg decode failed for {path}: {proc.stderr}")
        for idx_f in range(n_dec):
            frames.append(read_yuv420_frame(raw_out, idx_f, W, H, bits=10, crop=eff_crop))
    return frames, rel_indices


# ==============================================================================
# Part 2a Real 35mm Film Grain Plate Loader (MUST-FIX #6; Offline Prep ONLY!)
# ==============================================================================
def load_real_film_grain_plate(
    height: int,
    width: int,
    sigma_10bit: float,
    frame_idx: int,
    seed: int,
    *,
    split: str = "build",
    manifest: Optional[Dict[str, Any]] = None,
) -> Tuple[torch.Tensor, torch.Tensor, Dict[str, Any]]:
    """Extract a real 35mm film grain plate `(grain_y [H, W], grain_uv [2, H/2, W/2], provenance)`
    strictly from existing local grainy 35mm film `.yuv` files on disk (MUST-FIX #6, ZERO downloads).

    Method (offline Part 2a test-material construction ONLY — NEVER called inside TD runtime T1..T5):
      - Reads two adjacent frames `(t0, t1)` of the split's local 35mm film scan (`B11.yuv` for `build`,
        `B19.yuv` for `fresh_held_out`) on the verified calm flat tile `(tx, ty, tw, th)`.
      - Forms temporal difference `(F_{t1} - F_{t0}) / sqrt(2)` and removes 16x16 block DC means to
        eliminate any faint exposure drift while keeping 100% of authentic 35mm emulsion clumping and
        amplitude statistics.
      - Scales chroma grain using the ACTUAL measured `(std_u/std_y, std_v/std_y)` ratio from the real
        35mm film scan (zero invented chroma scaling ratio!).
      - Seamlessly reflect-tiles and deterministically rolls/flips per `(seed, frame_idx)` to `(height, width)`.
    """
    H4, W4 = int(height), int(width)
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    if sigma_10bit <= 0.0:
        return (
            torch.zeros((H4, W4), dtype=torch.float32),
            torch.zeros((2, H, W), dtype=torch.float32),
            {"kind": "zero_grain", "sigma_10bit": 0.0},
        )

    m = manifest or load_td_material_manifest()
    gp_cfg = m["real_grain_plates"][split]
    src_path = str(gp_cfg["path"])
    if not os.path.isfile(src_path):
        raise FileNotFoundError(f"Real 35mm film grain plate source not found on disk: {src_path}")

    n_src = int(gp_cfg["n_frames"])
    pair_count = max(1, n_src - 1)
    t0 = (int(frame_idx) + int(seed)) % pair_count
    t1 = t0 + 1
    tx, ty, tw, th = (int(v) for v in gp_cfg["tile_xywh"])

    y0, uv0 = read_yuv420_frame(src_path, t0, int(gp_cfg["width"]), int(gp_cfg["height"]), bits=int(gp_cfg["bits"]), crop=(tx, ty, tw, th))
    y1, uv1 = read_yuv420_frame(src_path, t1, int(gp_cfg["width"]), int(gp_cfg["height"]), bits=int(gp_cfg["bits"]), crop=(tx, ty, tw, th))

    def _detrend_tile(diff_tile: torch.Tensor, blk: int) -> torch.Tensor:
        th_i, tw_i = diff_tile.shape
        bh, bw = max(1, th_i // blk), max(1, tw_i // blk)
        trimmed = diff_tile[: bh * blk, : bw * blk]
        blk_mean = trimmed.reshape(bh, blk, bw, blk).mean(dim=(1, 3), keepdim=True)
        out_t = (trimmed.reshape(bh, blk, bw, blk) - blk_mean).reshape(bh * blk, bw * blk)
        return out_t - out_t.mean()

    inv_s2 = 1.0 / math.sqrt(2.0)
    dy_raw = _detrend_tile((y1 - y0) * inv_s2, blk=16)
    du_raw = _detrend_tile((uv1[0] - uv0[0]) * inv_s2, blk=8)
    dv_raw = _detrend_tile((uv1[1] - uv0[1]) * inv_s2, blk=8)

    native_std_y = float(dy_raw.std().clamp(min=1e-6))
    native_std_u = float(du_raw.std())
    native_std_v = float(dv_raw.std())
    scale = float(sigma_10bit) / native_std_y

    dy_scaled = dy_raw * scale
    du_scaled = du_raw * scale
    dv_scaled = dv_raw * scale

    rng = np.random.default_rng(int(seed) * 1009 + int(frame_idx) * 37 + 13)

    def _tile_to_size(tile_t: torch.Tensor, out_h: int, out_w: int, flip_h: bool, flip_v: bool, sy: int, sx: int) -> torch.Tensor:
        t_np = tile_t.numpy()
        if flip_h:
            t_np = t_np[:, ::-1]
        if flip_v:
            t_np = t_np[::-1, :]
        # Mirror-concatenate into 2x2 symmetric seamless period so tiling has zero seams
        row_p = np.concatenate([t_np, t_np[:, ::-1]], axis=1)
        per = np.concatenate([row_p, row_p[::-1, :]], axis=0)
        reps_y = (out_h // per.shape[0]) + 2
        reps_x = (out_w // per.shape[1]) + 2
        tiled = np.tile(per, (reps_y, reps_x))
        ry = sy % per.shape[0]
        rx = sx % per.shape[1]
        crop_arr = tiled[ry : ry + out_h, rx : rx + out_w].astype(np.float32, copy=True)
        crop_arr -= float(crop_arr.mean())
        return torch.from_numpy(crop_arr)

    fh_flag = bool(rng.integers(0, 2))
    fv_flag = bool(rng.integers(0, 2))
    shift_y = int(rng.integers(0, 256))
    shift_x = int(rng.integers(0, 256))

    gy = _tile_to_size(dy_scaled, H4, W4, fh_flag, fv_flag, shift_y * 2, shift_x * 2)
    gu = _tile_to_size(du_scaled, H, W, fh_flag, fv_flag, shift_y, shift_x)
    gv = _tile_to_size(dv_scaled, H, W, fh_flag, fv_flag, shift_y, shift_x)
    # L4: Normalize luma strictly to requested sigma_10bit AND apply the exact same post-tile gain factor
    # to gu/gv so authentic measured real-scan (std_u/std_y, std_v/std_y) ratios stay matched!
    y_norm_gain = float(sigma_10bit) / float(gy.std().clamp(min=1e-6))
    gy = gy * y_norm_gain
    gu = gu * y_norm_gain
    gv = gv * y_norm_gain

    prov = {
        "kind": "real_35mm_film_plate",
        "plate_id": str(gp_cfg["id"]),
        "split": str(split),
        "source_film": str(gp_cfg["source_film"]),
        "source_file": src_path,
        "frame_pair": [int(t0), int(t1)],
        "tile_xywh": [tx, ty, tw, th],
        "native_std_y_10bit": round(native_std_y, 4),
        "native_uv_to_y_ratio": [round(native_std_u / native_std_y, 4), round(native_std_v / native_std_y, 4)],
        "target_sigma_10bit": float(sigma_10bit),
    }
    return gy, torch.stack([gu, gv], dim=0), prov


def generate_synthetic_gaussian_grain_for_unit_test(
    height: int,
    width: int,
    sigma_10bit: float,
    seed: int,
) -> torch.Tensor:
    """Explicit synthetic Gaussian noise helper strictly for isolated unit tests (NEVER real 35mm film grain)."""
    if sigma_10bit <= 0.0:
        return torch.zeros((height, width), dtype=torch.float32)
    gen = torch.Generator(device="cpu").manual_seed(int(seed))
    white = torch.randn((height, width), generator=gen, dtype=torch.float32)
    white = white - white.mean()
    std = float(white.std().clamp(min=1e-6))
    return white * (float(sigma_10bit) / std)


# ==============================================================================
# Part 2a: Deterministic Sharp Scene & Exact-Motion Sequence Generator
# ==============================================================================
def _ensure_even_dims(height: int, width: int) -> Tuple[int, int]:
    h = max(32, (int(height) // 4) * 4)
    w = max(32, (int(width) // 4) * 4)
    return h, w


def build_sharp_canvas(height: int, width: int, seed: int = 1000) -> Tuple[np.ndarray, np.ndarray, Dict[str, Tuple[int, int, int, int]]]:
    """Generate a deterministic sharp 10-bit `(Y [H,W], UV [2,H/2,W/2])` canvas with 6 named regions:
      - `skin`, `hair`, `cloth`, `lettering`, `moving_edge`, `plain_wall`.
    """
    H, W = _ensure_even_dims(height, width)
    rng = np.random.default_rng(int(seed))

    zw = W // 3
    zh = H // 2
    regions: Dict[str, Tuple[int, int, int, int]] = {
        "skin": (0, 0, zw, zh),
        "hair": (zw, 0, zw, zh),
        "cloth": (2 * zw, 0, W - 2 * zw, zh),
        "lettering": (0, zh, zw, H - zh),
        "moving_edge": (zw, zh, zw, H - zh),
        "plain_wall": (2 * zw, zh, W - 2 * zw, H - zh),
    }

    yy, xx = np.meshgrid(np.arange(H, dtype=np.float32), np.arange(W, dtype=np.float32), indexing="ij")
    Y = np.full((H, W), 480.0, dtype=np.float32)
    U4 = np.full((H, W), 512.0, dtype=np.float32)
    V4 = np.full((H, W), 512.0, dtype=np.float32)

    # 1. Skin
    x0, y0, rw, rh = regions["skin"]
    sx, sy = xx[y0 : y0 + rh, x0 : x0 + rw], yy[y0 : y0 + rh, x0 : x0 + rw]
    xn = (sx - (x0 + 0.5 * rw)) / max(1.0, 0.5 * rw)
    yn = (sy - (y0 + 0.5 * rh)) / max(1.0, 0.5 * rh)
    pores = 14.0 * np.sin(sx * 1.45 + 0.3 * sy) * np.cos(sy * 1.35 - 0.2 * sx)
    Y[y0 : y0 + rh, x0 : x0 + rw] = 610.0 - 95.0 * (xn * xn + yn * yn) + pores
    U4[y0 : y0 + rh, x0 : x0 + rw] = 455.0 - 15.0 * xn
    V4[y0 : y0 + rh, x0 : x0 + rw] = 585.0 + 18.0 * yn

    # 2. Hair
    x0, y0, rw, rh = regions["hair"]
    hx, hy = xx[y0 : y0 + rh, x0 : x0 + rw], yy[y0 : y0 + rh, x0 : x0 + rw]
    phase = 1.65 * hx + 4.5 * np.sin(hy * 0.08 + float(seed % 7))
    strands = 120.0 * np.sin(phase) + 55.0 * np.sin(2.3 * phase + 0.7)
    Y[y0 : y0 + rh, x0 : x0 + rw] = 360.0 + strands
    U4[y0 : y0 + rh, x0 : x0 + rw] = 478.0 + 18.0 * np.cos(phase * 0.5)
    V4[y0 : y0 + rh, x0 : x0 + rw] = 548.0 + 16.0 * np.sin(phase * 0.5)

    # 3. Cloth (distinct U/V weave for colour-apart verification)
    x0, y0, rw, rh = regions["cloth"]
    cx, cy = xx[y0 : y0 + rh, x0 : x0 + rw], yy[y0 : y0 + rh, x0 : x0 + rw]
    warp = np.sin(cx * (math.pi / 2.2))
    weft = np.cos(cy * (math.pi / 2.2))
    twill = np.sin((cx + cy) * (math.pi / 3.0))
    Y[y0 : y0 + rh, x0 : x0 + rw] = 520.0 + 115.0 * warp * weft + 65.0 * twill
    U4[y0 : y0 + rh, x0 : x0 + rw] = 560.0 + 70.0 * warp
    V4[y0 : y0 + rh, x0 : x0 + rw] = 445.0 + 65.0 * weft

    # 4. Lettering
    x0, y0, rw, rh = regions["lettering"]
    txt_img = np.full((rh, rw), 160, dtype=np.uint8)
    scale = max(0.45, min(rw / 240.0, rh / 140.0))
    thick = max(1, int(round(scale * 1.6)))
    lines = ["TD 4K DETAIL", "ABCDEF 01234", "SHARP EDGE"]
    for li, text in enumerate(lines):
        ty = int((li + 1) * rh / (len(lines) + 1)) + int(6 * scale)
        tx = max(4, int(rw * 0.06))
        cv2.putText(txt_img, text, (tx, ty), cv2.FONT_HERSHEY_SIMPLEX, scale, 880 // 4, thick, cv2.LINE_AA)
    bar_y0 = max(0, int(rh * 0.82))
    bar_y1 = min(rh, int(rh * 0.94))
    for bx in range(max(4, rw // 12), rw - max(4, rw // 12)):
        period = 2 if bx < rw // 2 else 3
        txt_img[bar_y0:bar_y1, bx] = 220 if ((bx // period) % 2 == 0) else 40
    Y[y0 : y0 + rh, x0 : x0 + rw] = txt_img.astype(np.float32) * 4.0
    U4[y0 : y0 + rh, x0 : x0 + rw] = 512.0
    V4[y0 : y0 + rh, x0 : x0 + rw] = 512.0

    # 5. Moving edge zone
    x0, y0, rw, rh = regions["moving_edge"]
    ex, ey = xx[y0 : y0 + rh, x0 : x0 + rw] - x0, yy[y0 : y0 + rh, x0 : x0 + rw] - y0
    diag = (ex - 0.7 * ey) > (0.25 * rw)
    tex_l = 300.0 + 75.0 * np.sin(ex * 1.1) * np.sin(ey * 1.1)
    tex_r = 710.0 + 60.0 * np.cos(ex * 1.3 + ey * 0.7)
    Y[y0 : y0 + rh, x0 : x0 + rw] = np.where(diag, tex_r, tex_l)
    U4[y0 : y0 + rh, x0 : x0 + rw] = np.where(diag, 420.0, 600.0)
    V4[y0 : y0 + rh, x0 : x0 + rw] = np.where(diag, 610.0, 420.0)

    # 6. Plain wall
    x0, y0, rw, rh = regions["plain_wall"]
    wx, wy = (xx[y0 : y0 + rh, x0 : x0 + rw] - x0) / max(1.0, rw), (yy[y0 : y0 + rh, x0 : x0 + rw] - y0) / max(1.0, rh)
    Y[y0 : y0 + rh, x0 : x0 + rw] = 470.0 + 40.0 * wx + 25.0 * wy
    U4[y0 : y0 + rh, x0 : x0 + rw] = 500.0 + 10.0 * wx
    V4[y0 : y0 + rh, x0 : x0 + rw] = 524.0 - 8.0 * wy

    jitter_u = float(rng.uniform(-12.0, 12.0))
    jitter_v = float(rng.uniform(-12.0, 12.0))
    U4 = np.clip(U4 + jitter_u, 96.0, 928.0)
    V4 = np.clip(V4 + jitter_v, 96.0, 928.0)
    Y = np.clip(Y, 64.0, 940.0)

    UV = np.stack(
        [
            U4.reshape(H // 2, 2, W // 2, 2).mean(axis=(1, 3)),
            V4.reshape(H // 2, 2, W // 2, 2).mean(axis=(1, 3)),
        ],
        axis=0,
    ).astype(np.float32)
    return Y.astype(np.float32), UV, regions


def _sample_canvas_bicubic(
    Y_pad: torch.Tensor,
    UV_pad: torch.Tensor,
    src_x4: torch.Tensor,
    src_y4: torch.Tensor,
    *,
    peak: float = 1023.0,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Sample luma and 4:2:0 chroma using exact `top_left` chroma siting (H14), matching
    `stations/frame_fetch.py:530-540` where chroma sample `(i, j)` sits at even luma pixel `(2*i, 2*j)`
    (`pos_uv = 0.5 * src_x4[::2, ::2]`, NOT center-sited `0.5 * src_x4[::2, ::2] - 0.25`)."""
    Hp, Wp = Y_pad.shape
    Hp_uv, Wp_uv = UV_pad.shape[-2], UV_pad.shape[-1]
    gx = (src_x4 + 0.5) * (2.0 / Wp) - 1.0
    gy = (src_y4 + 0.5) * (2.0 / Hp) - 1.0
    grid4 = torch.stack([gx, gy], dim=-1)[None]
    y_out = Fn.grid_sample(Y_pad[None, None], grid4, mode="bicubic", padding_mode="reflection", align_corners=False)[0, 0]

    H2, W2 = (src_x4.shape[0] + 1) // 2, (src_x4.shape[1] + 1) // 2
    # Exact top_left 4:2:0 siting: half-res coordinate u = 0.5 * src_x4[2j, 2i], mapped via align_corners=False.
    gxc = (0.5 * src_x4[::2, ::2] + 0.5) * (2.0 / Wp_uv) - 1.0
    gyc = (0.5 * src_y4[::2, ::2] + 0.5) * (2.0 / Hp_uv) - 1.0
    gridc = torch.stack([gxc, gyc], dim=-1)[None]
    uv_out = Fn.grid_sample(UV_pad[None], gridc, mode="bicubic", padding_mode="reflection", align_corners=False)[0]
    assert uv_out.shape == (2, H2, W2)
    y_lo = (64.0 / 1023.0) * peak
    y_hi = (940.0 / 1023.0) * peak
    uv_hi = (960.0 / 1023.0) * peak
    return y_out.clamp(y_lo, y_hi), uv_out.clamp(y_lo, uv_hi)


@dataclass
class ExactMotionSequence:
    """Generated Part 2a / Part 2d sequence with sharp/clean originals, exact motion, thing labels, and masks."""

    scene_id: str
    motion_kind: str
    seed: int
    height: int
    width: int
    n_frames: int
    orig_frames: List[Tuple[torch.Tensor, torch.Tensor]]
    exact_flows_half: Dict[int, Dict[int, Tuple[torch.Tensor, torch.Tensor]]]
    thing_labels_half: List[torch.Tensor]
    cut_states: List[FrameCutState]
    regions: Dict[str, Tuple[int, int, int, int]]
    edge_masks: List[torch.Tensor]
    occluded_masks: List[torch.Tensor]
    source_bits: int = 10


def generate_exact_motion_sequence(
    motion_kind: str,
    *,
    height: int = 2160,
    width: int = 3840,
    n_frames: int = 10,
    seed: int = 1000,
    params: Optional[Dict[str, Any]] = None,
    scene_id: Optional[str] = None,
    source_bits: int = 10,
) -> ExactMotionSequence:
    """Generate a deterministic sharp sequence moved by exact known analytic motion.

    Note (H14): 4:2:0 chroma planes use exact `top_left` siting via `_sample_canvas_bicubic`
    matching `stations/frame_fetch.py:530-540` (chroma sample `(i, j)` at even luma pixel `(2*i, 2*j)`).
    """
    bits = int(source_bits)
    if bits not in (8, 10, 12):
        raise ValueError(f"source_bits must be 8, 10, or 12, got {bits}")
    peak = float((1 << bits) - 1)
    bit_scale = peak / 1023.0
    H4, W4 = _ensure_even_dims(height, width)
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    p = dict(params or {})
    sid = scene_id or f"exact_{motion_kind}_{seed}"

    pad = max(16, min(128, min(H4, W4) // 4))
    pad = (pad // 4) * 4
    Y_core, UV_core, regions_view = build_sharp_canvas(H4, W4, seed=seed)
    if bits != 10:
        Y_core = Y_core * bit_scale
        UV_core = UV_core * bit_scale
    Y_pad = torch.from_numpy(np.pad(Y_core, ((pad, pad), (pad, pad)), mode="reflect").copy())
    UV_pad = torch.from_numpy(
        np.pad(UV_core, ((0, 0), (pad // 2, pad // 2), (pad // 2, pad // 2)), mode="reflect").copy()
    )

    y4, x4 = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32) + 0.5,
        torch.arange(W, dtype=torch.float32) + 0.5,
        indexing="ij",
    )
    x4_h = 2.0 * xh - 0.5
    y4_h = 2.0 * yh - 0.5
    cx4 = (W4 - 1) * 0.5
    cy4 = (H4 - 1) * 0.5

    def _inv_map_bg(t: float, gx: torch.Tensor, gy: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        if motion_kind == "slow_part_pixel_pan":
            dx = float(p.get("dx_4k", 0.35))
            dy = float(p.get("dy_4k", 0.20))
            return gx - dx * t, gy - dy * t
        if motion_kind == "turn":
            ang = float(p.get("angle_rad_per_frame", 0.0025)) * t
            c, s = math.cos(ang), math.sin(ang)
            rx, ry = gx - cx4, gy - cy4
            return cx4 + c * rx + s * ry, cy4 - s * rx + c * ry
        if motion_kind == "zoom":
            sc = 1.0 + float(p.get("scale_step_per_frame", 0.0025)) * t
            return cx4 + (gx - cx4) / sc, cy4 + (gy - cy4) / sc
        if motion_kind == "two_things_crossing":
            dx = float(p.get("bg_dx_4k", 0.4))
            dy = float(p.get("bg_dy_4k", 0.0))
            return gx - dx * t, gy - dy * t
        if motion_kind == "bending_cloth":
            ax = float(p.get("amp_x_4k", 2.4))
            ay = float(p.get("amp_y_4k", 1.6))
            ph = float(p.get("phase_step", 0.25)) * t
            wx = 2.0 * math.pi / max(32.0, float(W4) * 0.5)
            wy = 2.0 * math.pi / max(32.0, float(H4) * 0.5)
            ux = ax * torch.sin(wy * gy + ph) * torch.cos(wx * gx * 0.5)
            uy = ay * torch.cos(wx * gx + 0.7 * ph) * torch.sin(wy * gy * 0.5)
            return gx - ux, gy - uy
        raise ValueError(f"Unknown exact motion_kind: {motion_kind!r}")

    def _fwd_map_bg(t: float, sx: torch.Tensor, sy: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        if motion_kind == "slow_part_pixel_pan":
            dx = float(p.get("dx_4k", 0.35))
            dy = float(p.get("dy_4k", 0.20))
            return sx + dx * t, sy + dy * t
        if motion_kind == "turn":
            ang = float(p.get("angle_rad_per_frame", 0.0025)) * t
            c, s = math.cos(ang), math.sin(ang)
            rx, ry = sx - cx4, sy - cy4
            return cx4 + c * rx - s * ry, cy4 + s * rx + c * ry
        if motion_kind == "zoom":
            sc = 1.0 + float(p.get("scale_step_per_frame", 0.0025)) * t
            return cx4 + (sx - cx4) * sc, cy4 + (sy - cy4) * sc
        if motion_kind == "two_things_crossing":
            dx = float(p.get("bg_dx_4k", 0.4))
            dy = float(p.get("bg_dy_4k", 0.0))
            return sx + dx * t, sy + dy * t
        if motion_kind == "bending_cloth":
            gx, gy = sx.clone(), sy.clone()
            for _ in range(8):
                ix, iy = _inv_map_bg(t, gx, gy)
                gx = gx + (sx - ix)
                gy = gy + (sy - iy)
            return gx, gy
        raise ValueError(f"Unknown exact motion_kind: {motion_kind!r}")

    orig_frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
    thing_labels_half: List[torch.Tensor] = []
    cut_states: List[FrameCutState] = []
    edge_masks: List[torch.Tensor] = []
    occluded_masks: List[torch.Tensor] = []

    if motion_kind == "two_things_crossing":
        Y_o1_c, UV_o1_c, _ = build_sharp_canvas(H4, W4, seed=seed + 101)
        Y_o2_c, UV_o2_c, _ = build_sharp_canvas(H4, W4, seed=seed + 202)
        if bits != 10:
            Y_o1_c = Y_o1_c * bit_scale
            UV_o1_c = UV_o1_c * bit_scale
            Y_o2_c = Y_o2_c * bit_scale
            UV_o2_c = UV_o2_c * bit_scale
        Y_o1_t = torch.from_numpy(np.pad(Y_o1_c, ((pad, pad), (pad, pad)), mode="reflect").copy())
        UV_o1_t = torch.from_numpy(
            np.pad(UV_o1_c, ((0, 0), (pad // 2, pad // 2), (pad // 2, pad // 2)), mode="reflect").copy()
        )
        Y_o2_t = torch.from_numpy(np.pad(Y_o2_c, ((pad, pad), (pad, pad)), mode="reflect").copy())
        UV_o2_t = torch.from_numpy(
            np.pad(UV_o2_c, ((0, 0), (pad // 2, pad // 2), (pad // 2, pad // 2)), mode="reflect").copy()
        )
        o1_dx = float(p.get("obj1_dx_4k", 3.5))
        o1_dy = float(p.get("obj1_dy_4k", 0.5))
        o2_dx = float(p.get("obj2_dx_4k", -3.0))
        o2_dy = float(p.get("obj2_dy_4k", -0.5))
        o1_cx0, o1_cy0 = W4 * 0.34, H4 * 0.52
        o2_cx0, o2_cy0 = W4 * 0.66, H4 * 0.54
        rx1, ry1 = max(10.0, W4 * 0.12), max(10.0, H4 * 0.18)
        rx2, ry2 = max(10.0, W4 * 0.11), max(10.0, H4 * 0.16)
        t_mid = 0.5 * (n_frames - 1)
    else:
        Y_o1_t = UV_o1_t = Y_o2_t = UV_o2_t = None
        o1_dx = o1_dy = o2_dx = o2_dy = 0.0
        o1_cx0 = o1_cy0 = o2_cx0 = o2_cy0 = rx1 = ry1 = rx2 = ry2 = t_mid = 0.0

    for fi in range(n_frames):
        t = float(fi)
        sx, sy = _inv_map_bg(t, x4, y4)
        Y_bg, UV_bg = _sample_canvas_bicubic(Y_pad, UV_pad, sx + pad, sy + pad, peak=peak)

        lbl4 = torch.zeros((H4, W4), dtype=torch.long)
        Y_cur = Y_bg.clone()
        UV_cur = UV_bg.clone()
        edge4 = torch.zeros((H4, W4), dtype=torch.bool)
        occ4 = torch.zeros((H4, W4), dtype=torch.bool)

        if motion_kind == "two_things_crossing":
            assert Y_o1_t is not None and UV_o1_t is not None and Y_o2_t is not None and UV_o2_t is not None
            dt = t - t_mid
            c1x, c1y = o1_cx0 + o1_dx * dt, o1_cy0 + o1_dy * dt
            m1 = (((x4 - c1x) / rx1) ** 2 + ((y4 - c1y) / ry1) ** 2) <= 1.0
            y1, uv1 = _sample_canvas_bicubic(Y_o1_t, UV_o1_t, x4 - o1_dx * t + pad, y4 - o1_dy * t + pad, peak=peak)
            Y_cur = torch.where(m1, y1, Y_cur)
            m1h = m1[::2, ::2]
            UV_cur = torch.where(m1h[None], uv1, UV_cur)
            lbl4 = torch.where(m1, torch.ones_like(lbl4), lbl4)

            c2x, c2y = o2_cx0 + o2_dx * dt, o2_cy0 + o2_dy * dt
            m2 = ((x4 - c2x).abs() <= rx2) & ((y4 - c2y).abs() <= ry2)
            y2, uv2 = _sample_canvas_bicubic(Y_o2_t, UV_o2_t, x4 - o2_dx * t + pad, y4 - o2_dy * t + pad, peak=peak)
            Y_cur = torch.where(m2, y2, Y_cur)
            m2h = m2[::2, ::2]
            UV_cur = torch.where(m2h[None], uv2, UV_cur)
            lbl4 = torch.where(m2, torch.full_like(lbl4, 2), lbl4)

            fg_any = m1 | m2
            dil = ops.mx(fg_any, 2)
            ero = ~ops.mx(~fg_any, 2)
            edge4 = dil & (~ero)
            # L4: include object-1's background occlusion/disocclusion alongside object-2's and overlap.
            c1x_n, c1y_n = o1_cx0 + o1_dx * (dt + 1.0), o1_cy0 + o1_dy * (dt + 1.0)
            m1_n = (((x4 - c1x_n) / rx1) ** 2 + ((y4 - c1y_n) / ry1) ** 2) <= 1.0
            c2x_n, c2y_n = o2_cx0 + o2_dx * (dt + 1.0), o2_cy0 + o2_dy * (dt + 1.0)
            m2_n = ((x4 - c2x_n).abs() <= rx2) & ((y4 - c2y_n).abs() <= ry2)
            occ4 = (m1 & m2) | (m1 ^ m1_n) | (m2 ^ m2_n)
        else:
            ex0, ey0, erw, erh = regions_view["moving_edge"]
            sx_e, sy_e = sx[ey0 : ey0 + erh, ex0 : ex0 + erw], sy[ey0 : ey0 + erh, ex0 : ex0 + erw]
            ex_rel = sx_e - float(ex0)
            ey_rel = sy_e - float(ey0)
            edge4[ey0 : ey0 + erh, ex0 : ex0 + erw] = ((ex_rel - 0.7 * ey_rel) - 0.25 * float(erw)).abs() <= 2.0

        lbl_h = lbl4[::2, ::2]
        fg_h = lbl_h > 0
        zone_h = ops.mx(fg_h, 1) if bool(fg_h.any()) else fg_h.clone()
        z_bool = torch.zeros((H, W), dtype=torch.bool)
        z_flow = torch.zeros((2, H, W), dtype=torch.float32)
        cs = FrameCutState(
            frame_idx=fi,
            owner_map=None,
            fg=fg_h,
            fg4_pre_pull=lbl4 > 0,
            zone=zone_h,
            un=z_bool.clone(),
            bar=z_bool.clone(),
            barp=0.0,
            wa=z_flow,
            wb=z_flow.clone(),
            sc=1.0,
            unk=z_bool.clone(),
            mats=(),
            low="",
        )
        orig_frames.append((Y_cur, UV_cur))
        thing_labels_half.append(lbl_h)
        cut_states.append(cs)
        edge_masks.append(edge4)
        occluded_masks.append(occ4)

    exact_flows_half: Dict[int, Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = {FRAME_FETCH_THING_BG: {}}
    if motion_kind == "two_things_crossing":
        exact_flows_half[1] = {}
        exact_flows_half[2] = {}

    for k in range(n_frames - 1):
        sx_k, sy_k = _inv_map_bg(float(k), x4_h, y4_h)
        nx_k, ny_k = _fwd_map_bg(float(k + 1), sx_k, sy_k)
        fwd_bg = torch.stack([(nx_k - x4_h) * 0.5, (ny_k - y4_h) * 0.5], dim=0)

        sx_k1, sy_k1 = _inv_map_bg(float(k + 1), x4_h, y4_h)
        px_k, py_k = _fwd_map_bg(float(k), sx_k1, sy_k1)
        bwd_bg = torch.stack([(px_k - x4_h) * 0.5, (py_k - y4_h) * 0.5], dim=0)
        exact_flows_half[FRAME_FETCH_THING_BG][k] = (fwd_bg, bwd_bg)

        if motion_kind == "two_things_crossing":
            fwd_1 = torch.stack(
                [torch.full((H, W), o1_dx * 0.5), torch.full((H, W), o1_dy * 0.5)], dim=0
            )
            bwd_1 = -fwd_1
            fwd_2 = torch.stack(
                [torch.full((H, W), o2_dx * 0.5), torch.full((H, W), o2_dy * 0.5)], dim=0
            )
            bwd_2 = -fwd_2
            exact_flows_half[1][k] = (fwd_1, bwd_1)
            exact_flows_half[2][k] = (fwd_2, bwd_2)

    return ExactMotionSequence(
        scene_id=sid,
        motion_kind=motion_kind,
        seed=seed,
        height=H4,
        width=W4,
        n_frames=n_frames,
        orig_frames=orig_frames,
        exact_flows_half=exact_flows_half,
        thing_labels_half=thing_labels_half,
        cut_states=cut_states,
        regions=regions_view,
        edge_masks=edge_masks,
        occluded_masks=occluded_masks,
        source_bits=bits,
    )


# ==============================================================================
# Part 2d (Entry #19): Made 10/12-bit Smooth Banding Scenes & Poor 8-bit Encoder
# ==============================================================================
def generate_banding_gradient_sequence(
    category: str,
    *,
    height: int = 2160,
    width: int = 3840,
    n_frames: int = 10,
    seed: int = 3000,
    source_bits: int = 10,
    params: Optional[Dict[str, Any]] = None,
    scene_id: Optional[str] = None,
) -> ExactMotionSequence:
    """Generate a clean unquantized 10- or 12-bit smooth gradient sequence for Entry #19 banding tests.

    Categories: `sky`, `dark_wall`, `fog`, `slow_fade`, `lamp_glow`.
    Every category is evaluated analytically in continuous float32 coordinates shifted by exact sub-pixel
    drift `(dx_4k, dy_4k)` per frame, keeping the true per-pixel gradient strictly below one 8-bit
    quantization step (`step_8bit = peak / 255.0`) so unquantized originals stay smooth while poor
    8-bit coding produces true contour steps.
    """
    if category not in BANDING_CATEGORIES:
        raise ValueError(f"Unknown banding category {category!r}; expected one of {BANDING_CATEGORIES}")
    bits = int(source_bits)
    if bits not in (10, 12):
        raise ValueError(f"Banding source_bits must be 10 or 12, got {bits}")

    H4, W4 = _ensure_even_dims(height, width)
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    p = dict(params or {})
    sid = scene_id or f"banding_{category}_{bits}b_{seed}"
    peak = float((1 << bits) - 1)
    # Studio-safe normalized floor/ceiling derived from Rec.709/BT.2020 (16/255 .. 235/255)
    norm_lo = 16.0 / 255.0
    norm_hi = 235.0 / 255.0

    dx_4k = float(p.get("dx_4k", 0.35))
    dy_4k = float(p.get("dy_4k", 0.20))
    fade_rate = float(p.get("fade_rate", 0.025))

    rng = np.random.default_rng(int(seed))
    phase = float(rng.uniform(0.0, 2.0 * math.pi))
    lamp_cx = float(rng.uniform(0.32, 0.68))
    lamp_cy = float(rng.uniform(0.32, 0.68))

    y4, x4 = torch.meshgrid(
        torch.arange(H4, dtype=torch.float32),
        torch.arange(W4, dtype=torch.float32),
        indexing="ij",
    )
    # H14: Exact top_left 4:2:0 chroma siting matching stations/frame_fetch.py:530-540
    # (chroma sample (i, j) sits at even luma pixel (2*i, 2*j), NOT center-sited 2*i + 0.5).
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    x4_uv = 2.0 * xh
    y4_uv = 2.0 * yh

    inv_w = 1.0 / max(1.0, float(W4))
    inv_h = 1.0 / max(1.0, float(H4))
    t_mid = 0.5 * float(max(1, n_frames - 1))

    def _eval_grad(sx: torch.Tensor, sy: torch.Tensor, t_val: float) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        u = sx * inv_w
        v = sy * inv_h
        if category == "sky":
            yn = 0.58 - 0.14 * v + 0.04 * u + 0.012 * torch.sin(math.pi * u + phase)
            un = 0.555 + 0.025 * (1.0 - v)
            vn = 0.465 - 0.018 * (1.0 - v)
        elif category == "dark_wall":
            yn = 0.10 + 0.08 * u + 0.055 * v + 0.008 * torch.cos(math.pi * (u - v) + phase)
            un = 0.492 + 0.010 * u
            vn = 0.512 - 0.008 * v
        elif category == "fog":
            yn = 0.44 + 0.075 * v + 0.030 * torch.sin(math.pi * u + phase) * torch.cos(0.75 * math.pi * v)
            un = 0.504 + 0.008 * v
            vn = 0.496 - 0.006 * u
        elif category == "slow_fade":
            gain_t = max(0.5, min(1.5, 1.0 - fade_rate * (t_val - t_mid)))
            base_y = 0.30 + 0.10 * u + 0.07 * v + 0.010 * torch.sin(math.pi * (u + v) + phase)
            yn = base_y * gain_t
            un = 0.50 + 0.014 * (u - 0.5) * gain_t
            vn = 0.50 - 0.014 * (v - 0.5) * gain_t
        else:  # lamp_glow
            r2 = (u - lamp_cx) ** 2 + (v - lamp_cy) ** 2
            glow = torch.exp(-r2 / 0.36)
            yn = 0.095 + 0.22 * glow
            un = 0.50 - 0.045 * glow
            vn = 0.50 + 0.055 * glow

        return (
            yn.clamp(norm_lo, norm_hi) * peak,
            un.clamp(norm_lo, norm_hi) * peak,
            vn.clamp(norm_lo, norm_hi) * peak,
        )

    zw, zh = W4 // 3, H4 // 2
    regions_view: Dict[str, Tuple[int, int, int, int]] = {
        "skin": (0, 0, zw, zh),
        "hair": (zw, 0, zw, zh),
        "cloth": (2 * zw, 0, W4 - 2 * zw, zh),
        "lettering": (0, zh, zw, H4 - zh),
        "moving_edge": (zw, zh, zw, H4 - zh),
        "plain_wall": (2 * zw, zh, W4 - 2 * zw, H4 - zh),
    }

    orig_frames: List[Tuple[torch.Tensor, torch.Tensor]] = []
    thing_labels_half: List[torch.Tensor] = []
    cut_states: List[FrameCutState] = []
    edge_masks: List[torch.Tensor] = []
    occluded_masks: List[torch.Tensor] = []

    for fi in range(int(n_frames)):
        t = float(fi)
        Y_cur, _, _ = _eval_grad(x4 - dx_4k * t, y4 - dy_4k * t, t)
        _, U_cur, V_cur = _eval_grad(x4_uv - dx_4k * t, y4_uv - dy_4k * t, t)
        UV_cur = torch.stack([U_cur, V_cur], dim=0)

        lbl_h = torch.zeros((H, W), dtype=torch.long)
        z_bool = torch.zeros((H, W), dtype=torch.bool)
        z_bool4 = torch.zeros((H4, W4), dtype=torch.bool)
        z_flow = torch.zeros((2, H, W), dtype=torch.float32)
        cs = FrameCutState(
            frame_idx=fi,
            owner_map=None,
            fg=z_bool.clone(),
            fg4_pre_pull=z_bool4.clone(),
            zone=z_bool.clone(),
            un=z_bool.clone(),
            bar=z_bool.clone(),
            barp=0.0,
            wa=z_flow.clone(),
            wb=z_flow.clone(),
            sc=1.0,
            unk=z_bool.clone(),
            mats=(),
            low="",
        )
        orig_frames.append((Y_cur.to(torch.float32), UV_cur.to(torch.float32)))
        thing_labels_half.append(lbl_h)
        cut_states.append(cs)
        edge_masks.append(z_bool4.clone())
        occluded_masks.append(z_bool4.clone())

    fwd_bg = torch.stack(
        [
            torch.full((H, W), dx_4k * 0.5, dtype=torch.float32),
            torch.full((H, W), dy_4k * 0.5, dtype=torch.float32),
        ],
        dim=0,
    )
    bwd_bg = -fwd_bg
    exact_flows_half: Dict[int, Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = {
        FRAME_FETCH_THING_BG: {k: (fwd_bg.clone(), bwd_bg.clone()) for k in range(max(0, int(n_frames) - 1))}
    }

    return ExactMotionSequence(
        scene_id=sid,
        motion_kind=f"banding_{category}",
        seed=int(seed),
        height=H4,
        width=W4,
        n_frames=int(n_frames),
        orig_frames=orig_frames,
        exact_flows_half=exact_flows_half,
        thing_labels_half=thing_labels_half,
        cut_states=cut_states,
        regions=regions_view,
        edge_masks=edge_masks,
        occluded_masks=occluded_masks,
        source_bits=bits,
    )


def _probe_keyframe_indices_ffprobe(bitstream: str, ffmpeg_exe: str) -> List[int]:
    """Return 0-based keyframe indices from an encoded bitstream using local `ffprobe`."""
    probe_name = "ffprobe.exe" if (os.name == "nt" or ffmpeg_exe.lower().endswith(".exe")) else "ffprobe"
    ffprobe_exe = os.path.join(os.path.dirname(ffmpeg_exe), probe_name)
    if not os.path.isfile(ffprobe_exe):
        raise FileNotFoundError(f"Local ffprobe missing alongside ffmpeg: {ffprobe_exe}")
    probe = subprocess.run(
        [
            ffprobe_exe,
            "-v",
            "error",
            "-select_streams",
            "v:0",
            "-show_entries",
            "frame=key_frame,pict_type",
            "-of",
            "csv=p=0",
            bitstream,
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    if probe.returncode != 0:
        raise RuntimeError(f"ffprobe keyframe inspection failed: {probe.stderr}")
    keyframe_indices: List[int] = []
    lines = [ln.strip() for ln in probe.stdout.splitlines() if ln.strip()]
    for idx_line, ln in enumerate(lines):
        parts = [x.strip() for x in ln.split(",") if x.strip()]
        if parts and parts[0] == "1":
            keyframe_indices.append(idx_line)
    return keyframe_indices


def encode_decode_8bit_poor_ffmpeg(
    frames_yu: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    *,
    source_bits: int = 10,
    codec: str = "libx264",
    bitrate_4k_kbps: int = 2500,
    crf: Optional[int] = None,
    gop: int = 4,
    fps: int = 24,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
    return_keyframe_indices: bool = False,
) -> Any:
    """Quantize clean 10/12-bit float frames to 8-bit `yuv420p`, encode poorly with local `ffmpeg`,
    decode back to 8-bit `yuv420p`, and rescale back into `source_bits` float32 code space.

    When `return_keyframe_indices=True`, also parses encoded keyframe indices via `ffprobe`
    and returns `(decoded_frames, keyframe_indices)`.
    """
    if not os.path.isfile(ffmpeg_exe):
        raise FileNotFoundError(f"Local ffmpeg binary not found at {ffmpeg_exe}")
    if codec not in ("libx264", "libx265"):
        raise ValueError(f"Unsupported codec {codec!r}; expected 'libx264' or 'libx265'")

    bits = int(source_bits)
    peak = float((1 << bits) - 1)
    scale_to_8 = 255.0 / peak
    scale_from_8 = peak / 255.0

    H4, W4 = frames_yu[0][0].shape
    area_ratio = float(H4 * W4) / float(3840 * 2160)
    eff_kbps = max(8, int(round(float(bitrate_4k_kbps) * area_ratio)))
    eff_gop = max(2, int(gop))

    with tempfile.TemporaryDirectory(prefix="td_band_8b_") as td:
        in_yuv = os.path.join(td, "in_8b.yuv")
        bitstream = os.path.join(td, "enc_8b.mp4")
        out_yuv = os.path.join(td, "out_8b.yuv")

        with open(in_yuv, "wb") as fh:
            for Y, UV in frames_yu:
                y8 = np.clip(np.round(Y.detach().cpu().numpy() * scale_to_8), 0, 255).astype(np.uint8)
                u8 = np.clip(np.round(UV[0].detach().cpu().numpy() * scale_to_8), 0, 255).astype(np.uint8)
                v8 = np.clip(np.round(UV[1].detach().cpu().numpy() * scale_to_8), 0, 255).astype(np.uint8)
                fh.write(y8.tobytes())
                fh.write(u8.tobytes())
                fh.write(v8.tobytes())

        enc_cmd = [
            ffmpeg_exe,
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-f",
            "rawvideo",
            "-pix_fmt",
            "yuv420p",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            "-s:v",
            f"{W4}x{H4}",
            "-r",
            str(int(fps)),
            "-i",
            in_yuv,
            "-c:v",
            codec,
            "-threads",
            "1",
            "-pix_fmt",
            "yuv420p",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
        ]
        if crf is not None:
            enc_cmd.extend(["-crf", str(int(crf))])
        else:
            enc_cmd.extend(
                [
                    "-b:v",
                    f"{eff_kbps}k",
                    "-maxrate",
                    f"{max(10, int(round(eff_kbps * 1.25)))}k",
                    "-bufsize",
                    f"{max(16, int(round(eff_kbps * 2.0)))}k",
                ]
            )
        enc_cmd.extend(["-g", str(eff_gop), "-keyint_min", str(eff_gop)])
        if codec == "libx264":
            # Deterministic VBV rate control requires single-frame threading (threads=1);
            # threads > 1 introduces CPU-scheduling non-determinism under concurrent load.
            enc_cmd.extend(["-preset", "fast", "-x264-params", f"keyint={eff_gop}:min-keyint={eff_gop}:scenecut=0:threads=1:lookahead-threads=1:sliced-threads=0"])
        else:
            enc_cmd.extend(["-preset", "fast", "-x265-params", f"keyint={eff_gop}:min-keyint={eff_gop}:scenecut=0:pools=1:frame-threads=1:log-level=error"])
        enc_cmd.append(bitstream)

        proc_e = subprocess.run(enc_cmd, capture_output=True, text=True, timeout=180)
        if proc_e.returncode != 0:
            raise RuntimeError(f"ffmpeg 8-bit banding encode ({codec}) failed: {proc_e.stderr}")

        keyframe_indices: List[int] = (
            _probe_keyframe_indices_ffprobe(bitstream, ffmpeg_exe) if return_keyframe_indices else []
        )

        dec_cmd = [
            ffmpeg_exe,
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-i",
            bitstream,
            "-f",
            "rawvideo",
            "-pix_fmt",
            "yuv420p",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            out_yuv,
        ]
        proc_d = subprocess.run(dec_cmd, capture_output=True, text=True, timeout=180)
        if proc_d.returncode != 0:
            raise RuntimeError(f"ffmpeg 8-bit banding decode ({codec}) failed: {proc_d.stderr}")

        raw = np.fromfile(out_yuv, dtype=np.uint8)
        Hc, Wc = (H4 + 1) // 2, (W4 + 1) // 2
        y_n = H4 * W4
        uv_n = Hc * Wc
        frame_n = y_n + 2 * uv_n
        decoded: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for idx in range(len(frames_yu)):
            sl = raw[idx * frame_n : (idx + 1) * frame_n].astype(np.float32) * scale_from_8
            Y_d = torch.from_numpy(sl[:y_n].reshape(H4, W4).copy())
            U_d = torch.from_numpy(sl[y_n : y_n + uv_n].reshape(Hc, Wc).copy())
            V_d = torch.from_numpy(sl[y_n + uv_n :].reshape(Hc, Wc).copy())
            decoded.append((Y_d, torch.stack([U_d, V_d], dim=0)))
        if return_keyframe_indices:
            return decoded, keyframe_indices
        return decoded


def spoil_banding_sequence(
    seq: ExactMotionSequence,
    *,
    split: str = "build",
    codec: str = "libx264",
    bitrate_4k_kbps: int = 2500,
    crf: Optional[int] = None,
    gop: int = 4,
    grain_mode: str = "clean_only",
    grain_sigma_10bit: float = 0.0,
    save_split_dir: Optional[str] = None,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
    allow_synthetic_grain_for_unit_test: bool = False,
) -> SpoiledSequenceBundle:
    """Encode a clean 10/12-bit smooth gradient sequence down to poor 8-bit video via local `ffmpeg`,
    preserving the clean 10/12-bit originals in `seq.orig_frames` and optional grain plates."""
    if grain_mode not in ("clean_only", "grain_before_spoil", "grain_after_spoil"):
        raise ValueError(f"Unknown grain_mode: {grain_mode!r}")

    source_bits = int(getattr(seq, "source_bits", 10))
    peak = float((1 << source_bits) - 1)
    sigma_native = float(grain_sigma_10bit) * (peak / 1023.0)
    H4, W4 = seq.height, seq.width
    H, W = (H4 + 1) // 2, (W4 + 1) // 2

    grain_planes_y: List[torch.Tensor] = []
    grain_planes_uv: List[torch.Tensor] = []
    grain_prov_frames: List[Dict[str, Any]] = []
    for i in range(seq.n_frames):
        if grain_mode == "clean_only" or grain_sigma_10bit <= 0.0:
            grain_planes_y.append(torch.zeros((H4, W4), dtype=torch.float32))
            grain_planes_uv.append(torch.zeros((2, H, W), dtype=torch.float32))
            grain_prov_frames.append({"kind": "zero_grain"})
        elif allow_synthetic_grain_for_unit_test:
            gy = generate_synthetic_gaussian_grain_for_unit_test(H4, W4, sigma_native, seed=seq.seed * 100 + i + 1)
            gu = generate_synthetic_gaussian_grain_for_unit_test(H, W, sigma_native * 0.25, seed=seq.seed * 100 + i + 501)
            gv = generate_synthetic_gaussian_grain_for_unit_test(H, W, sigma_native * 0.25, seed=seq.seed * 100 + i + 901)
            grain_planes_y.append(gy)
            grain_planes_uv.append(torch.stack([gu, gv], dim=0))
            grain_prov_frames.append({"kind": "synthetic_gaussian_unit_test_only", "sigma_10bit": float(grain_sigma_10bit)})
        else:
            gy, guv, prov = load_real_film_grain_plate(
                H4, W4, grain_sigma_10bit, frame_idx=i, seed=seq.seed, split=split
            )
            scale_bits = peak / 1023.0
            grain_planes_y.append(gy * scale_bits)
            grain_planes_uv.append(guv * scale_bits)
            grain_prov_frames.append(prov)

    clean_banded, kf_clean = encode_decode_8bit_poor_ffmpeg(
        seq.orig_frames,
        source_bits=source_bits,
        codec=codec,
        bitrate_4k_kbps=bitrate_4k_kbps,
        crf=crf,
        gop=gop,
        ffmpeg_exe=ffmpeg_exe,
        return_keyframe_indices=True,
    )
    kf_indices: List[int] = [int(k) for k in kf_clean]
    kf_clean_mismatch: Optional[List[int]] = None

    split_frames: List[GrainSplitFrame] = []
    if grain_mode == "grain_before_spoil" and grain_sigma_10bit > 0.0:
        pre_grain_frames = [
            ((Y + gy).clamp(0.0, peak), (UV + guv).clamp(0.0, peak))
            for (Y, UV), gy, guv in zip(seq.orig_frames, grain_planes_y, grain_planes_uv)
        ]
        film_banded, kf_film = encode_decode_8bit_poor_ffmpeg(
            pre_grain_frames,
            source_bits=source_bits,
            codec=codec,
            bitrate_4k_kbps=bitrate_4k_kbps,
            crf=crf,
            gop=gop,
            ffmpeg_exe=ffmpeg_exe,
            return_keyframe_indices=True,
        )
        kf_indices = [int(k) for k in kf_film]
        if kf_indices != [int(k) for k in kf_clean]:
            kf_clean_mismatch = [int(k) for k in kf_clean]
        for i in range(seq.n_frames):
            fy, fuv = film_banded[i]
            cy, cuv = clean_banded[i]
            gy_eff = fy - cy
            guv_eff = fuv - cuv
            files_map: Dict[str, str] = {}
            if save_split_dir is not None:
                files_map = save_grain_split_files(
                    save_split_dir,
                    i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    separator_tag="known_paired_banding_grain_before_spoil",
                    split_law="known_paired",
                )
            split_frames.append(
                GrainSplitFrame(
                    frame_idx=i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    source_files=files_map,
                    separator_tag="known_paired_banding_grain_before_spoil",
                    split_law="known_paired",
                )
            )
    else:
        for i in range(seq.n_frames):
            cy, cuv = clean_banded[i]
            gy = grain_planes_y[i]
            guv = grain_planes_uv[i]
            fy = (cy + gy).clamp(0.0, peak)
            fuv = (cuv + guv).clamp(0.0, peak)
            gy_eff = fy - cy
            guv_eff = fuv - cuv
            tag_s = f"known_paired_banding_{grain_mode}"
            files_map = {}
            if save_split_dir is not None:
                files_map = save_grain_split_files(
                    save_split_dir,
                    i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    separator_tag=tag_s,
                    split_law="known_paired",
                )
            split_frames.append(
                GrainSplitFrame(
                    frame_idx=i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    source_files=files_map,
                    separator_tag=tag_s,
                    split_law="known_paired",
                )
            )

    tag_parts = [seq.scene_id, f"{source_bits}b_to_8b", codec, f"{bitrate_4k_kbps}k" if crf is None else f"crf{crf}", grain_mode]
    return SpoiledSequenceBundle(
        seq=seq,
        spoil_tag="_".join(tag_parts),
        grain_mode=grain_mode,
        soften_sigma_px=0.0,
        codec=codec,
        bitrate_tier="poor_8bit",
        split_frames=split_frames,
        split_files_dir=save_split_dir,
        grain_provenance={
            "kind": grain_prov_frames[0]["kind"] if grain_prov_frames else "zero_grain",
            "split": split,
            "frames": grain_prov_frames,
        },
        notes={
            "source_bits": source_bits,
            "target_coded_bits": 8,
            "step_8bit": peak / 255.0,
            "bitrate_4k_kbps": bitrate_4k_kbps,
            "crf": crf,
            "gop": int(gop),
            "keyframe_indices": kf_indices,
            **({"clean_keyframe_indices": kf_clean_mismatch} if kf_clean_mismatch is not None else {}),
        },
    )


# ==============================================================================
# Deterministic Spoiling Pipeline (Soften + 2-Codec FFmpeg + Real Film Grain)
# ==============================================================================
def _gaussian_blur_2d(plane: torch.Tensor, sigma: float) -> torch.Tensor:
    if sigma <= 0.0:
        return plane.clone()
    r = max(1, int(math.ceil(3.0 * sigma)))
    coords = torch.arange(-r, r + 1, dtype=plane.dtype, device=plane.device)
    k = torch.exp(-0.5 * (coords / sigma) ** 2)
    k = k / k.sum()
    x = plane[None, None]
    x = Fn.conv2d(Fn.pad(x, (r, r, 0, 0), mode="replicate"), k[None, None, None, :])
    x = Fn.conv2d(Fn.pad(x, (0, 0, r, r), mode="replicate"), k[None, None, :, None])
    return x[0, 0]


def encode_decode_yuv420p10_ffmpeg(
    frames_yu: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    *,
    codec: str = "libx264",
    bitrate_4k_kbps: int = 15000,
    gop: int = 8,
    fps: int = 24,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
    return_keyframe_indices: bool = False,
) -> Any:
    """Encode & decode a 10-bit 4:2:0 clip through local `ffmpeg` with explicit codec, bitrate, and keyframes.

    When `return_keyframe_indices=True`, also parses encoded keyframe indices via `ffprobe` (or bitstream
    packet info) and returns `(decoded_frames, keyframe_indices)`.
    """
    if not os.path.isfile(ffmpeg_exe):
        raise FileNotFoundError(f"Local ffmpeg binary not found at {ffmpeg_exe}")
    if codec not in ("libx264", "libx265"):
        raise ValueError(f"Unsupported codec {codec!r}; expected 'libx264' or 'libx265'")

    H4, W4 = frames_yu[0][0].shape
    area_ratio = float(H4 * W4) / float(3840 * 2160)
    eff_kbps = max(12, int(round(float(bitrate_4k_kbps) * area_ratio)))
    eff_gop = max(2, int(gop))

    with tempfile.TemporaryDirectory(prefix="td_spoil_ff_") as td:
        in_yuv = os.path.join(td, "in.yuv")
        bitstream = os.path.join(td, "enc.mp4")
        out_yuv = os.path.join(td, "out.yuv")

        with open(in_yuv, "wb") as fh:
            for Y, UV in frames_yu:
                y16 = np.clip(np.round(Y.detach().cpu().numpy()), 0, 1023).astype("<u2")
                u16 = np.clip(np.round(UV[0].detach().cpu().numpy()), 0, 1023).astype("<u2")
                v16 = np.clip(np.round(UV[1].detach().cpu().numpy()), 0, 1023).astype("<u2")
                fh.write(y16.tobytes())
                fh.write(u16.tobytes())
                fh.write(v16.tobytes())

        enc_cmd = [
            ffmpeg_exe,
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-f",
            "rawvideo",
            "-pix_fmt",
            "yuv420p10le",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            "-s:v",
            f"{W4}x{H4}",
            "-r",
            str(int(fps)),
            "-i",
            in_yuv,
            "-c:v",
            codec,
            "-threads",
            "1",
            "-pix_fmt",
            "yuv420p10le",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            "-b:v",
            f"{eff_kbps}k",
            "-maxrate",
            f"{int(eff_kbps * 1.25)}k",
            "-bufsize",
            f"{int(eff_kbps * 2)}k",
            "-g",
            str(eff_gop),
            "-keyint_min",
            str(eff_gop),
        ]
        if codec == "libx264":
            # Deterministic VBV rate control requires single-frame threading (threads=1);
            # threads > 1 introduces CPU-scheduling non-determinism under concurrent load.
            enc_cmd.extend(["-preset", "fast", "-x264-params", f"keyint={eff_gop}:min-keyint={eff_gop}:scenecut=0:threads=1:lookahead-threads=1:sliced-threads=0"])
        else:
            enc_cmd.extend(["-preset", "fast", "-x265-params", f"keyint={eff_gop}:min-keyint={eff_gop}:scenecut=0:pools=1:frame-threads=1:log-level=error"])
        enc_cmd.append(bitstream)

        proc_e = subprocess.run(enc_cmd, capture_output=True, text=True, timeout=180)
        if proc_e.returncode != 0:
            raise RuntimeError(f"ffmpeg encode ({codec}) failed: {proc_e.stderr}")

        keyframe_indices: List[int] = (
            _probe_keyframe_indices_ffprobe(bitstream, ffmpeg_exe) if return_keyframe_indices else []
        )

        dec_cmd = [
            ffmpeg_exe,
            "-y",
            "-hide_banner",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-i",
            bitstream,
            "-f",
            "rawvideo",
            "-pix_fmt",
            "yuv420p10le",
            "-color_range",
            "tv",
            "-colorspace",
            "bt709",
            "-color_primaries",
            "bt709",
            "-color_trc",
            "bt709",
            "-chroma_sample_location",
            "topleft",
            out_yuv,
        ]
        proc_d = subprocess.run(dec_cmd, capture_output=True, text=True, timeout=180)
        if proc_d.returncode != 0:
            raise RuntimeError(f"ffmpeg decode ({codec}) failed: {proc_d.stderr}")

        raw = np.fromfile(out_yuv, dtype="<u2")
        Hc, Wc = (H4 + 1) // 2, (W4 + 1) // 2
        y_n = H4 * W4
        uv_n = Hc * Wc
        frame_n = y_n + 2 * uv_n
        decoded: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for idx in range(len(frames_yu)):
            sl = raw[idx * frame_n : (idx + 1) * frame_n].astype(np.float32)
            Y_d = torch.from_numpy(sl[:y_n].reshape(H4, W4).copy())
            U_d = torch.from_numpy(sl[y_n : y_n + uv_n].reshape(Hc, Wc).copy())
            V_d = torch.from_numpy(sl[y_n + uv_n :].reshape(Hc, Wc).copy())
            decoded.append((Y_d, torch.stack([U_d, V_d], dim=0)))
        if return_keyframe_indices:
            return decoded, keyframe_indices
        return decoded


@dataclass
class SpoiledSequenceBundle:
    """Spoiled sequence paired with its sharp original and external pre-separated `(clean, grain)` files."""

    seq: ExactMotionSequence
    spoil_tag: str
    grain_mode: str                         # "clean_only" | "grain_before_spoil" | "grain_after_spoil"
    soften_sigma_px: float
    codec: Optional[str]
    bitrate_tier: Optional[str]
    split_frames: List[GrainSplitFrame]
    split_files_dir: Optional[str] = None
    grain_provenance: Dict[str, Any] = field(default_factory=dict)
    notes: Dict[str, Any] = field(default_factory=dict)

    @property
    def keyframe_indices(self) -> List[int]:
        raw = self.notes.get("keyframe_indices")
        return [int(k) for k in raw] if raw else []


def _resolve_bitrate_4k_kbps(bitrate_tier: Optional[str], bitrate_4k_kbps: Optional[int]) -> Optional[int]:
    """Read bitrate tiers strictly from `td_material.json` instead of hardcoding magic numbers (Should-Fix #9)."""
    if bitrate_4k_kbps is not None:
        return int(bitrate_4k_kbps)
    if bitrate_tier is None:
        return None
    manifest = load_td_material_manifest()
    tiers = manifest["spoiling_profiles"]["bitrates_4k_kbps"]
    if bitrate_tier not in tiers:
        raise ValueError(f"Unknown bitrate_tier {bitrate_tier!r}; expected one of {tuple(tiers.keys())}")
    return int(tiers[bitrate_tier])


def _spoil_frame_list(
    orig_frames: Sequence[Tuple[torch.Tensor, torch.Tensor]],
    *,
    scene_id: str,
    seed: int,
    split: str = "build",
    soften_sigma_px: float = 1.25,
    codec: Optional[str] = None,
    bitrate_tier: Optional[str] = None,
    bitrate_4k_kbps: Optional[int] = None,
    gop: int = 4,
    grain_mode: str = "grain_after_spoil",
    grain_sigma_10bit: float = 8.0,
    save_split_dir: Optional[str] = None,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
    allow_synthetic_grain_for_unit_test: bool = False,
    source_bits: int = 10,
) -> Tuple[List[GrainSplitFrame], Dict[str, Any], Dict[str, Any]]:
    """Shared offline spoiling core for Part 2a & Part 2b material prep.

    NOTE (Should-Fix #8): When `grain_mode == "grain_before_spoil"` AND `codec is not None`,
    `gy_surv = film_spoiled - clean_spoiled` captures BOTH surviving grain AND codec rate-control
    residual coupling between the grain-carrying encode and clean-only encode (documented explicitly
    in `notes["codec_rate_control_coupling"]`).
    """
    if grain_mode not in ("clean_only", "grain_before_spoil", "grain_after_spoil"):
        raise ValueError(f"Unknown grain_mode: {grain_mode!r}")

    eff_bits = int(source_bits)
    peak = float((1 << eff_bits) - 1)
    scale_bits = peak / 1023.0
    eff_bitrate = _resolve_bitrate_4k_kbps(bitrate_tier, bitrate_4k_kbps)
    H4, W4 = orig_frames[0][0].shape
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    n_frames = len(orig_frames)

    grain_planes_y: List[torch.Tensor] = []
    grain_planes_uv: List[torch.Tensor] = []
    grain_prov_frames: List[Dict[str, Any]] = []

    for i in range(n_frames):
        if grain_mode == "clean_only" or grain_sigma_10bit <= 0.0:
            grain_planes_y.append(torch.zeros((H4, W4), dtype=torch.float32))
            grain_planes_uv.append(torch.zeros((2, H, W), dtype=torch.float32))
            grain_prov_frames.append({"kind": "zero_grain"})
        elif allow_synthetic_grain_for_unit_test:
            sigma_native = float(grain_sigma_10bit) * scale_bits
            gy = generate_synthetic_gaussian_grain_for_unit_test(H4, W4, sigma_native, seed=seed * 100 + i + 1)
            gu = generate_synthetic_gaussian_grain_for_unit_test(H, W, sigma_native * 0.25, seed=seed * 100 + i + 501)
            gv = generate_synthetic_gaussian_grain_for_unit_test(H, W, sigma_native * 0.25, seed=seed * 100 + i + 901)
            grain_planes_y.append(gy)
            grain_planes_uv.append(torch.stack([gu, gv], dim=0))
            grain_prov_frames.append({"kind": "synthetic_gaussian_unit_test_only", "sigma_10bit": float(grain_sigma_10bit)})
        else:
            gy, guv, prov = load_real_film_grain_plate(
                H4, W4, grain_sigma_10bit, frame_idx=i, seed=seed, split=split
            )
            grain_planes_y.append(gy * scale_bits)
            grain_planes_uv.append(guv * scale_bits)
            grain_prov_frames.append(prov)

    def _soften_list(frames: Sequence[Tuple[torch.Tensor, torch.Tensor]]) -> List[Tuple[torch.Tensor, torch.Tensor]]:
        out: List[Tuple[torch.Tensor, torch.Tensor]] = []
        for Y, UV in frames:
            ys = _gaussian_blur_2d(Y, soften_sigma_px)
            u0 = _gaussian_blur_2d(UV[0], soften_sigma_px * 0.5)
            v0 = _gaussian_blur_2d(UV[1], soften_sigma_px * 0.5)
            out.append((ys, torch.stack([u0, v0], dim=0)))
        return out

    clean_spoiled = _soften_list(orig_frames)
    kf_indices: Optional[List[int]] = None
    kf_clean_mismatch: Optional[List[int]] = None
    if codec is not None:
        assert eff_bitrate is not None
        clean_spoiled, kf_clean = encode_decode_yuv420p10_ffmpeg(
            clean_spoiled,
            codec=codec,
            bitrate_4k_kbps=eff_bitrate,
            gop=gop,
            ffmpeg_exe=ffmpeg_exe,
            return_keyframe_indices=True,
        )
        kf_indices = [int(k) for k in kf_clean]

    split_frames: List[GrainSplitFrame] = []
    if grain_mode == "grain_before_spoil":
        pre_grain_frames = [
            ((Y + gy).clamp(0.0, peak), (UV + guv).clamp(0.0, peak))
            for (Y, UV), gy, guv in zip(orig_frames, grain_planes_y, grain_planes_uv)
        ]
        film_spoiled = _soften_list(pre_grain_frames)
        if codec is not None:
            assert eff_bitrate is not None
            film_spoiled, kf_film = encode_decode_yuv420p10_ffmpeg(
                film_spoiled,
                codec=codec,
                bitrate_4k_kbps=eff_bitrate,
                gop=gop,
                ffmpeg_exe=ffmpeg_exe,
                return_keyframe_indices=True,
            )
            kf_film_i = [int(k) for k in kf_film]
            if kf_indices is not None and kf_film_i != kf_indices:
                kf_clean_mismatch = kf_indices
            kf_indices = kf_film_i
        for i in range(n_frames):
            fy, fuv = film_spoiled[i]
            cy, cuv = clean_spoiled[i]
            gy_surv = fy - cy
            guv_surv = fuv - cuv
            files_map: Dict[str, str] = {}
            if save_split_dir is not None:
                files_map = save_grain_split_files(
                    save_split_dir,
                    i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_surv,
                    clean_uv=cuv,
                    grain_uv=guv_surv,
                    separator_tag="known_paired_grain_before_spoil",
                    split_law="known_paired",
                )
            split_frames.append(
                GrainSplitFrame(
                    frame_idx=i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_surv,
                    clean_uv=cuv,
                    grain_uv=guv_surv,
                    source_files=files_map,
                    separator_tag="known_paired_grain_before_spoil",
                    split_law="known_paired",
                )
            )
    else:
        for i in range(n_frames):
            cy, cuv = clean_spoiled[i]
            gy = grain_planes_y[i]
            guv = grain_planes_uv[i]
            # M8: preserve exact symmetric grain_y = fy - cy without biasing clean_y.
            fy = (cy + gy).clamp(0.0, peak)
            fuv = (cuv + guv).clamp(0.0, peak)
            gy_eff = fy - cy
            guv_eff = fuv - cuv
            files_map = {}
            if save_split_dir is not None:
                files_map = save_grain_split_files(
                    save_split_dir,
                    i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    separator_tag=f"known_paired_{grain_mode}",
                    split_law="known_paired",
                )
            split_frames.append(
                GrainSplitFrame(
                    frame_idx=i,
                    film_y=fy,
                    film_uv=fuv,
                    clean_y=cy,
                    grain_y=gy_eff,
                    clean_uv=cuv,
                    grain_uv=guv_eff,
                    source_files=files_map,
                    separator_tag=f"known_paired_{grain_mode}",
                    split_law="known_paired",
                )
            )

    grain_prov = {
        "kind": grain_prov_frames[0]["kind"] if grain_prov_frames else "zero_grain",
        "split": split,
        "frames": grain_prov_frames,
    }
    notes: Dict[str, Any] = {
        "source_bits": eff_bits,
        "bitrate_4k_kbps": eff_bitrate,
        "codec_rate_control_coupling": (
            "grain_before_spoil with codec includes encoder rate-control residual difference "
            "between the grain-carrying encode and clean-only encode in (film_spoiled - clean_spoiled)."
            if (grain_mode == "grain_before_spoil" and codec is not None)
            else "none"
        ),
    }
    if codec is not None and kf_indices is not None:
        notes["gop"] = int(gop)
        notes["keyframe_indices"] = kf_indices
        if kf_clean_mismatch is not None:
            notes["clean_keyframe_indices"] = kf_clean_mismatch
    return split_frames, grain_prov, notes


def spoil_exact_sequence(
    seq: ExactMotionSequence,
    *,
    split: str = "build",
    soften_sigma_px: float = 1.25,
    codec: Optional[str] = None,
    bitrate_tier: Optional[str] = None,
    bitrate_4k_kbps: Optional[int] = None,
    gop: int = 4,
    grain_mode: str = "grain_after_spoil",
    grain_sigma_10bit: float = 8.0,
    save_split_dir: Optional[str] = None,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
    allow_synthetic_grain_for_unit_test: bool = False,
) -> SpoiledSequenceBundle:
    """Spoil a sharp Part 2a sequence with softening, optional 2-codec ffmpeg compression, and real 35mm
    film grain plates from disk (or explicit unit-test synthetic grain) BEFORE or AFTER spoiling."""
    split_frames, grain_prov, notes = _spoil_frame_list(
        seq.orig_frames,
        scene_id=seq.scene_id,
        seed=seq.seed,
        split=split,
        soften_sigma_px=soften_sigma_px,
        codec=codec,
        bitrate_tier=bitrate_tier,
        bitrate_4k_kbps=bitrate_4k_kbps,
        gop=gop,
        grain_mode=grain_mode,
        grain_sigma_10bit=grain_sigma_10bit,
        save_split_dir=save_split_dir,
        ffmpeg_exe=ffmpeg_exe,
        allow_synthetic_grain_for_unit_test=allow_synthetic_grain_for_unit_test,
        source_bits=int(getattr(seq, "source_bits", 10)),
    )
    tag_parts = [seq.scene_id, f"blur{soften_sigma_px:g}", grain_mode]
    if codec is not None:
        tag_parts.append(f"{codec}_{bitrate_tier or bitrate_4k_kbps}")
    return SpoiledSequenceBundle(
        seq=seq,
        spoil_tag="_".join(tag_parts),
        grain_mode=grain_mode,
        soften_sigma_px=soften_sigma_px,
        codec=codec,
        bitrate_tier=bitrate_tier,
        split_frames=split_frames,
        split_files_dir=save_split_dir,
        grain_provenance=grain_prov,
        notes=notes,
    )


# ==============================================================================
# Shared Physical Motion Uncertainty Helper (Should-Fix #10: Zero FB Double-Count!)
# ==============================================================================
def _photometric_match_uncertainty_cells(
    clean_a: torch.Tensor,
    clean_b: torch.Tensor,
    flow_half: torch.Tensor,
    device: torch.device,
) -> torch.Tensor:
    """Derive per-16x16-cell Cramér-Rao / Lucas-Kanade positional matching uncertainty in 4K px:
    `sigma_pos ≈ |I_b(x + v) - I_a(x)| / max(|grad I_a(x)|, 1.0)` (orthogonal to FB error!)."""
    H4, W4 = clean_a.shape[-2:]
    H, W = H4 // 2, W4 // 2
    ch, cw = (H4 + 15) // 16, (W4 + 15) // 16
    ia = clean_a.to(device=device, dtype=torch.float32)
    ib = clean_b.to(device=device, dtype=torch.float32)
    # Downsample to half-res to match flow_half grid cleanly
    ha = Fn.avg_pool2d(ia[None, None], 2, stride=2)[0, 0]
    hb = Fn.avg_pool2d(ib[None, None], 2, stride=2)[0, 0]
    f2 = flow_half[:2].to(device=device, dtype=torch.float32)
    if f2.shape[-2:] != (H, W):
        f2 = Fn.interpolate(f2[None], size=(H, W), mode="bilinear", align_corners=False)[0]
    grid = ops.get_grid(H, W, device)
    warped_b = ops.bil(hb[None], grid.X + f2[0], grid.Y + f2[1])[0]
    resid = (warped_b - ha).abs()
    gx = torch.zeros_like(ha)
    gy = torch.zeros_like(ha)
    gx[:, 1:-1] = 0.5 * (ha[:, 2:] - ha[:, :-2])
    gy[1:-1, :] = 0.5 * (ha[2:, :] - ha[:-2, :])
    gmag = torch.hypot(gx, gy).clamp(min=1.0)
    # Convert half-res positional uncertainty to 4K source pixels (* 2.0)
    pos_unc_4k = (2.0 * resid / gmag).clamp(0.0, 4.0)
    pad_h = ch * 8 - H
    pad_w = cw * 8 - W
    if pad_h > 0 or pad_w > 0:
        pos_unc_4k = Fn.pad(pos_unc_4k[None, None], (0, pad_w, 0, pad_h), mode="replicate")[0, 0]
    return Fn.avg_pool2d(pos_unc_4k[None, None], 8, stride=8)[0, 0]


def _resolve_injected_shared_value(
    entry: Any,
    frame_idx: int,
    device: torch.device,
    *,
    product_key: str = "",
) -> Any:
    """Resolve an injected shared-input payload supporting per-frame dict, single constant tensor/dict, or callable.

    For `object_speed_rel_cam`, a single-frame payload is itself `{thing_id: speed}` (int keys -> numeric/tuple
    values), while a per-frame map is `{frame_idx: {thing_id: speed}}` (values are dicts or tensors).
    """
    if entry is None:
        return None
    idx = int(frame_idx)
    if callable(entry):
        val = entry(idx)
    elif isinstance(entry, dict):
        if (
            product_key == "object_speed_rel_cam"
            and entry
            and all(isinstance(k, int) for k in entry.keys())
            and not any(isinstance(v, dict) or torch.is_tensor(v) for v in entry.values())
        ):
            val = entry
        elif idx in entry:
            val = entry[idx]
        elif str(idx) in entry:
            val = entry[str(idx)]
        elif entry and all(isinstance(k, int) for k in entry.keys()):
            return None
        else:
            val = entry
    else:
        val = entry
    if torch.is_tensor(val):
        return val.to(device)
    return val


def _resolve_injected_brightness(
    table: Optional[Dict[Any, Any]],
    frame_idx: int,
    donor_idx: Optional[int],
) -> Optional[Dict[str, Any]]:
    if not table:
        return None
    idx = int(frame_idx)
    if donor_idx is not None:
        d_i = int(donor_idx)
        if (idx, d_i) in table:
            return table[(idx, d_i)]
    val = table.get(idx)
    if val is None and str(idx) in table:
        val = table[str(idx)]
    if isinstance(val, dict) and donor_idx is not None:
        d_i = int(donor_idx)
        if d_i in val and isinstance(val[d_i], dict):
            return val[d_i]
    return val


# ==============================================================================
# MaterialTdSource (Part 2a / 2d): ZERO Silent Motion-Source Substitution (MUST-FIX #3)
# ==============================================================================
class MaterialTdSource:
    """Implements `TdFrameSource` over a Part 2a / Part 2d `SpoiledSequenceBundle`.

    MUST-FIX #3:
      - NEVER silently substitutes OpenCV DIS for `"ours"` or quantized-`exact` for `"raw_nvidia"`.
      - Raises `MissingSharedProductError` loudly if `"ours"` or `"raw_nvidia"` is requested without
        injected flows, unless `allow_standin_motion=True` is explicitly set (in which case
        `motion_source_actual(...)` honestly reports `"standin_opencv_dis"` /
        `"standin_quantized_exact_nvof"`!).
    """

    def __init__(
        self,
        bundle: SpoiledSequenceBundle,
        *,
        cuts: Tuple[int, ...] = (),
        queue_back: Optional[int] = None,
        queue_ahead: Optional[int] = None,
        ours_flows: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        raw_nvidia_flows: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        ours_uncertainties: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        raw_nvidia_uncertainties: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        allow_standin_motion: bool = False,
        load_from_disk_dir: Optional[str] = None,
        drop_grain_split: bool = False,
        shared_inputs: Optional[Dict[str, Any]] = None,
        frame_qualities: Optional[Dict[int, Dict[str, Any]]] = None,
        brightness_changes: Optional[Dict[int, Dict[str, Any]]] = None,
        missing_shared_inputs: Optional[Sequence[str]] = None,
        device: torch.device = torch.device("cpu"),
    ):
        self.bundle = bundle
        self.lo = 0
        self.hi = bundle.seq.n_frames - 1
        self.source_id = bundle.spoil_tag
        self.source_bits = int(getattr(bundle.seq, "source_bits", 10))
        self.cuts = tuple(int(c) for c in cuts)
        self._queue_back = queue_back
        self._queue_ahead = queue_ahead
        self._ours_flows = dict(ours_flows or {})
        self._nv_flows = dict(raw_nvidia_flows or {})
        self._ours_unc = dict(ours_uncertainties or {})
        self._nv_unc = dict(raw_nvidia_uncertainties or {})
        self._has_real_ours = bool(ours_flows)
        self._has_real_nv = bool(raw_nvidia_flows)
        self._standin_ours_pairs: set = set()
        self._standin_nv_pairs: set = set()
        self._allow_standin_motion = bool(allow_standin_motion)
        self._load_dir = load_from_disk_dir
        self._drop_grain_split = bool(drop_grain_split)
        self._shared_inputs: Dict[str, Any] = dict(shared_inputs or {})
        self._frame_qualities: Dict[int, Dict[str, Any]] = dict(frame_qualities or {})
        self._brightness_changes: Dict[Any, Any] = dict(brightness_changes or {})
        self.missing_shared_inputs: set = set(str(x) for x in (missing_shared_inputs or ()))
        self.device = torch.device(device)
        self._split_cache: Dict[int, GrainSplitFrame] = {}

    def shared_input(self, product_key: str, frame_idx: int) -> Any:
        pk = str(product_key)
        if pk in self.missing_shared_inputs:
            return None
        if pk not in self._shared_inputs:
            return None
        return _resolve_injected_shared_value(
            self._shared_inputs[pk], int(frame_idx), self.device, product_key=pk
        )

    def frame_quality(self, frame_idx: int) -> Optional[Dict[str, Any]]:
        if "coding_evidence" in self.missing_shared_inputs:
            return None
        return self._frame_qualities.get(int(frame_idx))

    def brightness_change(self, frame_idx: int, donor_idx: Optional[int] = None) -> Optional[Dict[str, Any]]:
        if "brightness_change" in self.missing_shared_inputs:
            return None
        return _resolve_injected_brightness(self._brightness_changes, int(frame_idx), donor_idx)

    def motion_source_actual(self, motion_source: str) -> str:
        if motion_source == "exact":
            return "exact"
        if motion_source == "ours":
            if self._standin_ours_pairs:
                return "mixed_ours_and_standin_opencv_dis" if self._has_real_ours else "standin_opencv_dis"
            if self._has_real_ours:
                return "ours"
            return "standin_opencv_dis" if self._allow_standin_motion else "missing_ours"
        if motion_source == "raw_nvidia":
            if self._standin_nv_pairs:
                return (
                    "mixed_raw_nvidia_and_standin_quantized_exact_nvof"
                    if self._has_real_nv
                    else "standin_quantized_exact_nvof"
                )
            if self._has_real_nv:
                return "raw_nvidia"
            return "standin_quantized_exact_nvof" if self._allow_standin_motion else "missing_raw_nvidia"
        return str(motion_source)

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        sf = self.bundle.split_frames[int(i)]
        Y = sf.film_y.to(self.device)
        UV = sf.film_uv.to(self.device)
        return Y, UV, ops.half_frame(Y, UV)

    def queue_range(self, cur_idx: int) -> Tuple[int, int]:
        q_lo = self.lo if self._queue_back is None else max(self.lo, int(cur_idx) - int(self._queue_back))
        q_hi = self.hi if self._queue_ahead is None else min(self.hi, int(cur_idx) + int(self._queue_ahead))
        return q_lo, q_hi

    def grain_split(self, i: int) -> Optional[GrainSplitFrame]:
        if self._drop_grain_split:
            return None
        idx = int(i)
        if self._load_dir is not None:
            if idx not in self._split_cache:
                self._split_cache[idx] = load_grain_split_files(self._load_dir, idx, device=self.device)
            return self._split_cache[idx]
        sf = self.bundle.split_frames[idx]
        return GrainSplitFrame(
            frame_idx=sf.frame_idx,
            film_y=sf.film_y.to(self.device),
            film_uv=sf.film_uv.to(self.device),
            clean_y=None if sf.clean_y is None else sf.clean_y.to(self.device),
            grain_y=None if sf.grain_y is None else sf.grain_y.to(self.device),
            clean_uv=None if sf.clean_uv is None else sf.clean_uv.to(self.device),
            grain_uv=None if sf.grain_uv is None else sf.grain_uv.to(self.device),
            grain_var_luma=None if sf.grain_var_luma is None else sf.grain_var_luma.to(self.device),
            grain_var_band=None if sf.grain_var_band is None else sf.grain_var_band.to(self.device),
            source_files=dict(sf.source_files),
            separator_tag=sf.separator_tag,
            split_law=getattr(sf, "split_law", ""),
            separator_commit=getattr(sf, "separator_commit", ""),
            separator_mode=getattr(sf, "separator_mode", ""),
            neighbours_used=int(getattr(sf, "neighbours_used", 0)),
            mean_keff=float(getattr(sf, "mean_keff", 0.0)),
            back_frames=int(getattr(sf, "back_frames", 0)),
            ahead_frames=int(getattr(sf, "ahead_frames", 0)),
            law_version=int(getattr(sf, "law_version", 0)),
        )

    def motion_pair(
        self,
        k: int,
        motion_source: str,
        thing: int = FRAME_FETCH_THING_BG,
    ) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        if motion_source == "exact":
            by_t = self.bundle.seq.exact_flows_half.get(int(thing))
            if by_t is None or k not in by_t:
                return None
            f, b = by_t[k]
            return f.to(self.device), b.to(self.device)
        if motion_source == "ours":
            if k in self._ours_flows:
                f, b = self._ours_flows[k]
                return f.to(self.device), b.to(self.device)
            if not self._allow_standin_motion:
                raise MissingSharedProductError(
                    f"Missing 'ours' motion field for pair k={k} on {self.source_id}. "
                    "Silent OpenCV DIS substitution is forbidden (MUST-FIX #3); supply real `ours_flows` "
                    "for every required pair or pass `allow_standin_motion=True` explicitly for labeled stand-in runs."
                )
            f0 = self.bundle.split_frames[k].clean_y.detach().cpu().numpy()
            f1 = self.bundle.split_frames[k + 1].clean_y.detach().cpu().numpy()
            cv2.setNumThreads(1)
            dis = cv2.DISOpticalFlow_create(cv2.DISOPTICAL_FLOW_PRESET_MEDIUM)
            H4, W4 = f0.shape
            h0 = cv2.resize(np.clip(f0 / 4.0, 0, 255).astype(np.uint8), (W4 // 2, H4 // 2), interpolation=cv2.INTER_AREA)
            h1 = cv2.resize(np.clip(f1 / 4.0, 0, 255).astype(np.uint8), (W4 // 2, H4 // 2), interpolation=cv2.INTER_AREA)
            fl_f = dis.calc(h0, h1, None).transpose(2, 0, 1).astype(np.float32)
            fl_b = dis.calc(h1, h0, None).transpose(2, 0, 1).astype(np.float32)
            pair = (torch.from_numpy(fl_f), torch.from_numpy(fl_b))
            self._ours_flows[k] = pair
            self._standin_ours_pairs.add(int(k))
            return pair[0].to(self.device), pair[1].to(self.device)
        if motion_source == "raw_nvidia":
            if k in self._nv_flows:
                f, b = self._nv_flows[k]
                return f.to(self.device), b.to(self.device)
            if not self._allow_standin_motion:
                raise MissingSharedProductError(
                    f"Missing real `.nvf` / 'raw_nvidia' motion field for pair k={k} on {self.source_id}. "
                    "Silent quantized-exact substitution is forbidden (MUST-FIX #3); supply real `.nvf` / "
                    "`raw_nvidia_flows` for every required pair or pass `allow_standin_motion=True` explicitly."
                )
            ex = self.motion_pair(k, "exact", thing=FRAME_FETCH_THING_BG)
            if ex is None:
                return None
            f_ex, b_ex = ex

            def _quantize_nv(v: torch.Tensor) -> torch.Tensor:
                hc, wc = max(1, v.shape[-2] // 4), max(1, v.shape[-1] // 4)
                c = Fn.adaptive_avg_pool2d(v[None], (hc, wc))[0]
                c = torch.round(c * 4.0) / 4.0
                return Fn.interpolate(c[None], size=v.shape[-2:], mode="nearest")[0]

            pair = (_quantize_nv(f_ex), _quantize_nv(b_ex))
            self._nv_flows[k] = (pair[0].cpu(), pair[1].cpu())
            self._standin_nv_pairs.add(int(k))
            return pair
        raise ValueError(f"Unknown motion_source: {motion_source!r}")

    def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        """Return per-16x16-cell positional uncertainty in 4K px (Should-Fix #10: NEVER double-counts FB error)."""
        H4, W4 = self.bundle.seq.height, self.bundle.seq.width
        ch, cw = (H4 + 15) // 16, (W4 + 15) // 16
        if motion_source == "exact":
            z = torch.zeros((ch, cw), dtype=torch.float32, device=self.device)
            return z, z
        if motion_source == "ours" and k in self._ours_unc:
            u0, u1 = self._ours_unc[k]
            return u0.to(self.device), u1.to(self.device)
        if motion_source == "raw_nvidia" and k in self._nv_unc:
            u0, u1 = self._nv_unc[k]
            return u0.to(self.device), u1.to(self.device)
        mp = self.motion_pair(k, motion_source, thing=FRAME_FETCH_THING_BG)
        if mp is None:
            return None
        fwd, bwd = mp
        ca = self.bundle.split_frames[k].clean_y
        cb = self.bundle.split_frames[k + 1].clean_y
        # Orthogonal photometric Cramér-Rao positional uncertainty (does NOT reuse FB error!)
        return (
            _photometric_match_uncertainty_cells(ca, cb, fwd, self.device),
            _photometric_match_uncertainty_cells(cb, ca, bwd, self.device),
        )

    def cut_state(self, i: int) -> Optional[FrameCutState]:
        cs = self.bundle.seq.cut_states[int(i)]
        return FrameCutState(
            frame_idx=cs.frame_idx,
            owner_map=cs.owner_map,
            fg=cs.fg.to(self.device),
            fg4_pre_pull=cs.fg4_pre_pull.to(self.device),
            zone=cs.zone.to(self.device),
            un=cs.un.to(self.device),
            bar=cs.bar.to(self.device),
            barp=cs.barp,
            wa=cs.wa.to(self.device),
            wb=cs.wb.to(self.device),
            sc=cs.sc,
            unk=cs.unk.to(self.device),
            mats=cs.mats,
            low=cs.low,
        )

    def thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return self.bundle.seq.thing_labels_half[int(i)].to(self.device)

    def expected_coding_error(self, i: int) -> Optional[torch.Tensor]:
        if "coding_evidence" in self.missing_shared_inputs:
            return None
        val = self.shared_input("coding_evidence", int(i))
        if torch.is_tensor(val) and val.ndim == 3 and val.shape[-1] == 3:
            return val
        return None


class ShiftedExactMotionSource:
    """Wrapper over an exact-motion `MaterialTdSource` injecting a controlled `shift_px` (4K px)
    motion error along `direction_xy` (default diagonal `(1/sqrt(2), 1/sqrt(2))`) on the immediate
    hops leaving `cur_idx`.

    When `symmetric_fb=True` (default, Entry #19 / B7), applies equal-and-opposite shifts to the
    reverse direction (`fwd += d, bwd -= d` at pair `cur_idx`; `bwd += d, fwd -= d` at pair
    `cur_idx - 1`) so forward-backward consistency stays ~0 px and physical misalignment tolerance
    is measured cleanly without triggering `fbZeroPx` veto shutdown!
    """

    def __init__(
        self,
        base: MaterialTdSource,
        cur_idx: int,
        shift_px: float,
        *,
        direction_xy: Optional[Tuple[float, float]] = None,
        symmetric_fb: bool = True,
    ):
        self._base = base
        self.cur_idx = int(cur_idx)
        self.shift_px = float(shift_px)
        if direction_xy is None:
            inv_s2 = 1.0 / math.sqrt(2.0)
            ux, uy = inv_s2, inv_s2
        else:
            dx_in, dy_in = float(direction_xy[0]), float(direction_xy[1])
            norm = math.hypot(dx_in, dy_in)
            if not math.isfinite(norm) or norm <= 0.0:
                raise ValueError(f"direction_xy must be a finite non-zero 2-vector, got {direction_xy!r}")
            ux, uy = dx_in / norm, dy_in / norm
        self.direction_xy: Tuple[float, float] = (ux, uy)
        self.symmetric_fb: bool = bool(symmetric_fb)
        self.lo = base.lo
        self.hi = base.hi
        sym_tag = "sym" if self.symmetric_fb else "asym"
        self.source_id = (
            f"{base.source_id}_shift_{self.shift_px:g}px_{sym_tag}_{ux:.3f}_{uy:.3f}"
        )
        self.source_bits = int(getattr(base, "source_bits", 10))
        self.cuts = tuple(getattr(base, "cuts", ()))
        self.device = base.device
        self.missing_shared_inputs = set(getattr(base, "missing_shared_inputs", ()))

    def motion_source_actual(self, motion_source: str) -> str:
        if motion_source == "exact":
            sym_tag = "sym" if self.symmetric_fb else "asym"
            return f"exact_shifted_{self.shift_px:g}px_{sym_tag}"
        return self._base.motion_source_actual(motion_source)

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        return self._base.frame(i)

    def queue_range(self, cur_idx: int) -> Tuple[int, int]:
        return self._base.queue_range(cur_idx)

    def grain_split(self, i: int) -> Optional[GrainSplitFrame]:
        return self._base.grain_split(i)

    def motion_pair(
        self,
        k: int,
        motion_source: str,
        thing: int = FRAME_FETCH_THING_BG,
    ) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        mp = self._base.motion_pair(k, motion_source, thing=thing)
        if mp is None or motion_source != "exact" or self.shift_px == 0.0:
            return mp
        fwd, bwd = mp
        dx_h = float(self.shift_px) * 0.5 * self.direction_xy[0]
        dy_h = float(self.shift_px) * 0.5 * self.direction_xy[1]
        if int(k) == self.cur_idx:
            fwd = fwd.clone()
            fwd[0] = fwd[0] + dx_h
            fwd[1] = fwd[1] + dy_h
            if self.symmetric_fb:
                bwd = bwd.clone()
                bwd[0] = bwd[0] - dx_h
                bwd[1] = bwd[1] - dy_h
        elif int(k) == self.cur_idx - 1:
            bwd = bwd.clone()
            bwd[0] = bwd[0] + dx_h
            bwd[1] = bwd[1] + dy_h
            if self.symmetric_fb:
                fwd = fwd.clone()
                fwd[0] = fwd[0] - dx_h
                fwd[1] = fwd[1] - dy_h
        return fwd, bwd

    def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if motion_source == "exact":
            H4, W4 = self._base.bundle.seq.height, self._base.bundle.seq.width
            ch, cw = (H4 + 15) // 16, (W4 + 15) // 16
            z = torch.zeros((ch, cw), dtype=torch.float32, device=self.device)
            return z, z
        return self._base.motion_uncertainty(k, motion_source)

    def cut_state(self, i: int) -> Optional[FrameCutState]:
        return self._base.cut_state(i)

    def thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return self._base.thing_labels(i)

    def expected_coding_error(self, i: int) -> Optional[torch.Tensor]:
        return self._base.expected_coding_error(i)

    def shared_input(self, product_key: str, frame_idx: int) -> Any:
        if str(product_key) in self.missing_shared_inputs:
            return None
        return self._base.shared_input(product_key, frame_idx)

    def frame_quality(self, frame_idx: int) -> Optional[Dict[str, Any]]:
        if "coding_evidence" in self.missing_shared_inputs:
            return None
        return self._base.frame_quality(frame_idx)

    def brightness_change(self, frame_idx: int, donor_idx: Optional[int] = None) -> Optional[Dict[str, Any]]:
        if "brightness_change" in self.missing_shared_inputs:
            return None
        return self._base.brightness_change(frame_idx, donor_idx)


# ==============================================================================
# Part 2b Real-Motion Clip Source (`RealClipTdSource` — MUST-FIX #7)
# ==============================================================================
@dataclass
class RealClipBundle:
    """Loaded & offline-spoiled Part 2b real-motion sequence with original frames & pre-separated splits."""

    clip_id: str
    entry: Dict[str, Any]
    split: str
    frame_indices: List[int]                        # logical indices (e.g. lo..hi for races, 0..N-1 for places)
    orig_frames: Dict[int, Tuple[torch.Tensor, torch.Tensor]]
    split_frames: Dict[int, GrainSplitFrame]
    nvf_path: Optional[str]
    nvf_lo: int
    crop: Optional[Tuple[int, int, int, int]]
    full_size: Tuple[int, int]
    grain_provenance: Dict[str, Any] = field(default_factory=dict)
    notes: Dict[str, Any] = field(default_factory=dict)

    @property
    def keyframe_indices(self) -> List[int]:
        raw = self.notes.get("keyframe_indices")
        return [int(k) for k in raw] if raw else []


def build_part2b_spoiled_bundle(
    entry: Dict[str, Any],
    *,
    split: str = "build",
    max_frames: int = 6,
    crop: Optional[Tuple[int, int, int, int]] = None,
    soften_sigma_px: float = 1.25,
    codec: Optional[str] = None,
    bitrate_tier: Optional[str] = None,
    gop: int = 4,
    grain_mode: str = "grain_after_spoil",
    grain_sigma_10bit: float = 8.0,
    save_split_dir: Optional[str] = None,
    ffmpeg_exe: str = DEFAULT_FFMPEG_EXE,
) -> RealClipBundle:
    """Load a local Part 2b clip (race or ordinary film place) and spoil it offline using the exact same
    softening + optional 2-codec ffmpeg + real 35mm grain plate pipeline as Part 2a."""
    eff_crop = crop if crop is not None else (tuple(entry["crop"]) if entry.get("crop") else None)
    raw_frames, logical_indices = load_part2b_clip_frames(
        entry, max_frames=max_frames, crop=eff_crop, ffmpeg_exe=ffmpeg_exe
    )
    seed_base = sum(ord(ch) for ch in str(entry["id"])) * 31
    split_list, g_prov, notes = _spoil_frame_list(
        raw_frames,
        scene_id=str(entry["id"]),
        seed=seed_base,
        split=split,
        soften_sigma_px=soften_sigma_px,
        codec=codec,
        bitrate_tier=bitrate_tier,
        gop=gop,
        grain_mode=grain_mode,
        grain_sigma_10bit=grain_sigma_10bit,
        save_split_dir=save_split_dir,
        ffmpeg_exe=ffmpeg_exe,
        allow_synthetic_grain_for_unit_test=False,
    )
    # Remap 0-based encoded bitstream keyframe indices onto the clip's logical frame indices (e.g. lo=247..252).
    if notes.get("keyframe_indices") is not None:
        notes["keyframe_indices"] = [
            int(logical_indices[int(k)]) for k in notes["keyframe_indices"] if 0 <= int(k) < len(logical_indices)
        ]
    if notes.get("clean_keyframe_indices") is not None:
        notes["clean_keyframe_indices"] = [
            int(logical_indices[int(k)]) for k in notes["clean_keyframe_indices"] if 0 <= int(k) < len(logical_indices)
        ]
    orig_map: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    split_map: Dict[int, GrainSplitFrame] = {}
    for li, orig_f, sf in zip(logical_indices, raw_frames, split_list):
        orig_map[int(li)] = orig_f
        sf.frame_idx = int(li)
        split_map[int(li)] = sf

    full_w = int(entry.get("width", raw_frames[0][0].shape[1]))
    full_h = int(entry.get("height", raw_frames[0][0].shape[0]))
    return RealClipBundle(
        clip_id=str(entry["id"]),
        entry=dict(entry),
        split=str(split),
        frame_indices=[int(x) for x in logical_indices],
        orig_frames=orig_map,
        split_frames=split_map,
        nvf_path=entry.get("nvf_path"),
        nvf_lo=int(entry.get("lo", 0)),
        crop=eff_crop,
        full_size=(full_w, full_h),
        grain_provenance=g_prov,
        notes=notes,
    )


class RealClipTdSource:
    """`TdFrameSource` over a real local Part 2b clip with real `.nvf` `raw_nvidia` wiring (MUST-FIX #7).

    Zero silent substitution: missing `ours` or missing `.nvf` raises `MissingSharedProductError` loudly!
    """

    def __init__(
        self,
        bundle: RealClipBundle,
        *,
        cuts: Tuple[int, ...] = (),
        ours_flows: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        load_from_disk_dir: Optional[str] = None,
        shared_inputs: Optional[Dict[str, Any]] = None,
        frame_qualities: Optional[Dict[int, Dict[str, Any]]] = None,
        brightness_changes: Optional[Dict[int, Dict[str, Any]]] = None,
        missing_shared_inputs: Optional[Sequence[str]] = None,
        device: torch.device = torch.device("cpu"),
    ):
        self.bundle = bundle
        self.lo = min(bundle.frame_indices)
        self.hi = max(bundle.frame_indices)
        self.source_id = f"part2b_{bundle.clip_id}"
        self.source_bits = int(bundle.notes.get("source_bits", bundle.entry.get("bits", 10)))
        self.cuts = tuple(int(c) for c in cuts)
        self._ours_flows = dict(ours_flows or {})
        self._load_dir = load_from_disk_dir
        self._shared_inputs: Dict[str, Any] = dict(shared_inputs or {})
        self._frame_qualities: Dict[int, Dict[str, Any]] = dict(frame_qualities or {})
        self._brightness_changes: Dict[Any, Any] = dict(brightness_changes or {})
        self.missing_shared_inputs: set = set(str(x) for x in (missing_shared_inputs or ()))
        self.device = torch.device(device)
        self._nv_cache: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
        self._split_cache: Dict[int, GrainSplitFrame] = {}

    def shared_input(self, product_key: str, frame_idx: int) -> Any:
        pk = str(product_key)
        if pk in self.missing_shared_inputs:
            return None
        if pk not in self._shared_inputs:
            return None
        return _resolve_injected_shared_value(
            self._shared_inputs[pk], int(frame_idx), self.device, product_key=pk
        )

    def frame_quality(self, frame_idx: int) -> Optional[Dict[str, Any]]:
        if "coding_evidence" in self.missing_shared_inputs:
            return None
        return self._frame_qualities.get(int(frame_idx))

    def brightness_change(self, frame_idx: int, donor_idx: Optional[int] = None) -> Optional[Dict[str, Any]]:
        if "brightness_change" in self.missing_shared_inputs:
            return None
        return _resolve_injected_brightness(self._brightness_changes, int(frame_idx), donor_idx)

    def motion_source_actual(self, motion_source: str) -> str:
        if motion_source == "raw_nvidia":
            return "raw_nvidia_nvf" if (self.bundle.nvf_path and os.path.isfile(self.bundle.nvf_path)) else "missing_raw_nvidia"
        if motion_source == "ours":
            return "ours" if self._ours_flows else "missing_ours"
        return str(motion_source)

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        sf = self.bundle.split_frames[int(i)]
        Y = sf.film_y.to(self.device)
        UV = sf.film_uv.to(self.device)
        return Y, UV, ops.half_frame(Y, UV)

    def queue_range(self, cur_idx: int) -> Tuple[int, int]:
        return self.lo, self.hi

    def grain_split(self, i: int) -> Optional[GrainSplitFrame]:
        idx = int(i)
        if self._load_dir is not None:
            if idx not in self._split_cache:
                pos_idx = self.bundle.frame_indices.index(idx)
                sf_loaded = load_grain_split_files(self._load_dir, pos_idx, device=self.device)
                sf_loaded.frame_idx = idx
                self._split_cache[idx] = sf_loaded
            return self._split_cache[idx]
        sf = self.bundle.split_frames.get(idx)
        if sf is None:
            return None
        return GrainSplitFrame(
            frame_idx=idx,
            film_y=sf.film_y.to(self.device),
            film_uv=sf.film_uv.to(self.device),
            clean_y=sf.clean_y.to(self.device),
            grain_y=sf.grain_y.to(self.device),
            clean_uv=None if sf.clean_uv is None else sf.clean_uv.to(self.device),
            grain_uv=None if sf.grain_uv is None else sf.grain_uv.to(self.device),
            grain_var_luma=None if sf.grain_var_luma is None else sf.grain_var_luma.to(self.device),
            grain_var_band=None if sf.grain_var_band is None else sf.grain_var_band.to(self.device),
            source_files=dict(sf.source_files),
            separator_tag=sf.separator_tag,
            split_law=getattr(sf, "split_law", ""),
            separator_commit=getattr(sf, "separator_commit", ""),
            separator_mode=getattr(sf, "separator_mode", ""),
            neighbours_used=int(getattr(sf, "neighbours_used", 0)),
            mean_keff=float(getattr(sf, "mean_keff", 0.0)),
            back_frames=int(getattr(sf, "back_frames", 0)),
            ahead_frames=int(getattr(sf, "ahead_frames", 0)),
            law_version=int(getattr(sf, "law_version", 0)),
        )

    def motion_pair(
        self,
        k: int,
        motion_source: str,
        thing: int = FRAME_FETCH_THING_BG,
    ) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        if motion_source == "raw_nvidia":
            if not self.bundle.nvf_path or not os.path.isfile(self.bundle.nvf_path):
                raise MissingSharedProductError(
                    f"Part 2b clip {self.bundle.clip_id} has no local .nvf file for motion_source='raw_nvidia'."
                )
            if k not in self._nv_cache:
                pair = read_nvf_motion_pair(
                    self.bundle.nvf_path,
                    pair_k=k,
                    lo=self.bundle.nvf_lo,
                    device=torch.device("cpu"),
                    crop=self.bundle.crop,
                    full_size=self.bundle.full_size,
                )
                if pair is None:
                    raise MissingSharedProductError(
                        f"Pair k={k} out of range in .nvf file {self.bundle.nvf_path} (lo={self.bundle.nvf_lo})."
                    )
                self._nv_cache[k] = pair
            f, b = self._nv_cache[k]
            return f.to(self.device), b.to(self.device)
        if motion_source == "ours":
            if k not in self._ours_flows:
                raise MissingSharedProductError(
                    f"Part 2b clip {self.bundle.clip_id} missing precomputed 'ours' motion pair k={k}."
                )
            f, b = self._ours_flows[k]
            return f.to(self.device), b.to(self.device)
        raise MissingSharedProductError(
            f"motion_source={motion_source!r} is unavailable on real Part 2b clip {self.bundle.clip_id} "
            "(analytic 'exact' motion exists only on Part 2a)."
        )

    def motion_uncertainty(self, k: int, motion_source: str) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        mp = self.motion_pair(k, motion_source, thing=FRAME_FETCH_THING_BG)
        if mp is None:
            return None
        fwd, bwd = mp
        ca = self.bundle.split_frames[k].clean_y
        cb = self.bundle.split_frames[k + 1].clean_y
        return (
            _photometric_match_uncertainty_cells(ca, cb, fwd, self.device),
            _photometric_match_uncertainty_cells(cb, ca, bwd, self.device),
        )

    def cut_state(self, i: int) -> Optional[FrameCutState]:
        return None

    def thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return None

    def expected_coding_error(self, i: int) -> Optional[torch.Tensor]:
        if "coding_evidence" in self.missing_shared_inputs:
            return None
        val = self.shared_input("coding_evidence", int(i))
        if torch.is_tensor(val) and val.ndim == 3 and val.shape[-1] == 3:
            return val
        return None


def load_part2e_chroma_prepared_entry(
    entry_id: str,
    *,
    split: Optional[str] = None,
    manifest: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """Look up a prepared Entry #37 chroma entry from `td_material.json` (`part_2e_chroma_prepared`).

    Returns a copy of the entry dict with resolved `"split"`. Raises `KeyError` if `entry_id` is absent.
    """
    m = manifest or load_td_material_manifest()
    p2e = m.get("part_2e_chroma_prepared", {})
    splits = (str(split),) if split is not None else ("build", "fresh_held_out")
    for sp in splits:
        for item in p2e.get(sp, []):
            if str(item.get("id")) == str(entry_id):
                out = dict(item)
                out["split"] = sp
                return out
    raise KeyError(
        f"Part 2e chroma prepared entry {entry_id!r} not found in splits={splits} of td_material.json"
    )


def load_part2f_pulse_breathing_entry(
    entry_id: str,
    *,
    split: Optional[str] = None,
    manifest: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """Look up a prepared Entry #38 pulse/breathing entry from `td_material.json` (`part_2f_pulse_breathing_prepared`).

    Accepts `"breathing_benchmark"` as well as any `build` / `fresh_held_out` stream ID.
    Returns a copy of the entry dict with resolved `"split"`. Raises `KeyError` if `entry_id` is absent.
    """
    m = manifest or load_td_material_manifest()
    p2f = m.get("part_2f_pulse_breathing_prepared", {})
    if split is None and str(entry_id) == "breathing_benchmark" and "breathing_benchmark" in p2f:
        out = dict(p2f["breathing_benchmark"])
        out["id"] = "breathing_benchmark"
        out["split"] = "benchmark"
        return out
    splits = (str(split),) if split is not None else ("build", "fresh_held_out")
    for sp in splits:
        raw_items = p2f.get(sp, [])
        items = [raw_items] if isinstance(raw_items, dict) else list(raw_items)
        for item in items:
            if str(item.get("id")) == str(entry_id):
                out = dict(item)
                out["split"] = sp
                return out
    raise KeyError(
        f"Part 2f pulse/breathing prepared entry {entry_id!r} not found in splits={splits} of td_material.json"
    )
