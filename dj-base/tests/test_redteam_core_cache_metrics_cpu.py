"""Cross-Model Independent Adversarial Red-Team CPU Suite for `cache.py` and `metrics.py`.

Strictly blind: authored solely from public API contracts (`cache_api.txt`, `metrics_api.txt`),
frozen framework contracts (`contracts.py`, `datasets.py`, `settings.json`, `ops.py`,
`stations/pipeline.py`, `stations/station1_time.py`), and upstream audit specifications
(`2026-12-29_claude-audit-common-base.md`, `AUDIT-COMMON-BASE.md`).

Pure CPU only (zero GPU / CUDA, zero bytecode files). Every protection / invalidation test
calls real production entrypoints (`DejudderPipeline.run`, `StageCache`,
`fingerprint_source_inputs`, `FilmPlaceSource.input_files_for_stage`, `find_worst_crop`,
`warp_pair_bgr_for_worst_check`) and includes same-input negative controls.
"""
from __future__ import annotations

import copy
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

# Enforce pure CPU and zero .pyc generation BEFORE importing torch or dj-base modules.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"
sys.dont_write_bytecode = True

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import numpy as np
import torch

torch.set_num_threads(1)

import ops
from cache import StageCache, fingerprint_source_inputs
from datasets import FilmPlaceSource
from metrics import find_worst_crop, warp_pair_bgr_for_worst_check, yuv_to_bgr8
from settings import load_registry
from stations.pipeline import DejudderPipeline

CPU = torch.device("cpu")


# ==============================================================================
# Deterministic Pure-CPU Synthetic Stencil Fixtures
# ==============================================================================
def _pack_yu(Y: torch.Tensor, UV: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    Yc = Y.clone().float()
    UVc = UV.clone().float()
    return (Yc, UVc, ops.half_frame(Yc, UVc))


def _make_bg_planes(H: int, W: int, seed: int = 11, base_y: float = 220.0) -> Tuple[torch.Tensor, torch.Tensor]:
    """Textured dark stationary background (2H, 2W) luma + (2, H, W) chroma."""
    gen = torch.Generator(device="cpu").manual_seed(seed)
    y4, x4 = torch.meshgrid(
        torch.arange(2 * H, dtype=torch.float32),
        torch.arange(2 * W, dtype=torch.float32),
        indexing="ij",
    )
    tex = 28.0 * torch.sin(x4 * 0.33 + 0.2) + 24.0 * torch.cos(y4 * 0.29 - 0.4)
    grain = (torch.rand((2 * H, 2 * W), generator=gen) - 0.5) * 20.0
    Y = (base_y + tex + grain).clamp(80.0, 900.0)
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    U = (500.0 + 14.0 * torch.sin(xh * 0.25)).clamp(128.0, 896.0)
    V = (524.0 + 14.0 * torch.cos(yh * 0.27)).clamp(128.0, 896.0)
    return Y, torch.stack([U, V], dim=0)


def _make_high_contrast_patch(ph: int, pw: int, seed: int = 51, bias: float = 520.0) -> Tuple[torch.Tensor, torch.Tensor]:
    gen = torch.Generator(device="cpu").manual_seed(seed)
    y4, x4 = torch.meshgrid(
        torch.arange(2 * ph, dtype=torch.float32),
        torch.arange(2 * pw, dtype=torch.float32),
        indexing="ij",
    )
    bars = (((y4.long() // 2) + (x4.long() // 3)) % 2).float()
    diag = (((y4.long() - x4.long()) % 5) < 2).float()
    jitter = (torch.rand((2 * ph, 2 * pw), generator=gen) - 0.5) * 50.0
    Y = (bias - 180.0 + 260.0 * bars + 110.0 * diag + jitter).clamp(96.0, 920.0)
    U = torch.full((ph, pw), 430.0, dtype=torch.float32)
    V = torch.full((ph, pw), 620.0, dtype=torch.float32)
    return Y, torch.stack([U, V], dim=0)


def _paste_half_aligned(
    dst_Y: torch.Tensor,
    dst_UV: torch.Tensor,
    src_Y: torch.Tensor,
    src_UV: torch.Tensor,
    y0: int,
    x0: int,
) -> None:
    H, W = dst_UV.shape[-2:]
    ph, pw = src_UV.shape[-2:]
    sy0, sx0 = max(0, -y0), max(0, -x0)
    sy1, sx1 = min(ph, H - y0), min(pw, W - x0)
    if sy1 <= sy0 or sx1 <= sx0:
        return
    dy0, dx0 = y0 + sy0, x0 + sx0
    dy1, dx1 = y0 + sy1, x0 + sx1
    dst_UV[:, dy0:dy1, dx0:dx1] = src_UV[:, sy0:sy1, sx0:sx1]
    dst_Y[2 * dy0 : 2 * dy1, 2 * dx0 : 2 * dx1] = src_Y[2 * sy0 : 2 * sy1, 2 * sx0 : 2 * sx1]


def _serialize_owner_data(P: ops.OwnerData) -> Dict[str, Any]:
    """Serialize an ops.OwnerData instance to the stored_owner_map dict contract."""
    out: Dict[str, Any] = {}
    for key in ("va", "vb", "trust", "S4", "D", "a", "b", "n", "ej", "ek", "s", "q", "wa", "wb", "bad4"):
        if hasattr(P, key):
            val = getattr(P, key)
            out[key] = val.clone().cpu() if torch.is_tensor(val) else val
    return out


class MutableStencilSource:
    """In-memory FrameSource whose frames, raw motion, and optional stored owner maps can be mutated
    between DejudderPipeline runs to test StageCache invalidation honestly through real seams.
    """

    def __init__(
        self,
        frames_yu: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        cam_pairs: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]],
        owner_maps: Optional[Dict[int, Dict[str, Any]]] = None,
        dynamic_raw_from_frames: bool = False,
        source_id: str = "redteam_stencil_src",
    ) -> None:
        self.lo = min(frames_yu.keys())
        self.hi = max(frames_yu.keys())
        self.source_id = source_id
        self.hdr = False
        self.crop = None
        self._frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {
            i: _pack_yu(Y, UV) for i, (Y, UV) in frames_yu.items()
        }
        self._raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {
            k: (F.clone(), G.clone()) for k, (F, G) in raw_pairs.items()
        }
        self._cam_pairs = {
            k: (
                None if a is None else a.clone(),
                None if b is None else b.clone(),
            )
            for k, (a, b) in cam_pairs.items()
        }
        self._owner_maps: Optional[Dict[int, Dict[str, Any]]] = (
            {i: copy.deepcopy(om) for i, om in owner_maps.items()} if owner_maps is not None else None
        )
        self._dynamic_raw = bool(dynamic_raw_from_frames)

    def set_frame(self, i: int, Y: torch.Tensor, UV: torch.Tensor) -> None:
        self._frames[i] = _pack_yu(Y, UV)

    def set_raw_pair(self, k: int, F: torch.Tensor, G: torch.Tensor) -> None:
        self._raw_pairs[k] = (F.clone(), G.clone())

    def set_stored_owner_map(self, i: int, om: Dict[str, Any]) -> None:
        if self._owner_maps is None:
            self._owner_maps = {}
        self._owner_maps[i] = copy.deepcopy(om)

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        Y, UV, Ih = self._frames[i]
        return Y.clone(), UV.clone(), Ih.clone()

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi):
            return None
        base_pair = self._raw_pairs.get(k)
        if base_pair is None:
            return None
        if not self._dynamic_raw:
            return base_pair[0].clone(), base_pair[1].clone()
        # Compute SAD channel dynamically from actual frame(k) and frame(k+1) pixels so
        # frame(k) mutations flow into raw_motion(k) just like uncached RaceCutoutSource/FilmPlaceSource.
        F, G = base_pair[0].clone(), base_pair[1].clone()
        Ik = self._frames[k][2]
        Jk = self._frames[k + 1][2]
        sad_f = ops._FieldLevel(Ik, Jk, 4, 4, 1).sad(F[:2])
        sad_g = ops._FieldLevel(Jk, Ik, 4, 4, 1).sad(G[:2])
        F[2] = sad_f
        G[2] = sad_g
        return F, G

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if not (self.lo <= k < self.hi) or k not in self._raw_pairs:
            return None
        hc, wc = self._raw_pairs[k][0].shape[-2:]
        return torch.ones((hc, wc), dtype=torch.float32), torch.ones((hc, wc), dtype=torch.float32)

    def camera_pair(
        self, k: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        pair = self._cam_pairs.get(k)
        if pair is None:
            return None
        a = None if pair[0] is None else pair[0].to(device).clone()
        b = None if pair[1] is None else pair[1].to(device).clone()
        return (a, b)

    def stored_owner_map(
        self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0
    ) -> Optional[Dict[str, Any]]:
        if opt4_active or self._owner_maps is None:
            return None
        om = self._owner_maps.get(i)
        if om is None:
            return None
        return {k: (v.clone() if torch.is_tensor(v) else v) for k, v in om.items()}

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        return None

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return None


def _compute_all_owner_dicts(src: MutableStencilSource, H: int, W: int) -> Dict[int, Dict[str, Any]]:
    """Build genuine L12 OwnerData maps via ops.py for every frame in [src.lo, src.hi]."""
    grid = ops.get_grid(H, W, CPU)
    raw_frames: Dict[int, ops.OwnerData] = {}
    for i in range(src.lo, src.hi + 1):
        Y4, _, Ih = src.frame(i)
        Jn, J4 = (src.frame(i + 1)[2], src.frame(i + 1)[0]) if (i + 1) <= src.hi else (None, None)
        Kp, K4 = (src.frame(i - 1)[2], src.frame(i - 1)[0]) if (i - 1) >= src.lo else (None, None)
        nx = src.raw_motion(i) if i < src.hi else None
        pv = src.raw_motion(i - 1) if (i - 1) >= src.lo else None
        wa = src.camera_pair(i, grid.HC, grid.WC, CPU)[0] if i < src.hi else None
        wb = src.camera_pair(i - 1, grid.HC, grid.WC, CPU)[1] if (i - 1) >= src.lo else None
        raw_frames[i] = ops.build_owner_frame(i, Ih, Y4, Jn, J4, Kp, K4, nx, pv, (wa, wb), grid)

    out_dicts: Dict[int, Dict[str, Any]] = {}
    for i in range(src.lo, src.hi + 1):
        P = copy.deepcopy(raw_frames[i])
        Qn = copy.deepcopy(raw_frames[i + 1]) if (i + 1) in raw_frames else None
        Qp = copy.deepcopy(raw_frames[i - 1]) if (i - 1) in raw_frames else None
        ops.owner_order(P, Qn, Qp, grid)
        ops.owner_again(P, Qn, Qp, grid)
        ops.owner_order(P, Qn, Qp, grid)
        for nb_idx, Q_nb in ((i - 1, Qp), (i + 1, Qn)):
            if Q_nb is not None and not hasattr(Q_nb, "na"):
                Q_nb_n = raw_frames.get(nb_idx + 1)
                Q_nb_p = raw_frames.get(nb_idx - 1)
                ops.owner_order(Q_nb, Q_nb_n, Q_nb_p, grid)
        ops.owner_finish(P, grid, ((Qn, 1), (Qp, -1)))
        P.S4 = ops.owner_fine(P, grid)
        P.bad4 = None
        out_dicts[i] = _serialize_owner_data(P)
    return out_dicts


def _build_mirrored_s08_stencil_fixture() -> Tuple[MutableStencilSource, Tuple[torch.Tensor, torch.Tensor], Dict[str, Any]]:
    """Build compact (H=44, W=60, lo=0, hi=5) fixture for pair_k=4, s=0.8 (MirroredSource).

    Geometry engineered so `pair_k - 2` (base frame 2 = effective frame 7 in MirroredSource)
    controls `_apply_loose(C_6, _get_pre(7), _get_pre(5))` on `N_c = eff 6 (base 3)`:
      - `eff 4 (base 5, A)` has `fg1` over `[6:24, 16:36]` moving `(+24, 0)` to `[6:24, 40:60]` in
        `eff 5 (base 4, B)`, exposing `[14:24, 16:21]` at `s_eff = 0.2` while `A.zone` & `B.zone`
        mask `[6:24, 16:36]` and `K_c = eff 3` is OOB (`eff.lo = 4`).
      - `eff 6 (base 3, N_c)` has anchor `fg` at `[0:6, 16:36]` (`120 px >= small=64`) touching
        stationary bright plaque `Y = 860` (`va = vb = 0`, `ej = ek = 80`) at `[6:24, 16:36]`.
        Because `zone + far = 2 + 6 = 8` rows, `[14:24, 16:36]` starts with `C_6.zone = False`
        so Station 5 fetches `Y = 860` from `N_c` whenever `_get_pre(7)` covers `[6:24, 16:36]`.
      - Initial state: `base 2 (pair_k - 2 = eff 7)` has moving `fg` (`va=-16, vb=+16`) on
        `[6:24, 16:36]` and normal textured pixels (`bar = False`) -> `_get_pre(7) = True` ->
        `C_6.zone[14:24, 16:36]` stays `False` -> output `O` paints `Y = 860`.
      - Mutation 1 (`om2_stationary` on `stored_owner_map(2)`): clears motion (`va = vb = 0`)
        -> `_get_pre(7) = False` -> `_apply_loose` floods `C_6.fg` & `C_6.zone` across `[6:24, 16:36]`
        -> Station 5 loses `Y = 860` -> `(O, C)` changes!
      - Mutation 2 (`mut_Y2` on `base.frame(2)` ONLY): top 24 half-res rows (`54.5% < 60%`) dark
        studio bar `Y = 64` -> `bar[:24, :] = True` clears `_get_pre(7)` on `[6:24, 16:36]` ->
        `_apply_loose` floods `C_6.fg` & `C_6.zone` -> Station 5 loses `Y = 860` -> `(O, C)` changes!
    """
    H, W = 44, 60
    HC, WC = H // 4, W // 4
    bg_Y, bg_UV = _make_bg_planes(H, W, seed=17, base_y=210.0)
    fg1_Y, fg1_UV = _make_high_contrast_patch(18, 20, seed=31, bias=540.0)
    fg2_Y, fg2_UV = _make_high_contrast_patch(18, 20, seed=41, bias=480.0)
    anc_Y, anc_UV = _make_high_contrast_patch(6, 20, seed=61, bias=600.0)

    frames_yu: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {
        i: (bg_Y.clone(), bg_UV.clone()) for i in range(6)
    }
    # Base 5 (eff 4 = A): fg1 at [6:24, 16:36] -> moves (+24, 0) to [6:24, 40:60] in Base 4 (eff 5 = B)
    _paste_half_aligned(frames_yu[5][0], frames_yu[5][1], fg1_Y, fg1_UV, 6, 16)
    _paste_half_aligned(frames_yu[4][0], frames_yu[4][1], fg1_Y, fg1_UV, 6, 40)
    # Base 4 (eff 5 = B): fg2 covers [6:24, 16:36]
    _paste_half_aligned(frames_yu[4][0], frames_yu[4][1], fg2_Y, fg2_UV, 6, 16)
    # Base 3 (eff 6 = N_c): anchor fg at [0:6, 16:36] + stationary bright plaque Y=860 at [6:24, 16:36]
    _paste_half_aligned(frames_yu[3][0], frames_yu[3][1], anc_Y, anc_UV, 0, 16)
    frames_yu[3][0][12:48, 32:72] = 860.0
    frames_yu[3][1][0, 6:24, 16:36] = 280.0
    frames_yu[3][1][1, 6:24, 16:36] = 740.0

    z_h = torch.zeros(2, H, W, dtype=torch.float32)

    def _cell_pair(vf_half: torch.Tensor, vg_half: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        cf = vf_half[:, 2::4, 2::4]
        cg = vg_half[:, 2::4, 2::4]
        s1 = torch.ones((1, HC, WC), dtype=torch.float32)
        return torch.cat([cf, s1], dim=0), torch.cat([cg, s1.clone()], dim=0)

    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {p: _cell_pair(z_h, z_h) for p in range(5)}
    # Base pair 4 (4 -> 5): fg1 at [6:24, 40:60] in 4 <-> [6:24, 16:36] in 5
    vf4, vg5 = z_h.clone(), z_h.clone()
    vf4[0, 6:24, 40:60] = -24.0
    vg5[0, 6:24, 16:36] = 24.0
    raw_pairs[4] = _cell_pair(vf4, vg5)

    z_cam = torch.zeros(2, HC, WC, dtype=torch.float32)
    cam_pairs = {p: (z_cam.clone(), z_cam.clone()) for p in range(5)}
    src = MutableStencilSource(frames_yu, raw_pairs, cam_pairs, owner_maps=None, dynamic_raw_from_frames=False)
    owner_dicts = _compute_all_owner_dicts(src, H, W)

    # Zero all owner maps first for clean deterministic stencil masks
    for idx_all in range(6):
        om = owner_dicts[idx_all]
        om["va"].zero_()
        om["vb"].zero_()
        om["ej"].zero_()
        om["ek"].zero_()
        om["trust"].fill_(4.0)
        if om.get("q") is not None:
            om["q"][:] = 1.0

    # Base 5 (eff 4 = A): fg1 at [6:24, 16:36], moving (+24, 0) in eff time (vb_base = +24, va_base = -24)
    owner_dicts[5]["va"][0, 6:24, 16:36] = -24.0
    owner_dicts[5]["vb"][0, 6:24, 16:36] = 24.0
    # Base 4 (eff 5 = B): fg1 at [6:24, 40:60] + fg2 at [6:24, 16:36] so _get_pre(5) & B.zone cover [6:24, 16:36]
    owner_dicts[4]["va"][0, 6:24, 40:60] = -24.0
    owner_dicts[4]["vb"][0, 6:24, 40:60] = 24.0
    owner_dicts[4]["va"][0, 6:24, 16:36] = 20.0
    owner_dicts[4]["vb"][0, 6:24, 16:36] = -20.0
    # Base 3 (eff 6 = N_c): anchor fg at [0:6, 16:36], stationary bright plaque with high ej/ek across [0:24, 16:36]
    owner_dicts[3]["va"][0, 0:6, 16:36] = 12.0
    owner_dicts[3]["vb"][0, 0:6, 16:36] = -12.0
    owner_dicts[3]["ej"][0:24, 16:36] = 80.0
    owner_dicts[3]["ek"][0:24, 16:36] = 80.0
    # Base 2 (`pair_k - 2` = eff 7): initially moving fg over [6:24, 16:36] so _get_pre(7) == True!
    om2_initial = copy.deepcopy(owner_dicts[2])
    om2_initial["va"][0, 6:24, 16:36] = -16.0
    om2_initial["vb"][0, 6:24, 16:36] = 16.0
    owner_dicts[2] = om2_initial

    src = MutableStencilSource(frames_yu, raw_pairs, cam_pairs, owner_maps=owner_dicts, dynamic_raw_from_frames=False)

    # Mutation 1 (`stored_owner_map(2)`): stationary background (va=vb=0) -> _get_pre(7) flips False!
    om2_stationary = copy.deepcopy(om2_initial)
    om2_stationary["va"].zero_()
    om2_stationary["vb"].zero_()

    # Mutation 2 (`base.frame(2)` ONLY): top 24 half-res rows dark studio bar (24/44 < 0.6) -> bar[:24]=True -> _get_pre(7)=False!
    mut_Y2 = frames_yu[2][0].clone()
    mut_UV2 = frames_yu[2][1].clone()
    mut_Y2[:48, :] = 64.0
    mut_UV2[:, :24, :] = 512.0
    return src, (mut_Y2, mut_UV2), om2_stationary


def _build_non_mirrored_s02_on_the_fly_fixture() -> Tuple[
    MutableStencilSource,
    Tuple[torch.Tensor, torch.Tensor],
    Tuple[torch.Tensor, torch.Tensor],
]:
    """Build compact (H=44, W=60, lo=0, hi=6, NO stored owner maps) fixture for pair_k=3, s=0.2.

    Symmetric unmirrored analogue of `_build_mirrored_s08_stencil_fixture`:
      - Frame 3 (A): fg1 at [8:28, 16:36] moving (+24, 0) to [8:28, 40:60] in Frame 4 (B), exposing
        [10:18, 16:21] at s=0.2 while A.zone masks [8:28, 16:36].
      - Frame 4 (B) and Frame 5 (N_c) both have fg2/fg3 covering [8:28, 16:36] (with matching shifted
        patches in their neighbors so B.zone and N_c.zone are 100% True on [8:28, 16:36]!).
      - Frame 2 (K_c = `pair_k - 1`) has anchor fg at [28:40, 16:32] (matching [28:40, 4:20] in Frame 1
        and [28:40, 28:44] in Frame 3 so `C_2.fg[28:40, 16:32]` is 100% True!) AND bright `Y=860`
        stationary plaque at [8:28, 16:36].
      - Frame 1 (`pair_k - 2`) has `p01` at [8:28, 16:36] matching `p01` at [8:28, 32:52] in Frame 0
        (`pair_k - 3`!) along `vb = (+16, 0)` with 0.0 error -> `fg=True` on Frame 1 -> `_get_pre(1)=True`
        -> `C_2` keeps rows [10:18, 16:21] as `Y=860` background!
      - Mutating `frame(1)` (`pair_k - 2`, top 24 half-res rows dark `Y=64` bar) OR mutating `frame(0)`
        (`pair_k - 3` ONLY, making `(0, 0)` match Frame 1 with 0.0 error while `(+16, 0)` mismatches by >300!)
        flips `_get_pre(1)` on [8:24, 16:36] to False -> `_apply_loose` floods `C_2.fg` & `C_2.zone`
        across [8:28, 16:36] -> final `(O, C)` drops from `Y~860` to `Y~210`!
    """
    H, W = 44, 60
    HC, WC = H // 4, W // 4
    bg_Y, bg_UV = _make_bg_planes(H, W, seed=23, base_y=210.0)
    fg1_Y, fg1_UV = _make_high_contrast_patch(20, 20, seed=71, bias=540.0)
    fg2_Y, fg2_UV = _make_high_contrast_patch(20, 20, seed=81, bias=480.0)
    fg3_Y, fg3_UV = _make_high_contrast_patch(20, 20, seed=87, bias=510.0)
    anchor_Y, anchor_UV = _make_high_contrast_patch(12, 16, seed=91, bias=600.0)
    p01_Y, p01_UV = _make_high_contrast_patch(20, 20, seed=111, bias=660.0)

    frames_yu: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {
        i: (bg_Y.clone(), bg_UV.clone()) for i in range(7)
    }

    # Frame 0 (`pair_k - 3`): p01 at [8:28, 32:52]
    _paste_half_aligned(frames_yu[0][0], frames_yu[0][1], p01_Y, p01_UV, 8, 32)
    # Frame 1 (`pair_k - 2`): p01 at [8:28, 16:36] + anchor at [28:40, 4:20]
    _paste_half_aligned(frames_yu[1][0], frames_yu[1][1], p01_Y, p01_UV, 8, 16)
    _paste_half_aligned(frames_yu[1][0], frames_yu[1][1], anchor_Y, anchor_UV, 28, 4)
    # Frame 2 (`pair_k - 1` = K_c): bright plaque at [8:28, 16:36] + anchor at [28:40, 16:32] + fg2 pre-pos [8:28, 36:56]
    _paste_half_aligned(frames_yu[2][0], frames_yu[2][1], fg2_Y, fg2_UV, 8, 36)
    frames_yu[2][0][16:56, 32:72] = 860.0
    frames_yu[2][1][0, 8:28, 16:36] = 280.0
    frames_yu[2][1][1, 8:28, 16:36] = 740.0
    _paste_half_aligned(frames_yu[2][0], frames_yu[2][1], anchor_Y, anchor_UV, 28, 16)
    # Frame 3 (`pair_k` = A): fg1 at [8:28, 16:36] + anchor at [28:40, 28:44]
    _paste_half_aligned(frames_yu[3][0], frames_yu[3][1], fg1_Y, fg1_UV, 8, 16)
    _paste_half_aligned(frames_yu[3][0], frames_yu[3][1], anchor_Y, anchor_UV, 28, 28)
    # Frame 4 (`pair_k + 1` = B): fg1 at [8:28, 40:60] + fg2 at [8:28, 16:36]
    _paste_half_aligned(frames_yu[4][0], frames_yu[4][1], fg1_Y, fg1_UV, 8, 40)
    _paste_half_aligned(frames_yu[4][0], frames_yu[4][1], fg2_Y, fg2_UV, 8, 16)
    # Frame 5 (`pair_k + 2` = N_c): fg2 landed at [8:28, 0:20] or fg3 covering [8:28, 16:36] -> [8:28, 36:56] in Frame 6!
    _paste_half_aligned(frames_yu[5][0], frames_yu[5][1], fg3_Y, fg3_UV, 8, 16)
    _paste_half_aligned(frames_yu[6][0], frames_yu[6][1], fg3_Y, fg3_UV, 8, 36)

    z_h = torch.zeros(2, H, W, dtype=torch.float32)

    def _cell_pair(vf_half: torch.Tensor, vg_half: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        cf = vf_half[:, 2::4, 2::4]
        cg = vg_half[:, 2::4, 2::4]
        s1 = torch.ones((1, HC, WC), dtype=torch.float32)
        return torch.cat([cf, s1], dim=0), torch.cat([cg, s1.clone()], dim=0)

    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    # Pair 0 (0 -> 1): p01 [8:28, 32:52] -> [8:28, 16:36] (-16, 0) / (+16, 0)
    vf0, vg1 = z_h.clone(), z_h.clone()
    vf0[0, 8:28, 32:52] = -16.0
    vg1[0, 8:28, 16:36] = 16.0
    raw_pairs[0] = _cell_pair(vf0, vg1)
    # Pair 1 (1 -> 2): p01 [8:28, 16:36] (-16, 0); anchor [28:40, 4:20] -> [28:40, 16:32] (+12, 0)
    vf1, vg2 = z_h.clone(), z_h.clone()
    vf1[0, 8:28, 16:36] = -16.0
    vf1[0, 28:40, 4:20] = 12.0
    vg2[0, 28:40, 16:32] = -12.0
    raw_pairs[1] = _cell_pair(vf1, vg2)
    # Pair 2 (2 -> 3): anchor [28:40, 16:32] -> [28:40, 28:44] (+12, 0); fg2 [8:28, 36:56] (-20, 0); fg1 in 3 bwd (-24, 0)
    vf2, vg3 = z_h.clone(), z_h.clone()
    vf2[0, 28:40, 16:32] = 12.0
    vf2[0, 8:28, 36:56] = -20.0
    vg3[0, 28:40, 28:44] = -12.0
    vg3[0, 8:28, 16:36] = -24.0
    raw_pairs[2] = _cell_pair(vf2, vg3)
    # Pair 3 (3 -> 4): fg1 [8:28, 16:36] -> [8:28, 40:60] (+24, 0); fg2 in 4 [8:28, 16:36] bwd (+20, 0) to [8:28, 36:56] in 2/3!
    vf3, vg4 = z_h.clone(), z_h.clone()
    vf3[0, 8:28, 16:36] = 24.0
    vg4[0, 8:28, 40:60] = -24.0
    vg4[0, 8:28, 16:36] = 20.0
    raw_pairs[3] = _cell_pair(vf3, vg4)
    # Pair 4 (4 -> 5): fg2 in 4 [8:28, 16:36] (-20, 0); fg3 in 5 [8:28, 16:36] bwd (-20, 0)
    vf4, vg5 = z_h.clone(), z_h.clone()
    vf4[0, 8:28, 16:36] = -20.0
    vg5[0, 8:28, 16:36] = -20.0
    raw_pairs[4] = _cell_pair(vf4, vg5)
    # Pair 5 (5 -> 6): fg3 [8:28, 16:36] -> [8:28, 36:56] (+20, 0)
    vf5, vg6 = z_h.clone(), z_h.clone()
    vf5[0, 8:28, 16:36] = 20.0
    vg6[0, 8:28, 36:56] = -20.0
    raw_pairs[5] = _cell_pair(vf5, vg6)

    z_cam = torch.zeros(2, HC, WC, dtype=torch.float32)
    cam_pairs = {p: (z_cam.clone(), z_cam.clone()) for p in range(6)}
    src = MutableStencilSource(frames_yu, raw_pairs, cam_pairs, owner_maps=None, dynamic_raw_from_frames=True)

    # Mutation A for `pair_k - 2` (Frame 1): top 24 half-res rows (54.5% < 60%) dark studio black Y=64 bar
    mut_Y1 = frames_yu[1][0].clone()
    mut_UV1 = frames_yu[1][1].clone()
    mut_Y1[:48, :] = 64.0
    mut_UV1[:, :24, :] = 512.0
    mut_frame1 = (mut_Y1, mut_UV1)

    # Mutation B for `pair_k - 3` (Frame 0 ONLY! Frame 1 untouched!):
    # Make Frame 0 identical to Frame 1 on [8:28, 16:36] so (0, 0) has dk == 0.0, while [8:28, 32:52]
    # is bright 920 so (+16, 0) has huge dk > 300!
    mut_Y0 = frames_yu[1][0].clone()
    mut_UV0 = frames_yu[1][1].clone()
    mut_Y0[16:56, 64:104] = 920.0
    mut_UV0[:, 8:28, 32:52] = 880.0
    mut_frame0 = (mut_Y0, mut_UV0)

    return src, mut_frame1, mut_frame0


# ==============================================================================
# Red-Team Test Suite: cache.py & metrics.py
# ==============================================================================
class TestRedTeamCoreCacheMetricsCPU(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(0)
        self.registry = load_registry()
        _, self.l12_sw = self.registry.resolve_preset("L12")

    # ------------------------------------------------------------------
    # [P0-1a] Mirrored s=0.8 (pair_k=4, lo=0, hi=5): pair_k - 2 frame & owner map
    # ------------------------------------------------------------------
    def test_01_p0_1_stage_cache_mirrored_s08_pair_k_minus_2_frame_and_owner_map_invalidation(self) -> None:
        """[P0-1] Mirrored s=0.8 (pair_k=4, lo=0, hi=5): mutating `base.frame(pair_k - 2)` (frame 2)
        OR `stored_owner_map(pair_k - 2)` MUST invalidate StageCache (both RAM and disk) and return
        the fresh `(O, C)` rather than stale cached output. Includes 100% cache-hit negative control.
        """
        with tempfile.TemporaryDirectory() as tmp_dir:
            src, (mut_Y2, mut_UV2), om2_stationary = _build_mirrored_s08_stencil_fixture()
            cache = StageCache(self.registry, cache_dir=tmp_dir, enable_disk=True)
            pipe = DejudderPipeline(registry=self.registry, cache=cache, device=CPU)
            pipe_uncached = DejudderPipeline(registry=self.registry, cache=None, device=CPU)

            fps_0 = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
            out_0 = pipe.run(src, pair_k=4, s=0.8, preset="L12")
            self.assertFalse(any(out_0.station_cache_hit.values()))

            # Same-input negative control (RAM tier): unmutated re-run MUST hit cache 100% on 1..7
            out_ram_hit = pipe.run(src, pair_k=4, s=0.8, preset="L12")
            for st in range(1, 8):
                self.assertTrue(
                    out_ram_hit.station_cache_hit.get(st, False),
                    f"Negative control failed: unmutated RAM re-run missed cache at station {st}",
                )
            self.assertTrue(torch.equal(out_ram_hit.O, out_0.O))
            self.assertTrue(torch.equal(out_ram_hit.C, out_0.C))

            # Same-input negative control (Disk tier): clear RAM and verify disk stages 1..5 hit 100%
            cache.clear_memory()
            out_disk_hit = pipe.run(src, pair_k=4, s=0.8, preset="L12")
            for st in (1, 2, 3, 4, 5):
                self.assertTrue(
                    out_disk_hit.station_cache_hit.get(st, False),
                    f"Negative control failed: unmutated disk re-run missed cache at station {st}",
                )
            self.assertTrue(torch.equal(out_disk_hit.O, out_0.O))

            # --- Mutation 1: mutate ONLY `stored_owner_map(pair_k - 2)` (frame 2) ---
            src_om = copy.deepcopy(src)
            src_om.set_stored_owner_map(2, om2_stationary)
            out_truth_om = pipe_uncached.run(src_om, pair_k=4, s=0.8, preset="L12")
            # Non-vacuity check: true uncached output genuinely changes when stored_owner_map(2) changes!
            self.assertFalse(
                torch.equal(out_truth_om.O, out_0.O),
                "Fixture bug: true uncached output did not change when stored_owner_map(pair_k - 2) changed!",
            )

            fps_om = fingerprint_source_inputs(src_om, pair_k=4, step=1, switches=self.l12_sw)
            for st in range(3, 8):
                self.assertNotEqual(
                    fps_om[st],
                    fps_0[st],
                    f"fingerprint_source_inputs[{st}] ignored stored_owner_map(pair_k - 2) mutation!",
                )

            out_cached_om = pipe.run(src_om, pair_k=4, s=0.8, preset="L12")
            self.assertFalse(
                out_cached_om.station_cache_hit.get(3, True),
                "Station 3 falsely hit cache after stored_owner_map(pair_k - 2) was mutated!",
            )
            self.assertFalse(
                torch.equal(out_cached_om.O, out_0.O),
                "DejudderPipeline returned STALE cached O after stored_owner_map(pair_k - 2) mutation!",
            )
            self.assertTrue(torch.equal(out_cached_om.O, out_truth_om.O))
            self.assertTrue(torch.equal(out_cached_om.C, out_truth_om.C))

            # --- Mutation 2: mutate ONLY `base.frame(pair_k - 2)` (frame 2) on fresh primed cache ---
            cache_fr = StageCache(self.registry, cache_dir=os.path.join(tmp_dir, "fr_cache"), enable_disk=True)
            pipe_fr = DejudderPipeline(registry=self.registry, cache=cache_fr, device=CPU)
            src_fr = copy.deepcopy(src)
            out_fr_0 = pipe_fr.run(src_fr, pair_k=4, s=0.8, preset="L12")
            self.assertTrue(torch.equal(out_fr_0.O, out_0.O))

            src_fr.set_frame(2, mut_Y2, mut_UV2)
            out_truth_fr = pipe_uncached.run(src_fr, pair_k=4, s=0.8, preset="L12")
            self.assertFalse(
                torch.equal(out_truth_fr.O, out_fr_0.O),
                "Fixture bug: true uncached output did not change when base.frame(pair_k - 2) changed!",
            )

            fps_fr = fingerprint_source_inputs(src_fr, pair_k=4, step=1, switches=self.l12_sw)
            for st in range(2, 8):
                self.assertNotEqual(
                    fps_fr[st],
                    fps_0[st],
                    f"fingerprint_source_inputs[{st}] ignored base.frame(pair_k - 2) mutation!",
                )

            out_cached_fr = pipe_fr.run(src_fr, pair_k=4, s=0.8, preset="L12")
            self.assertFalse(
                out_cached_fr.station_cache_hit.get(2, True),
                "Station 2 falsely hit cache after base.frame(pair_k - 2) was mutated!",
            )
            self.assertFalse(
                out_cached_fr.station_cache_hit.get(3, True),
                "Station 3 falsely hit cache after base.frame(pair_k - 2) was mutated!",
            )
            self.assertFalse(
                torch.equal(out_cached_fr.O, out_fr_0.O),
                "DejudderPipeline returned STALE cached O after base.frame(pair_k - 2) mutation!",
            )
            self.assertTrue(torch.equal(out_cached_fr.O, out_truth_fr.O))
            self.assertTrue(torch.equal(out_cached_fr.C, out_truth_fr.C))

    # ------------------------------------------------------------------
    # [P0-1b] Non-mirrored s=0.2 (pair_k=3, lo=0, hi=6): transitive pair_k - 2 / - 3 / - 4
    # ------------------------------------------------------------------
    def test_02_p0_1_stage_cache_non_mirrored_s02_transitive_stencil_invalidation(self) -> None:
        """[P0-1] Non-mirrored s=0.2 (pair_k=3, lo=0, hi=6) with NO stored owner maps:
        on-the-fly owner map computation reaches `pair_k - 2` (frame 1) and transitively
        `pair_k - 3` (frame 0) / `pair_k - 4` via `_get_pre` and neighbor owner maps.
        Mutating `base.frame(pair_k - 2)` or `base.frame(pair_k - 3)` MUST invalidate both
        `fingerprint_source_inputs` and `DejudderPipeline.run` instead of serving stale `(O, C)`.
        """
        with tempfile.TemporaryDirectory() as tmp_dir:
            src_base, mut_f1, mut_f0 = _build_non_mirrored_s02_on_the_fly_fixture()
            pipe_uncached = DejudderPipeline(registry=self.registry, cache=None, device=CPU)

            cache = StageCache(self.registry, cache_dir=tmp_dir, enable_disk=True)
            pipe = DejudderPipeline(registry=self.registry, cache=cache, device=CPU)

            fps_0 = fingerprint_source_inputs(src_base, pair_k=3, step=1, switches=self.l12_sw)
            out_0 = pipe.run(src_base, pair_k=3, s=0.2, preset="L12")

            # Same-input negative control: unmutated re-run hits cache 100%
            out_hit = pipe.run(src_base, pair_k=3, s=0.2, preset="L12")
            self.assertTrue(all(out_hit.station_cache_hit.get(st, False) for st in range(1, 8)))
            self.assertTrue(torch.equal(out_hit.O, out_0.O))

            # --- Case A: Mutate `base.frame(pair_k - 2)` (frame 1) ---
            src_m2 = copy.deepcopy(src_base)
            src_m2.set_frame(1, mut_f1[0], mut_f1[1])
            out_truth_m2 = pipe_uncached.run(src_m2, pair_k=3, s=0.2, preset="L12")
            self.assertFalse(
                torch.equal(out_truth_m2.O, out_0.O),
                "Fixture bug: true uncached output did not change when base.frame(pair_k - 2) changed!",
            )

            fps_m2 = fingerprint_source_inputs(src_m2, pair_k=3, step=1, switches=self.l12_sw)
            for st in range(2, 8):
                self.assertNotEqual(
                    fps_m2[st],
                    fps_0[st],
                    f"Non-mirrored fingerprint_source_inputs[{st}] ignored base.frame(pair_k - 2)!",
                )
            out_cached_m2 = pipe.run(src_m2, pair_k=3, s=0.2, preset="L12")
            self.assertFalse(
                out_cached_m2.station_cache_hit.get(3, True),
                "Station 3 falsely hit cache after non-mirrored base.frame(pair_k - 2) mutation!",
            )
            self.assertTrue(
                torch.equal(out_cached_m2.O, out_truth_m2.O),
                "Non-mirrored DejudderPipeline served STALE cached O after base.frame(pair_k - 2) mutation!",
            )
            self.assertTrue(torch.equal(out_cached_m2.C, out_truth_m2.C))

            # --- Case B: Mutate `base.frame(pair_k - 3)` (frame 0 ONLY!) ---
            src_m3 = copy.deepcopy(src_base)
            src_m3.set_frame(0, mut_f0[0], mut_f0[1])
            out_truth_m3 = pipe_uncached.run(src_m3, pair_k=3, s=0.2, preset="L12")
            self.assertFalse(
                torch.equal(out_truth_m3.O, out_0.O),
                "Fixture bug: true uncached output did not change when base.frame(pair_k - 3) changed!",
            )

            fps_m3 = fingerprint_source_inputs(src_m3, pair_k=3, step=1, switches=self.l12_sw)
            for st in range(3, 8):
                self.assertNotEqual(
                    fps_m3[st],
                    fps_0[st],
                    f"Non-mirrored fingerprint_source_inputs[{st}] ignored transitive base.frame(pair_k - 3)!",
                )
            out_cached_m3 = pipe.run(src_m3, pair_k=3, s=0.2, preset="L12")
            self.assertFalse(
                out_cached_m3.station_cache_hit.get(3, True),
                "Station 3 falsely hit cache after transitive base.frame(pair_k - 3) mutation!",
            )
            self.assertTrue(
                torch.equal(out_cached_m3.O, out_truth_m3.O),
                "Non-mirrored DejudderPipeline served STALE cached O after transitive base.frame(pair_k - 3) mutation!",
            )
            self.assertTrue(torch.equal(out_cached_m3.C, out_truth_m3.C))

            # --- Case C: Transitive `pair_k - 4` (frame 0 when pair_k=4, lo=0, hi=6, no stored owner maps) ---
            # `_get_pre(2)` -> `_build_owner_map_for_frame(2)` -> `do_o["carry"]` -> `nb(1)` -> `_frame_raw(0)`!
            fps_k4_0 = fingerprint_source_inputs(src_base, pair_k=4, step=1, switches=self.l12_sw)
            fps_k4_m4 = fingerprint_source_inputs(src_m3, pair_k=4, step=1, switches=self.l12_sw)
            for st in range(3, 8):
                self.assertNotEqual(
                    fps_k4_m4[st],
                    fps_k4_0[st],
                    f"fingerprint_source_inputs[{st}] (pair_k=4, no stored owner maps) ignored transitive pair_k - 4 (frame 0)!",
                )

    # ------------------------------------------------------------------
    # [P0-1c] `datasets.py` in `SHARED_CODE_FILES` invalidates Stations 1..7
    # ------------------------------------------------------------------
    def test_03_p0_1_datasets_py_in_shared_code_files_invalidates_all_stations_1_to_7(self) -> None:
        """[P0-1] Copying shared code files (including `datasets.py`) into a temporary `code_root`
        and appending a comment to `datasets.py` MUST change `StageCache.code_hash_up_to_station`
        for ALL stations 1..7.
        """
        src_root = Path(DJ_BASE_ROOT)
        with tempfile.TemporaryDirectory() as tmp_dir:
            tmp_code = Path(tmp_dir) / "code_root"
            (tmp_code / "stations").mkdir(parents=True, exist_ok=True)
            for f in src_root.glob("*.py"):
                shutil.copy2(f, tmp_code / f.name)
            shutil.copy2(src_root / "settings.json", tmp_code / "settings.json")
            for f in (src_root / "stations").glob("*.py"):
                shutil.copy2(f, tmp_code / "stations" / f.name)

            cache_before = StageCache(self.registry, enable_disk=False, code_root=str(tmp_code))
            hashes_before = {
                st: cache_before.code_hash_up_to_station(st, self.l12_sw) for st in range(1, 8)
            }

            # Same-input negative control: unmodified code_root yields identical hashes across 1..7
            cache_same = StageCache(self.registry, enable_disk=False, code_root=str(tmp_code))
            for st in range(1, 8):
                self.assertEqual(
                    cache_same.code_hash_up_to_station(st, self.l12_sw),
                    hashes_before[st],
                    f"Negative control failed: unmodified code_root changed hash at station {st}",
                )

            # Mutate ONLY `datasets.py` inside tmp_code
            datasets_copy = tmp_code / "datasets.py"
            with open(datasets_copy, "a", encoding="utf-8") as fh:
                fh.write("\n# redteam datasets.py code-hash invalidation probe\n")

            cache_after = StageCache(self.registry, enable_disk=False, code_root=str(tmp_code))
            for st in range(1, 8):
                h_after = cache_after.code_hash_up_to_station(st, self.l12_sw)
                self.assertNotEqual(
                    h_after,
                    hashes_before[st],
                    f"StageCache.code_hash_up_to_station({st}) did NOT change when datasets.py changed!",
                )

    # ------------------------------------------------------------------
    # [P1-2] FilmPlaceSource.input_files_for_stage + >512 KiB multi-slice .yuv head/mid/tail
    # ------------------------------------------------------------------
    def test_04_p1_2_film_place_source_large_yuv_multi_slice_head_mid_tail_invalidation(self) -> None:
        """[P1-2] Construct a temporary >512 KiB/frame `.yuv` (640x480 10-bit = 921,600 B/frame > 3*65536)
        backed by the REAL `FilmPlaceSource.input_files_for_stage` method and verify mutating bytes inside
        the head, exact middle, AND tail probe windows of a frame slice (including `pair_k - 2`!)
        invalidates `fingerprint_source_inputs` across Stations 2..7 (even when file size & mtime are unchanged).
        """
        w, h, bits = 640, 480, 10
        n_samp = w * h * 3 // 2
        b_per = 2
        frame_nbytes = n_samp * b_per  # 921,600 bytes (> 512 KiB and > 3 * 65536)
        self.assertGreater(frame_nbytes, 512 * 1024)
        self.assertGreater(frame_nbytes, 3 * 65536)

        n_stored_frames = 8  # frames 0..6 active (lo=0, hi=6), frame 7 unused out-of-range control
        with tempfile.TemporaryDirectory() as tmp_dir:
            tmp_path = Path(tmp_dir)
            yuv_path = tmp_path / "O99.yuv"
            of_fields = tmp_path / "own_film" / "fields"
            maps_pl = tmp_path / "local_maps" / "pl"
            soft_maps_pl = tmp_path / "soft_maps" / "pl"
            of_fields.mkdir(parents=True)
            maps_pl.mkdir(parents=True)
            soft_maps_pl.mkdir(parents=True)

            # Write deterministic distinct bytes across all 8 stored frames (~7.03 MiB total)
            rng = np.random.default_rng(20261230)
            raw_buf = rng.integers(0, 256, size=n_stored_frames * frame_nbytes, dtype=np.uint8)
            yuv_path.write_bytes(raw_buf.tobytes())

            for p_idx in range(6):
                np.savez(
                    of_fields / f"O99_1_{p_idx}.npz",
                    fwd=np.zeros((135, 240, 3), dtype=np.float16),
                    bwd=np.zeros((135, 240, 3), dtype=np.float16),
                )
            for fi in range(7):
                # Make stored owner map files > 512 KiB (655,360 B > 3 * 65536) so large-file head/mid/tail
                # hashing is also exercised on auxiliary `.pt` files returned in `files`!
                pt_buf = rng.integers(0, 256, size=655360, dtype=np.uint8)
                (maps_pl / f"O99_1_{fi}.pt").write_bytes(pt_buf.tobytes())

            # Instantiate lightweight real FilmPlaceSource bound to its REAL input_files_for_stage method
            src = object.__new__(FilmPlaceSource)
            src.name = "O99"
            src.mode = 1
            src.source_id = "place_O99_m1"
            src.w = w
            src.h = h
            src.bits = bits
            src.file_path = str(yuv_path)
            src.hdr = False
            src.ix = [0, 1, 2, 3, 4, 5, 6]
            src.lo = 0
            src.hi = 6
            src.crop = None
            src.manifest = {
                "paths": {
                    "own_film_dir": str(tmp_path / "own_film"),
                    "local_maps_dir": str(tmp_path / "local_maps"),
                    "soft_owner_maps_dir": str(tmp_path / "soft_maps"),
                }
            }

            st_orig = os.stat(yuv_path)
            fps_base = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)

            # Same-input negative control 1: deterministic repeat
            fps_repeat = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
            self.assertEqual(fps_repeat, fps_base)

            def _flip_bytes_preserving_stat(byte_offset: int, length: int = 16) -> None:
                with open(yuv_path, "r+b") as fh:
                    fh.seek(byte_offset)
                    orig_chunk = fh.read(length)
                    fh.seek(byte_offset)
                    fh.write(bytes(b ^ 0xFF for b in orig_chunk))
                    fh.flush()
                os.utime(yuv_path, ns=(st_orig.st_atime_ns, st_orig.st_mtime_ns))

            # Negative control 2: mutating unused trailing frame 7 (outside lo..hi) with preserved stat
            # MUST NOT alter the fingerprint of pair_k=4!
            unused_off = 7 * frame_nbytes + frame_nbytes // 2
            _flip_bytes_preserving_stat(unused_off)
            fps_unused = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
            _flip_bytes_preserving_stat(unused_off)  # restore
            self.assertEqual(
                fps_unused,
                fps_base,
                "Negative control failed: mutating unreferenced frame 7 changed pair_k=4 fingerprint!",
            )

            # Positive probes across BOTH `pair_k` (frame 4) AND `pair_k - 2` (frame 2), testing
            # head, exact middle, AND tail probe windows of each 921,600-byte slice!
            probe_offsets = {
                "head": 1024,
                "exact_middle": frame_nbytes // 2,
                "tail": frame_nbytes - 1024,
            }
            for target_fi in (4, 2):  # 4 = pair_k, 2 = pair_k - 2
                slice_start = target_fi * frame_nbytes
                for window_name, rel_off in probe_offsets.items():
                    with self.subTest(frame_idx=target_fi, window=window_name):
                        abs_off = slice_start + rel_off
                        _flip_bytes_preserving_stat(abs_off)
                        try:
                            fps_mut = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
                            self.assertEqual(fps_mut[1], fps_base[1])
                            for st in range(2, 8):
                                self.assertNotEqual(
                                    fps_mut[st],
                                    fps_base[st],
                                    f"Station {st} fingerprint missed .yuv {window_name} mutation in frame {target_fi}!",
                                )
                        finally:
                            _flip_bytes_preserving_stat(abs_off)

            # Also verify `pair_k - 2` (pair 2 .npz and frame 2 .pt) auxiliary file mutations invalidate!
            npz_k_minus_2 = of_fields / "O99_1_2.npz"
            orig_npz = npz_k_minus_2.read_bytes()
            try:
                np.savez(
                    npz_k_minus_2,
                    fwd=np.ones((135, 240, 3), dtype=np.float16),
                    bwd=np.full((135, 240, 3), -1.0, dtype=np.float16),
                )
                fps_npz = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
                for st in range(2, 8):
                    self.assertNotEqual(
                        fps_npz[st],
                        fps_base[st],
                        f"Station {st} fingerprint ignored own_film pair_k - 2 (.npz) mutation!",
                    )
            finally:
                npz_k_minus_2.write_bytes(orig_npz)

            om_k_minus_2 = maps_pl / "O99_1_2.pt"
            orig_om = om_k_minus_2.read_bytes()
            try:
                om_k_minus_2.write_bytes(b"owner_map_MUTATED_frame_2_payload")
                fps_om = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
                for st in range(3, 8):
                    self.assertNotEqual(
                        fps_om[st],
                        fps_base[st],
                        f"Station {st} fingerprint ignored stored_owner_map pair_k - 2 (.pt) mutation!",
                    )
            finally:
                om_k_minus_2.write_bytes(orig_om)

            # Also verify exact_middle byte mutation inside >512 KiB auxiliary .pt file (pair_k=4) with preserved stat!
            om_k = maps_pl / "O99_1_4.pt"
            st_om_k = os.stat(om_k)
            mid_pt_off = 655360 // 2
            with open(om_k, "r+b") as fh:
                fh.seek(mid_pt_off)
                orig_mid = fh.read(16)
                fh.seek(mid_pt_off)
                fh.write(bytes(b ^ 0xFF for b in orig_mid))
                fh.flush()
            os.utime(om_k, ns=(st_om_k.st_atime_ns, st_om_k.st_mtime_ns))
            try:
                fps_om_mid = fingerprint_source_inputs(src, pair_k=4, step=1, switches=self.l12_sw)
                for st in range(3, 8):
                    self.assertNotEqual(
                        fps_om_mid[st],
                        fps_base[st],
                        f"Station {st} fingerprint missed exact_middle mutation in >512 KiB .pt file!",
                    )
            finally:
                with open(om_k, "r+b") as fh:
                    fh.seek(mid_pt_off)
                    fh.write(orig_mid)
                    fh.flush()
                os.utime(om_k, ns=(st_om_k.st_atime_ns, st_om_k.st_mtime_ns))

    # ------------------------------------------------------------------
    # [P1-1] metrics.py:find_worst_crop with truth_bgr corner blindness + active_mask
    # ------------------------------------------------------------------
    def test_05_p1_1_find_worst_crop_with_truth_bgr_captures_corners_and_respects_active_mask(self) -> None:
        """[P1-1] With `truth_bgr` present, `find_worst_crop` MUST search the full active picture
        up to corners instead of silently blinding `my = min(96, H // 4)` / `mx = min(96, W // 4)`:
          1. Top-left corner 200-code fault in `[4:44, 4:44]` vs 1-LSB interior noise -> `x0 <= 24`,
             `y0 <= 24`, `reason == "worst: vs true"` (with interior-only negative control `old_x0 > 48`).
          2. Bottom-right active corner 200-code fault with `active_mask` excluding a black bar
             carrying a 250-code decoy -> captures bottom-right active corner and ignores the bar decoy.
        """
        H, W = 400, 640
        crop_w, crop_h = 120, 80
        truth_bgr = np.full((H, W, 3), 40, dtype=np.uint8)

        # --- Sub-case 1: Top-left corner fault [4:44, 4:44] outside my=min(96, H//4)=96 ---
        cand_tl = truth_bgr.copy()
        yy, xx = np.meshgrid(np.arange(H), np.arange(W), indexing="ij")
        # 1-LSB noise across the entire interior (with a deterministic 2-LSB peak at (220, 360) so
        # interior-only argmax deterministically selects the interior rather than tie-breaking at 0)
        interior_lsb = (((yy + xx) % 2) == 0).astype(np.uint8)
        cand_tl = np.clip(cand_tl + interior_lsb[:, :, None], 0, 255).astype(np.uint8)
        cand_tl[205:235, 345:375, :] = 42  # 2-LSB interior ripple at (y~220, x~360)
        # Stark 200-code fault strictly inside top-left [0:48, 0:48]
        cand_tl[4:44, 4:44, :] = 240

        # Same-input negative control: naive interior-only (`margin=min(96, H//4)`) search misses corner!
        my, mx = min(96, H // 4), min(96, W // 4)
        err_map = np.abs(cand_tl.astype(np.float32) - truth_bgr.astype(np.float32)).mean(axis=2)
        err_interior = np.zeros_like(err_map)
        err_interior[my : H - my, mx : W - mx] = err_map[my : H - my, mx : W - mx]
        iy_old, ix_old = np.unravel_index(int(np.argmax(err_interior)), err_interior.shape)
        old_x0 = int(np.clip(ix_old - crop_w // 2, 0, W - crop_w))
        old_y0 = int(np.clip(iy_old - crop_h // 2, 0, H - crop_h))
        self.assertGreater(old_x0, 48, "Negative control setup bug: interior-only search did not miss corner!")
        self.assertGreater(old_y0, 48)

        x0, y0, reason = find_worst_crop(
            cand_tl, truth_bgr, crop_w=crop_w, crop_h=crop_h, return_reason=True
        )
        self.assertEqual(reason, "worst: vs true")
        self.assertLessEqual(
            x0,
            24,
            f"find_worst_crop missed top-left corner fault (x0={x0}, y0={y0}); blinded by interior margin!",
        )
        self.assertLessEqual(
            y0,
            24,
            f"find_worst_crop missed top-left corner fault (x0={x0}, y0={y0}); blinded by interior margin!",
        )

        # --- Sub-case 2: Bottom-right active corner with `active_mask` excluding 40-px top/bottom bars ---
        active_mask = np.zeros((H, W), dtype=bool)
        active_mask[40:360, :] = True  # Top [0:40] & bottom [360:400] are letterbox black bars

        cand_br = truth_bgr.copy()
        cand_br = np.clip(cand_br + interior_lsb[:, :, None], 0, 255).astype(np.uint8)
        cand_br[170:200, 210:240, :] = 42  # 2-LSB interior ripple
        # Decoy 250-code diff strictly inside the EXCLUDED bottom-left black bar [364:396, 20:80]
        cand_br[364:396, 20:80, :] = 250
        # Real 200-code active fault strictly in the bottom-right active corner [316:356, 596:636]
        cand_br[316:356, 596:636, :] = 240

        # Negative control A: without active_mask, the 250-code black-bar decoy hijacks the crop to the left!
        bar_x0, bar_y0, _ = find_worst_crop(
            cand_br, truth_bgr, crop_w=crop_w, crop_h=crop_h, active_mask=None, return_reason=True
        )
        self.assertLess(bar_x0, 120, "Negative control failed: unmasked search ignored 250-code bar decoy!")

        # Negative control B: interior-only 96-px margin misses bottom-right active corner [316:356, 596:636]
        err_br = np.abs(cand_br.astype(np.float32) - truth_bgr.astype(np.float32)).mean(axis=2)
        err_br_int = np.zeros_like(err_br)
        err_br_int[my : H - my, mx : W - mx] = err_br[my : H - my, mx : W - mx]
        _, ix_br_old = np.unravel_index(int(np.argmax(err_br_int)), err_br_int.shape)
        self.assertLess(int(np.clip(ix_br_old - crop_w // 2, 0, W - crop_w)), W - crop_w - 24)

        bx0, by0, b_reason = find_worst_crop(
            cand_br,
            truth_bgr,
            crop_w=crop_w,
            crop_h=crop_h,
            active_mask=active_mask,
            return_reason=True,
        )
        self.assertEqual(b_reason, "worst: vs true")
        self.assertGreaterEqual(
            bx0,
            W - crop_w - 24,
            f"find_worst_crop missed bottom-right active corner X (bx0={bx0}, by0={by0})!",
        )
        self.assertGreaterEqual(
            by0 + crop_h,
            352,
            f"find_worst_crop missed bottom-right active corner Y (bx0={bx0}, by0={by0})!",
        )

    # ------------------------------------------------------------------
    # [P2-1] direct_shown_flow=True (F preset) corner localization & OOB valid_mask
    # ------------------------------------------------------------------
    def test_06_p2_1_direct_shown_flow_warp_and_find_worst_crop_without_truth_corner_and_oob_mask(self) -> None:
        """[P2-1] `warp_pair_bgr_for_worst_check(..., direct_shown_flow=True)` -> `find_worst_crop(..., truth_bgr=None)`
        on a moving scene with a valid top-right corner fault MUST:
          1. Mark OOB border strips False in `a_valid_mask` / `b_valid_mask` so clamped border mismatch
             on high-contrast OOB edges is NOT falsely chosen as worst error.
          2. Align `a_warped_bgr` and `b_warped_bgr` cleanly along the direct shown flow.
          3. Localize a real 200-code fault in the valid top-right corner (`< 64 px` from border,
             outside a 96-px interior margin) without falling back to center or getting corner-blinded.
        """
        H, W = 200, 320  # Full-res 400 x 640
        H4, W4 = 2 * H, 2 * W
        crop_w, crop_h = 120, 80
        vx_half, vy_half = 20.0, 16.0  # +40 full-res X, +32 full-res Y from A (t=0) to B (t=1)
        s_eff = 0.5

        # Smooth continuous analytical scene F(x4, y4) evaluated at t=0 (A), t=0.5 (shown), and t=1 (B)
        y4, x4 = torch.meshgrid(
            torch.arange(H4, dtype=torch.float32),
            torch.arange(W4, dtype=torch.float32),
            indexing="ij",
        )
        yh, xh = torch.meshgrid(
            torch.arange(H, dtype=torch.float32),
            torch.arange(W, dtype=torch.float32),
            indexing="ij",
        )

        def _scene_at(t: float) -> Tuple[torch.Tensor, torch.Tensor]:
            dx4 = t * (2.0 * vx_half)
            dy4 = t * (2.0 * vy_half)
            xs = x4 - dx4
            ys = y4 - dy4
            Y = (
                320.0
                + 160.0 * torch.sin(xs * 0.09)
                + 140.0 * torch.cos(ys * 0.08)
                + 90.0 * torch.sin((xs - ys) * 0.06)
            ).clamp(80.0, 900.0)
            xcs = xh - t * vx_half
            ycs = yh - t * vy_half
            U = (512.0 + 90.0 * torch.sin(xcs * 0.11)).clamp(160.0, 864.0)
            V = (512.0 + 90.0 * torch.cos(ycs * 0.11)).clamp(160.0, 864.0)
            return Y, torch.stack([U, V], dim=0)

        A_yu = _scene_at(0.0)
        shown_yu = _scene_at(s_eff)
        B_yu = _scene_at(1.0)

        # Inject stark high-contrast edge right at A's left border and B's right border so any failure
        # to mask OOB pixels in `a_valid_mask` / `b_valid_mask` creates >180-code border-clamp garbage
        # in the bottom-left [320:380, 0:16] and bottom-right [388:400, 624:640] OOB strips!
        A_yu = (A_yu[0].clone(), A_yu[1].clone())
        B_yu = (B_yu[0].clone(), B_yu[1].clone())
        A_yu[0][300:380, 0:4] = 930.0
        B_yu[0][384:400, 636:640] = 930.0

        motion_a_half = torch.zeros((2, H, W), dtype=torch.float32)
        motion_a_half[0] = vx_half
        motion_a_half[1] = vy_half
        motion_b_half = -motion_a_half

        a_w, a_vm, b_w, b_vm = warp_pair_bgr_for_worst_check(
            A_yu,
            B_yu,
            motion_a_half,
            motion_b_half,
            s_eff,
            direct_shown_flow=True,
        )
        self.assertIsNotNone(a_w)
        self.assertIsNotNone(b_w)
        self.assertIsNotNone(a_vm)
        self.assertIsNotNone(b_vm)
        assert a_w is not None and b_w is not None and a_vm is not None and b_vm is not None
        self.assertEqual(a_w.shape, (H4, W4, 3))
        self.assertEqual(b_w.shape, (H4, W4, 3))
        self.assertEqual(a_vm.shape, (H4, W4))
        self.assertEqual(b_vm.shape, (H4, W4))

        # OOB checks: at s_eff=0.5, A samples (x4 - 20, y4 - 16) -> x4 < 16 or y4 < 12 is OOB!
        # B samples (x4 + 20, y4 + 16) -> x4 >= W4 - 16 or y4 >= H4 - 12 is OOB!
        self.assertFalse(bool(a_vm[:10, :].any()), "a_valid_mask failed to exclude top OOB strip!")
        self.assertFalse(bool(a_vm[:, :14].any()), "a_valid_mask failed to exclude left OOB strip!")
        self.assertFalse(bool(b_vm[H4 - 10 :, :].any()), "b_valid_mask failed to exclude bottom OOB strip!")
        self.assertFalse(bool(b_vm[:, W4 - 14 :].any()), "b_valid_mask failed to exclude right OOB strip!")

        # Top-right corner [20:56, 568:608] is strictly IN-BOUNDS for BOTH A and B!
        self.assertTrue(bool(a_vm[20:56, 568:608].all()))
        self.assertTrue(bool(b_vm[20:56, 568:608].all()))

        cand_clean = yuv_to_bgr8(shown_yu[0], shown_yu[1])
        # Non-vacuity / flow-alignment check: unwarped A vs B differs hugely (>20 codes), whereas
        # direct_shown_flow-warped a_w and b_w closely match cand_clean on valid pixels (<4 codes).
        raw_a_bgr = yuv_to_bgr8(A_yu[0], A_yu[1])
        both_valid = a_vm & b_vm
        unwarped_diff = float(np.abs(raw_a_bgr.astype(np.float32) - cand_clean.astype(np.float32))[both_valid].mean())
        warped_diff = float(np.abs(a_w.astype(np.float32) - cand_clean.astype(np.float32))[both_valid].mean())
        self.assertGreater(unwarped_diff, 18.0)
        self.assertLess(warped_diff, 4.0)

        # Inject 1-LSB interior noise + stark 200-code fault in valid TOP-RIGHT corner [22:54, 572:606]
        # (strictly outside 96-px interior margin: y < 54 < 96 AND x > 572 > 640 - 96 = 544!)
        cand_fault = cand_clean.copy()
        yy, xx = np.meshgrid(np.arange(H4), np.arange(W4), indexing="ij")
        cand_fault = np.clip(cand_fault + (((yy + xx) % 2) == 0)[:, :, None].astype(np.uint8), 0, 255).astype(np.uint8)
        cand_fault[22:54, 572:606, :] = np.where(
            cand_fault[22:54, 572:606, :] > 127,
            np.uint8(5),
            np.uint8(250),
        )

        # Negative control: if valid masks are omitted (`a_valid_mask=None, b_valid_mask=None`),
        # confirm the OOB border-clamp strip in `a_w` has a massive artificial error (>100 codes)
        oob_strip_err = float(np.abs(a_w[310:370, 0:12].astype(np.float32) - cand_fault[310:370, 0:12].astype(np.float32)).mean())
        self.assertGreater(oob_strip_err, 80.0)

        x0, y0, reason = find_worst_crop(
            cand_fault,
            None,
            crop_w=crop_w,
            crop_h=crop_h,
            a_warped_bgr=a_w,
            b_warped_bgr=b_w,
            a_valid_mask=a_vm,
            b_valid_mask=b_vm,
            return_reason=True,
        )
        self.assertNotIn("centre", reason.lower())
        self.assertNotIn("center", reason.lower())
        self.assertGreaterEqual(
            x0,
            W4 - crop_w - 32,
            f"find_worst_crop(truth_bgr=None, direct_shown_flow=True) missed top-right corner X (x0={x0}, y0={y0}, reason={reason})!",
        )
        self.assertLessEqual(
            y0,
            32,
            f"find_worst_crop(truth_bgr=None, direct_shown_flow=True) missed top-right corner Y (x0={x0}, y0={y0}, reason={reason})!",
        )


if __name__ == "__main__":
    unittest.main()
