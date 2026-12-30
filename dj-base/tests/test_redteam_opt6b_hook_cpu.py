"""Cross-Model Independent Adversarial Red-Team CPU Suite for `stations/opt6b_hook.py`.

Strictly blind: written solely against the public API contract (`opt6b_hook_contract.md`),
frozen framework contracts (`contracts.py`, `settings.json`, `ops.py`), and upstream specs
(`2026-12-29_claude-answer-option-6.md`, `2026-12-29_claude-audit-common-base.md`,
`AUDIT-COMMON-BASE.md`, `LITERATURE-MOTION.md`, `CLAUDE-CHANGES.md`).

Pure CPU only (zero GPU / CUDA). Every protection test carries an in-test negative control
proving the hazard is real and the assertion is non-vacuous.
"""
from __future__ import annotations

import copy
import json
import os
import sys
import unittest
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple
from unittest.mock import patch

# Enforce pure CPU BEFORE importing torch.
os.environ["CUDA_VISIBLE_DEVICES"] = "-1"

DJ_BASE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if DJ_BASE_ROOT not in sys.path:
    sys.path.insert(0, DJ_BASE_ROOT)

import torch

import ops
from contracts import (
    BackgroundOutput,
    FrameCutState,
    FrameThingMotion,
    MotionInOutput,
    ThingsOrderOutput,
    TimeOutput,
)
from stations.opt6b_hook import (
    register,
    register_station4,
    run_station6_fold,
    station3_opt6b_hook,
    station3_opt6f_hook,
    station3_opt6n_hook,
    station4_bend_smooth_hook,
    station4_opt6b_hook,
    station4_opt6n_hook,
)
import stations.pipeline as pipe_mod
from stations.pipeline import DejudderPipeline

CPU = torch.device("cpu")
SETTINGS_PATH = Path(DJ_BASE_ROOT) / "settings.json"


# ==============================================================================
# Deterministic Synthetic Scene & Contract Helpers (Pure CPU, Zero Blur Shifts)
# ==============================================================================
def _load_l12_switches() -> Dict[str, Any]:
    data = json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
    return dict(data["presets"]["L12"]["switches"])


def _make_lettered_patch(h: int, w: int, seed: int = 101) -> Tuple[torch.Tensor, torch.Tensor]:
    """High-contrast letter/bar glyph texture at full-res (2h, 2w) and half-res chroma (2, h, w).

    Every 1-px offset produces large SAD mismatch, eliminating flat-region aliasing.
    """
    gen = torch.Generator(device="cpu").manual_seed(seed)
    yh, xh = torch.meshgrid(
        torch.arange(2 * h, dtype=torch.float32),
        torch.arange(2 * w, dtype=torch.float32),
        indexing="ij",
    )
    # Deterministic multi-frequency bars + glyph-like asymmetric blocks
    stripe = (((yh.long() // 3) + (xh.long() // 5)) % 2).float()
    diag = (((yh.long() - 2 * xh.long()) % 7) < 3).float()
    noise = torch.randint(0, 2, (2 * h, 2 * w), generator=gen).float()
    Y = 160.0 + 420.0 * stripe + 180.0 * diag + 60.0 * noise
    Y = Y.clamp(64.0, 940.0)
    # Distinct warm chroma inside legal 10-bit studio range
    yc, xc = torch.meshgrid(
        torch.arange(h, dtype=torch.float32),
        torch.arange(w, dtype=torch.float32),
        indexing="ij",
    )
    U = (420.0 + 40.0 * torch.sin(xc * 0.7 + yc * 0.4)).clamp(128.0, 896.0)
    V = (610.0 + 40.0 * torch.cos(xc * 0.5 - yc * 0.6)).clamp(128.0, 896.0)
    return Y, torch.stack([U, V], dim=0)


def _make_textured_bg(H: int, W: int, seed: int = 7, base_luma: float = 280.0) -> Tuple[torch.Tensor, torch.Tensor]:
    """Distinct textured stationary background (2H, 2W) luma + (2, H, W) chroma."""
    gen = torch.Generator(device="cpu").manual_seed(seed)
    y4, x4 = torch.meshgrid(
        torch.arange(2 * H, dtype=torch.float32),
        torch.arange(2 * W, dtype=torch.float32),
        indexing="ij",
    )
    wave = (
        45.0 * torch.sin(x4 * 0.27 + 0.3)
        + 40.0 * torch.cos(y4 * 0.31 - 0.5)
        + 30.0 * torch.sin((x4 + y4) * 0.19)
    )
    grain = (torch.rand((2 * H, 2 * W), generator=gen) - 0.5) * 40.0
    Y = (base_luma + wave + grain).clamp(64.0, 940.0)
    yh, xh = torch.meshgrid(
        torch.arange(H, dtype=torch.float32),
        torch.arange(W, dtype=torch.float32),
        indexing="ij",
    )
    U = (530.0 + 18.0 * torch.sin(xh * 0.23)).clamp(128.0, 896.0)
    V = (470.0 + 18.0 * torch.cos(yh * 0.29)).clamp(128.0, 896.0)
    return Y, torch.stack([U, V], dim=0)


def _paste_exact(
    dst_Y: torch.Tensor,
    dst_UV: torch.Tensor,
    src_Y: torch.Tensor,
    src_UV: torch.Tensor,
    y0: int,
    x0: int,
) -> None:
    """Paste half-res-aligned patch (y0, x0 in half-px) cleanly clipped to frame bounds."""
    H, W = dst_UV.shape[-2:]
    ph, pw = src_UV.shape[-2:]
    sy0 = max(0, -y0)
    sx0 = max(0, -x0)
    sy1 = min(ph, H - y0)
    sx1 = min(pw, W - x0)
    if sy1 <= sy0 or sx1 <= sx0:
        return
    dy0, dx0 = y0 + sy0, x0 + sx0
    dy1, dx1 = y0 + sy1, x0 + sx1
    dst_UV[:, dy0:dy1, dx0:dx1] = src_UV[:, sy0:sy1, sx0:sx1]
    dst_Y[2 * dy0 : 2 * dy1, 2 * dx0 : 2 * dx1] = src_Y[2 * sy0 : 2 * sy1, 2 * sx0 : 2 * sx1]


def _pack_frame(Y: torch.Tensor, UV: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    return (Y.clone(), UV.clone(), ops.half_frame(Y, UV))


class SyntheticSource:
    """Minimal FrameSource implementing contracts.FrameSource strictly on CPU."""

    def __init__(
        self,
        frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]],
        raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
        trust_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]] = None,
        cam_pairs: Optional[Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]] = None,
        source_id: str = "redteam_opt6b",
        owner_maps: Optional[Dict[int, Dict[str, Any]]] = None,
    ) -> None:
        self.frames = frames
        self.raw_pairs = raw_pairs
        self.trust_pairs = trust_pairs or {}
        self.cam_pairs = cam_pairs or {}
        self.owner_maps = owner_maps
        self.lo = min(frames.keys())
        self.hi = max(frames.keys())
        self.source_id = source_id

    def frame(self, i: int) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        Y, UV, I = self.frames[i]
        return (Y.clone(), UV.clone(), I.clone())

    def raw_motion(self, k: int, opt4_unsure_no_vote: bool = False) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        pair = self.raw_pairs.get(k)
        if pair is None:
            return None
        return (pair[0].clone(), pair[1].clone())

    def matcher_trust(self, k: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        pair = self.trust_pairs.get(k)
        if pair is None:
            return None
        return (pair[0].clone(), pair[1].clone())

    def camera_pair(
        self, k: int, hc: int, wc: int, device: torch.device
    ) -> Optional[Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]]:
        pair = self.cam_pairs.get(k)
        if pair is None:
            return None
        a = None if pair[0] is None else pair[0].to(device).clone()
        b = None if pair[1] is None else pair[1].to(device).clone()
        return (a, b)

    def stored_owner_map(
        self, i: int, opt4_active: bool = False, opt4_scale: float = 1.0
    ) -> Optional[Dict[str, Any]]:
        if self.owner_maps is None or i not in self.owner_maps:
            return None
        om = self.owner_maps[i]
        return {k: (v.clone() if torch.is_tensor(v) else v) for k, v in om.items()}

    def stored_repaired_motion(self, k: int) -> Optional[Dict[str, Any]]:
        return None

    def stored_thing_labels(self, i: int) -> Optional[torch.Tensor]:
        return None


def _zero_cam_pairs(lo: int, hi: int, HC: int, WC: int) -> Dict[int, Tuple[torch.Tensor, torch.Tensor]]:
    z = torch.zeros(2, HC, WC, dtype=torch.float32, device=CPU)
    return {k: (z.clone(), z.clone()) for k in range(lo, hi)}


def _build_FG_from_half_vel(
    vel_fwd_by_frame: Dict[int, torch.Tensor],
    vel_bwd_by_frame: Dict[int, torch.Tensor],
    lo: int,
    hi: int,
    sad_val: float = 1.0,
) -> Tuple[Dict[int, Tuple[torch.Tensor, torch.Tensor]], Dict[int, Tuple[torch.Tensor, torch.Tensor]]]:
    """Subsample half-res (2, H, W) velocities to 4x4 cell motion (3, HC, WC) and high trust."""
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    for k in range(lo, hi):
        vf = vel_fwd_by_frame[k][:, 2::4, 2::4]
        vg = vel_bwd_by_frame[k + 1][:, 2::4, 2::4]
        hc, wc = vf.shape[-2:]
        F = torch.cat([vf, torch.full((1, hc, wc), sad_val, dtype=torch.float32)], dim=0)
        G = torch.cat([vg, torch.full((1, hc, wc), sad_val, dtype=torch.float32)], dim=0)
        raw_pairs[k] = (F, G)
        tf = torch.ones((hc, wc), dtype=torch.float32)
        tg = torch.ones((hc, wc), dtype=torch.float32)
        trust_pairs[k] = (tf, tg)
    return raw_pairs, trust_pairs


_OWNER_STAGE_CACHE: Dict[Any, Dict[int, Dict[str, Any]]] = {}


def _serialize_owner_map(P: ops.OwnerData) -> Dict[str, Any]:
    """Serialize an OwnerData object to the exact stored_owner_map dict schema."""
    H, W = P.va.shape[-2:]
    S4 = getattr(P, "S4", None)
    if S4 is None:
        S4 = ops.u2(torch.arange(H * W, dtype=torch.int64, device=P.va.device).reshape(H, W))
    return dict(
        va=P.va.detach().clone(),
        vb=P.vb.detach().clone(),
        trust=P.trust.detach().clone(),
        S4=S4.detach().clone(),
        D=P.D.detach().clone(),
        a=P.a.detach().clone(),
        b=P.b.detach().clone(),
        n=int(P.n),
        ej=P.ej.detach().clone(),
        ek=P.ek.detach().clone(),
        s=float(P.s),
        q=None if P.q is None else P.q.detach().clone(),
        wa=None if P.wa is None else P.wa.detach().clone(),
        wb=None if P.wb is None else P.wb.detach().clone(),
        bad4=None,
    )


def _clone_owner_maps(owner_maps: Dict[int, Dict[str, Any]]) -> Dict[int, Dict[str, Any]]:
    return {
        i: {k: (v.clone() if torch.is_tensor(v) else v) for k, v in om.items()}
        for i, om in owner_maps.items()
    }


def _make_e2e_source_from_cuts(
    src: SyntheticSource,
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    source_id: str,
) -> SyntheticSource:
    """Attach serialized OwnerData maps from cuts to a SyntheticSource for fast E2E pipeline runs."""
    owner_maps: Dict[int, Dict[str, Any]] = {}
    for i, c in cuts_r0.items():
        owner_maps[i] = _serialize_owner_map(c.owner_map)
    for i, c in cuts_final.items():
        owner_maps[i] = _serialize_owner_map(c.owner_map)
    return SyntheticSource(
        frames=src.frames,
        raw_pairs=src.raw_pairs,
        trust_pairs=src.trust_pairs,
        cam_pairs=src.cam_pairs,
        source_id=source_id,
        owner_maps=owner_maps,
    )


def _mirror_source_and_cuts(
    src: SyntheticSource,
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    k: int,
    source_id: str,
) -> Tuple[SyntheticSource, Dict[int, Dict[str, Any]]]:
    """Time-reverse a 4-frame synthetic sequence (0..3) so that `s=0.75` (MirroredSource)
    presents the exact same effective base frame `eff_k` and forward motion as `s=0.25`.
    """
    frames_m = {2 * k + 1 - i: src.frames[i] for i in src.frames}
    raw_m = {
        2 * k - p: (src.raw_pairs[p][1].clone(), src.raw_pairs[p][0].clone())
        for p in src.raw_pairs
        if (2 * k - p) >= 0 and (2 * k - p) + 1 <= max(frames_m.keys())
    }
    trust_m = {
        2 * k - p: (src.trust_pairs[p][1].clone(), src.trust_pairs[p][0].clone())
        for p in src.trust_pairs
        if (2 * k - p) >= 0 and (2 * k - p) + 1 <= max(frames_m.keys())
    }
    cam_m = {
        2 * k - p: (
            None if src.cam_pairs[p][1] is None else src.cam_pairs[p][1].clone(),
            None if src.cam_pairs[p][0] is None else src.cam_pairs[p][0].clone(),
        )
        for p in src.cam_pairs
        if (2 * k - p) >= 0 and (2 * k - p) + 1 <= max(frames_m.keys())
    }
    # Flip stored owner maps to original time order so MirroredSource + flip_owner restores eff order!
    owner_maps: Dict[int, Dict[str, Any]] = {}
    all_cuts = dict(cuts_r0)
    all_cuts.update(cuts_final)
    for eff_i, c in all_cuts.items():
        orig_i = 2 * k + 1 - eff_i
        if orig_i in frames_m:
            om = _serialize_owner_map(c.owner_map)
            om["va"], om["vb"] = om["vb"], om["va"]
            om["a"], om["b"] = om["b"], om["a"]
            om["ej"], om["ek"] = om["ek"], om["ej"]
            om["wa"], om["wb"] = om["wb"], om["wa"]
            owner_maps[orig_i] = om
    return (
        SyntheticSource(
            frames=frames_m,
            raw_pairs=raw_m,
            trust_pairs=trust_m,
            cam_pairs=cam_m,
            source_id=source_id,
            owner_maps=owner_maps,
        ),
        owner_maps,
    )


def _run_pipeline_capture_s3(
    pipe: DejudderPipeline,
    source: SyntheticSource,
    pair_k: int,
    s: float,
    preset: str = "L12",
    overrides: Optional[Dict[str, Any]] = None,
) -> Tuple[Any, ThingsOrderOutput]:
    """Run real DejudderPipeline.run (Stations 1..7) while spying on Station 3's exact return."""
    captured: List[ThingsOrderOutput] = []
    real_s3 = pipe_mod.run_station3_things_order

    def _spy_s3(*args: Any, **kwargs: Any) -> ThingsOrderOutput:
        res = real_s3(*args, **kwargs)
        captured.append(res)
        return res

    with patch.object(pipe_mod, "run_station3_things_order", side_effect=_spy_s3):
        out = pipe.run(
            source,
            pair_k=pair_k,
            s=s,
            preset=preset,
            overrides=overrides or {},
            bypass_cache_read=True,
        )
    if len(captured) != 1:
        raise AssertionError(f"Expected exactly 1 Station 3 execution, got {len(captured)}")
    return out, captured[0]


def _make_border_horse_fixture(
    speed: int = 12,
    seed: int = 199,
) -> Tuple[Dict[int, FrameCutState], Dict[int, FrameCutState], MotionInOutput, TimeOutput, SyntheticSource, ops.Grid, torch.Tensor]:
    """Moving textured grey horse exiting the right frame border (>50% projected OOB in k+1).

    Unlike a stationary white post painted into the background, the horse genuinely moves across
    a contrasting textured background so real Station 3 (_round0_cut + _apply_fix_pre_pull) keeps
    it in foreground (`fg`). Because >50% of its forward projection exits the frame border, 6n
    MUST NOT treat OOB as covered or hand it to scene.
    """
    H, W = 64, 128
    grid = ops.get_grid(H, W, CPU)
    bg_Y, bg_UV = _make_textured_bg(H, W, seed=seed, base_luma=240.0)
    horse_Y, horse_UV = _make_lettered_patch(24, 16, seed=seed + 7)
    # Grey-tinted contrasting horse body clearly distinct from textured background
    horse_Y = (horse_Y * 0.65 + 260.0).clamp(64.0, 920.0)
    horse_UV = torch.full((2, 24, 16), 512.0, dtype=torch.float32)

    ph, pw = 24, 16
    py0 = 20
    px0 = W - pw  # flush at right frame border: [112:128]
    vx = float(speed)
    ivx = int(round(vx))

    frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    vel_fwd: Dict[int, torch.Tensor] = {}
    vel_bwd: Dict[int, torch.Tensor] = {}
    for i in (0, 1, 2, 3):
        dt = i - 1
        Y, UV = bg_Y.clone(), bg_UV.clone()
        vf = torch.zeros(2, H, W, dtype=torch.float32)
        vb = torch.zeros(2, H, W, dtype=torch.float32)
        hx = px0 + dt * ivx
        _paste_exact(Y, UV, horse_Y, horse_UV, py0, hx)
        sx0, sx1 = max(0, hx), min(W, hx + pw)
        if sx1 > sx0:
            vf[:, py0 : py0 + ph, sx0:sx1] = torch.tensor([vx, 0.0], dtype=torch.float32)[:, None, None]
            vb[:, py0 : py0 + ph, sx0:sx1] = torch.tensor([-vx, 0.0], dtype=torch.float32)[:, None, None]
        frames[i] = _pack_frame(Y, UV)
        vel_fwd[i] = vf
        vel_bwd[i] = vb

    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
    source = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs, source_id="border_horse_oob")

    horse_mask = torch.zeros(H, W, dtype=torch.bool)
    horse_mask[py0 : py0 + ph, px0 : px0 + pw] = True

    zero_w = torch.zeros((2, grid.HC, grid.WC), dtype=torch.float32)
    S4 = ops.u2(torch.arange(H * W, dtype=torch.int64).reshape(H, W))
    cuts_r0: Dict[int, FrameCutState] = {}
    cuts_final: Dict[int, FrameCutState] = {}
    for i in (0, 1, 2, 3):
        va_i = vel_fwd[i].clone()
        vb_i = vel_bwd[i].clone()
        fg_i = va_i.norm(dim=0) > 1.0
        ej_i = torch.zeros((H, W), dtype=torch.float32)
        ek_i = torch.zeros((H, W), dtype=torch.float32)
        if i == 1:
            # High check-a error on the border horse so 6b/6n actively evaluates it
            ej_i[horse_mask] = 320.0
            ek_i[horse_mask] = 320.0
        a_c = va_i[:, 2::4, 2::4]
        b_c = vb_i[:, 2::4, 2::4]
        P_i = ops.OwnerData(
            va=va_i,
            vb=vb_i,
            trust=torch.full((H, W), 3.0, dtype=torch.float32),
            S4=S4.clone(),
            D=torch.zeros((1, 1, grid.HC, grid.WC), dtype=torch.float32),
            a=a_c[None].clone(),
            b=b_c[None].clone(),
            n=1,
            ej=ej_i,
            ek=ek_i,
            s=6.0,
            q=torch.ones((grid.HC, grid.WC), dtype=torch.float32),
            wa=zero_w.clone(),
            wb=zero_w.clone(),
            bad4=None,
        )
        d_s = torch.minimum(va_i.norm(dim=0), vb_i.norm(dim=0)).half()
        T_s = torch.full((H, W), float(ops.PLAIN_D0["tol"]), dtype=torch.float16)
        e_s = (torch.fmin(ej_i, ek_i) / 6.0).clamp(max=99.0).half()
        cs = FrameCutState(
            frame_idx=i,
            owner_map=P_i,
            fg=fg_i,
            fg4_pre_pull=ops.u2(fg_i),
            zone=ops.mx(fg_i, 2),
            un=torch.zeros(H, W, dtype=torch.bool),
            bar=torch.zeros(H, W, dtype=torch.bool),
            barp=0.0,
            wa=torch.zeros(2, H, W, dtype=torch.float32),
            wb=torch.zeros(2, H, W, dtype=torch.float32),
            sc=6.0,
            unk=torch.zeros(H, W, dtype=torch.bool),
            mats=(d_s, T_s, e_s, P_i.trust.half(), va_i.clone(), vb_i.clone()),
            low="",
        )
        cuts_r0[i] = cs
        if i in (1, 2):
            cuts_final[i] = cs

    motion_in = MotionInOutput(
        motion_source="raw",
        opt4_active=False,
        opt4_scale=1.0,
        opt4_hold=False,
        raw_pairs=raw_pairs,
        trust_pairs=trust_pairs,
        walls={i: (zero_w.clone(), zero_w.clone()) for i in (0, 1, 2, 3)},
        camera_status={i: "stored_cam" for i in (0, 1, 2, 3)},
    )
    time_out = TimeOutput(1, 0.25, 0.25, False, 1, None, "direct", 4.0, 24.0, (0, 1, 2, 3))
    return cuts_final, cuts_r0, motion_in, time_out, source, grid, horse_mask


def _make_fold_black_bar_pipeline_source(
    x_break: int,
    v_left: Tuple[float, float] = (16.0, 0.0),
    v_right: Tuple[float, float] = (-4.0, 0.0),
    q_break_shift: int = -4,
    bar_h: int = 8,
    source_id: str = "e2e_6f_bar",
) -> Tuple[SyntheticSource, torch.Tensor, torch.Tensor]:
    """Equal-colour scene with stationary top/bottom BT.709 black bars and fold collision."""
    H, W = 56, 64
    grid = ops.get_grid(H, W, CPU)
    ACTIVE_Y = 512.0
    BLACK_Y = 64.0
    NEUTRAL_UV = 512.0

    Y = torch.full((2 * H, 2 * W), ACTIVE_Y, dtype=torch.float32)
    UV = torch.full((2, H, W), NEUTRAL_UV, dtype=torch.float32)
    # Stationary BT.709 studio black bars top and bottom across all frames
    Y[: 2 * bar_h, :] = BLACK_Y
    Y[2 * (H - bar_h) :, :] = BLACK_Y
    bar_mask = torch.zeros(H, W, dtype=torch.bool)
    bar_mask[:bar_h, :] = True
    bar_mask[H - bar_h :, :] = True
    active_mask = ~bar_mask

    frames = {i: _pack_frame(Y, UV) for i in (0, 1, 2, 3)}
    xs = torch.arange(W, dtype=torch.float32)[None, :].expand(H, W)
    left_p = xs < float(x_break)
    left_q = xs < float(x_break + q_break_shift)

    def _step_vel(mask_l: torch.Tensor, vl: Tuple[float, float], vr: Tuple[float, float]) -> torch.Tensor:
        out = torch.zeros(2, H, W, dtype=torch.float32)
        out[0] = torch.where(mask_l, vl[0], vr[0])
        out[1] = torch.where(mask_l, vl[1], vr[1])
        out[:, bar_mask] = 0.0
        return out

    vp_a = _step_vel(left_p, v_left, v_right)
    vp_b = -vp_a
    vq_a = _step_vel(left_q, v_left, v_right)
    vq_b = -vq_a
    vel_fwd = {0: vp_a, 1: vp_a, 2: vq_a, 3: vq_a}
    vel_bwd = {0: vp_b, 1: vp_b, 2: vq_b, 3: vq_b}
    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)

    # Build stored owner maps cleanly with exact active motion, high trust, decided order q=1.0
    zero_w = torch.zeros((2, grid.HC, grid.WC), dtype=torch.float32)
    S4 = ops.u2(torch.arange(H * W, dtype=torch.int64).reshape(H, W))
    owner_maps: Dict[int, Dict[str, Any]] = {}
    for i in (0, 1, 2, 3):
        va_i = vel_fwd[i]
        vb_i = vel_bwd[i]
        a_c = va_i[:, 2::4, 2::4]
        b_c = vb_i[:, 2::4, 2::4]
        D_c = torch.zeros((1, 1, grid.HC, grid.WC), dtype=torch.float32)
        q_c = torch.ones((grid.HC, grid.WC), dtype=torch.float32)
        owner_maps[i] = dict(
            va=va_i.clone(),
            vb=vb_i.clone(),
            trust=torch.full((H, W), 4.0, dtype=torch.float32),
            S4=S4.clone(),
            D=D_c,
            a=a_c[None].clone(),
            b=b_c[None].clone(),
            n=1,
            ej=torch.zeros((H, W), dtype=torch.float32),
            ek=torch.zeros((H, W), dtype=torch.float32),
            s=6.0,
            q=q_c,
            wa=zero_w.clone(),
            wb=zero_w.clone(),
            bad4=None,
        )

    src = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs, source_id=source_id, owner_maps=owner_maps)
    return src, active_mask, bar_mask


def _build_cut_state_from_source(
    source: SyntheticSource,
    k: int,
    grid: ops.Grid,
    fg_override: Optional[torch.Tensor] = None,
    va_override: Optional[torch.Tensor] = None,
    vb_override: Optional[torch.Tensor] = None,
    cache_key: Optional[Any] = None,
) -> Tuple[Dict[int, FrameCutState], Dict[int, FrameCutState], MotionInOutput, TimeOutput]:
    """Construct faithful OwnerData / FrameCutState dicts using frozen ops.py primitives."""
    H, W, HC, WC = grid.H, grid.W, grid.HC, grid.WC
    stencil = tuple(i for i in range(max(source.lo, k - 1), min(source.hi, k + 2) + 1))
    walls: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
    cam_status: Dict[int, str] = {}
    for i in stencil:
        wa = source.camera_pair(i, HC, WC, CPU)[0] if i in source.cam_pairs else None
        wb = source.camera_pair(i - 1, HC, WC, CPU)[1] if (i - 1) in source.cam_pairs else None
        walls[i] = (wa, wb)
        cam_status[i] = "stored_cam" if (wa is not None or wb is not None) else "none"

    time_out = TimeOutput(
        pair_k=k,
        s_requested=0.5,
        s_eff=0.5,
        mirrored=False,
        base_frame_idx=k,
        passthrough_frame_idx=None,
        clock_state="direct",
        tolerance_ms=4.0,
        film_hz=24.0,
        stencil_indices=stencil,
    )
    motion_in = MotionInOutput(
        motion_source="raw",
        opt4_active=False,
        opt4_scale=1.0,
        opt4_hold=False,
        raw_pairs={p: source.raw_pairs[p] for p in source.raw_pairs if source.lo <= p < source.hi},
        trust_pairs={p: source.trust_pairs[p] for p in source.trust_pairs if source.lo <= p < source.hi},
        walls=walls,
        camera_status=cam_status,
        repaired=None,
        repaired_status="raw_only",
    )

    owners: Dict[int, ops.OwnerData] = {}
    if cache_key is not None and cache_key in _OWNER_STAGE_CACHE:
        for i in stencil:
            owners[i] = ops.owner_from_stored(_clone_owner_maps(_OWNER_STAGE_CACHE[cache_key])[i], CPU)
    else:
        for i in stencil:
            Y4, _, I = source.frame(i)
            Jn, J4 = (source.frame(i + 1)[2], source.frame(i + 1)[0]) if (i + 1) in source.frames else (None, None)
            Kp, K4 = (source.frame(i - 1)[2], source.frame(i - 1)[0]) if (i - 1) in source.frames else (None, None)
            nx = source.raw_pairs.get(i)
            pv = source.raw_pairs.get(i - 1)
            P = ops.build_owner_frame(i, I, Y4, Jn, J4, Kp, K4, nx, pv, walls[i], grid)
            owners[i] = P

        for i in stencil:
            Qn = owners.get(i + 1)
            Qp = owners.get(i - 1)
            ops.owner_order(owners[i], Qn, Qp, grid)
        for i in stencil:
            Qn = owners.get(i + 1)
            Qp = owners.get(i - 1)
            ops.owner_again(owners[i], Qn, Qp, grid)
        if cache_key is not None:
            _OWNER_STAGE_CACHE[cache_key] = {i: _serialize_owner_map(owners[i]) for i in stencil}

    def _to_cut(i: int, apply_override: bool) -> FrameCutState:
        P = owners[i]
        if apply_override and i == k:
            if va_override is not None:
                P.va = va_override.clone()
            if vb_override is not None:
                P.vb = vb_override.clone()
        wa = ops.u4(P.wa) if P.wa is not None else torch.zeros(2, H, W, dtype=torch.float32)
        wb = ops.u4(P.wb) if P.wb is not None else torch.zeros(2, H, W, dtype=torch.float32)
        fg = (P.va - wa).norm(dim=0) > (2.0 + 0.05 * wa.norm(dim=0))
        if apply_override and i == k and fg_override is not None:
            fg = fg_override.clone()
        fg4 = ops.u2(fg)
        zone = ops.mx(fg, 2)
        un = torch.zeros(H, W, dtype=torch.bool)
        bar = torch.zeros(H, W, dtype=torch.bool)
        unk = torch.isnan(P.ej) & torch.isnan(P.ek)
        o_d0 = ops.PLAIN_D0
        d_fp16 = torch.minimum((P.va - wa).norm(dim=0), (P.vb - wb).norm(dim=0)).half()
        T_fp16 = (o_d0["tol"] + 0.03 * wa.norm(dim=0)).half()
        e_fp16 = (torch.nan_to_num(torch.fmin(P.ej.float(), P.ek.float()), nan=0.0) / max(float(P.s), 1e-3)).clamp(max=99.0).half()
        tr_fp16 = P.trust.float().half()
        return FrameCutState(
            frame_idx=i,
            owner_map=P,
            fg=fg,
            fg4_pre_pull=fg4,
            zone=zone,
            un=un,
            bar=bar,
            barp=0.0,
            wa=wa,
            wb=wb,
            sc=float(P.s),
            unk=unk,
            mats=(d_fp16, T_fp16, e_fp16, tr_fp16, P.va.clone(), P.vb.clone()),
            low="",
        )

    cuts_r0 = {i: _to_cut(i, apply_override=False) for i in stencil}
    cuts_final = {i: _to_cut(i, apply_override=True) for i in (k, k + 1)}
    return cuts_final, cuts_r0, motion_in, time_out


def _make_direct_cloth_fixture(
    disp_y: int,
    occlude_patch_in_nbrs: bool,
    contaminate_return_motion: bool,
    seed: int = 42,
) -> Tuple[Dict[int, FrameCutState], Dict[int, FrameCutState], MotionInOutput, TimeOutput, SyntheticSource, ops.Grid, torch.Tensor, torch.Tensor]:
    """Audit #4 scene: large foreground thing moving horizontally (+4, 0), attached lettered
    patch bending perpendicularly by (4, disp_y) half-px/frame.

    Grid H=96, W=112 guarantees disp_y in {6, 12, 20} stays strictly in-bounds in k-1, k, k+1.
    """
    H, W = 96, 112
    grid = ops.get_grid(H, W, CPU)
    bg_Y, bg_UV = _make_textured_bg(H, W, seed=seed, base_luma=260.0)
    body_Y, body_UV = _make_lettered_patch(24, 32, seed=seed + 1)
    patch_Y, patch_UV = _make_lettered_patch(12, 12, seed=seed + 2)
    occ_Y, occ_UV = _make_lettered_patch(12, 12, seed=seed + 99)
    # Force occluder clearly distinct from patch (inverted contrast)
    occ_Y = (940.0 - occ_Y).clamp(64.0, 940.0)
    occ_UV = (1024.0 - occ_UV).clamp(128.0, 896.0)

    # Frame k geometry
    by0, bx0 = 36, 32  # body [36:60, 32:64]
    py0, px0 = 42, 64  # patch attached at right edge of body: [42:54, 64:76]
    vx_body, vy_body = 4, 0
    vx_patch, vy_patch = 4, disp_y

    frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    vel_fwd: Dict[int, torch.Tensor] = {}
    vel_bwd: Dict[int, torch.Tensor] = {}
    for i in (0, 1, 2, 3):
        dt = i - 1  # frame k = 1 is base
        Y, UV = bg_Y.clone(), bg_UV.clone()
        vf = torch.zeros(2, H, W, dtype=torch.float32)
        vb = torch.zeros(2, H, W, dtype=torch.float32)
        by, bx = by0 + dt * vy_body, bx0 + dt * vx_body
        _paste_exact(Y, UV, body_Y, body_UV, by, bx)
        vf[:, by : by + 24, bx : bx + 32] = torch.tensor([vx_body, vy_body], dtype=torch.float32)[:, None, None]
        vb[:, by : by + 24, bx : bx + 32] = torch.tensor([-vx_body, -vy_body], dtype=torch.float32)[:, None, None]

        py, px = py0 + dt * vy_patch, px0 + dt * vx_patch
        # Clamp slice bounds for writing velocity safely (k+2 with disp_y=20 can reach 82..94 < 96)
        sy0, sx0 = max(0, py), max(0, px)
        sy1, sx1 = min(H, py + 12), min(W, px + 12)
        if occlude_patch_in_nbrs and i != 1:
            _paste_exact(Y, UV, occ_Y, occ_UV, py, px)
        else:
            _paste_exact(Y, UV, patch_Y, patch_UV, py, px)
        if sy1 > sy0 and sx1 > sx0:
            vf[:, sy0:sy1, sx0:sx1] = torch.tensor([vx_patch, vy_patch], dtype=torch.float32)[:, None, None]
            if contaminate_return_motion and i != 1:
                # Audit #4 trap: neighbour's return motion disagrees with patch by disp_y > 3 + 5%
                vb[:, sy0:sy1, sx0:sx1] = torch.tensor([-vx_body, -vy_body], dtype=torch.float32)[:, None, None]
            else:
                vb[:, sy0:sy1, sx0:sx1] = torch.tensor([-vx_patch, -vy_patch], dtype=torch.float32)[:, None, None]
        frames[i] = _pack_frame(Y, UV)
        vel_fwd[i] = vf
        vel_bwd[i] = vb

    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
    source = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs)

    fg_mask = torch.zeros(H, W, dtype=torch.bool)
    fg_mask[by0 : by0 + 24, bx0 : bx0 + 32] = True
    patch_mask = torch.zeros(H, W, dtype=torch.bool)
    patch_mask[py0 : py0 + 12, px0 : px0 + 12] = True
    fg_mask |= patch_mask

    va_exact = vel_fwd[1].clone()
    vb_exact = torch.zeros(2, H, W, dtype=torch.float32)
    vb_exact[:, by0 : by0 + 24, bx0 : bx0 + 32] = torch.tensor([-vx_body, -vy_body], dtype=torch.float32)[:, None, None]
    vb_exact[:, py0 : py0 + 12, px0 : px0 + 12] = torch.tensor([-vx_patch, -vy_patch], dtype=torch.float32)[:, None, None]

    cuts_final, cuts_r0, motion_in, time_out = _build_cut_state_from_source(
        source,
        k=1,
        grid=grid,
        fg_override=fg_mask,
        va_override=va_exact,
        vb_override=vb_exact,
        cache_key=("cloth", disp_y, bool(occlude_patch_in_nbrs), bool(contaminate_return_motion), seed),
    )
    # Synchronize neighbour frames (0, 2, 3) with truthful `fg` and non-return velocities so
    # background disocclusion and Frame 2's forward motion are honest, while STRICTLY keeping
    # return motion (`cuts[2].vb`, `cuts[0].va`) contaminated to (-vx_body, -vy_body)/(vx_body, vy_body)
    # when `contaminate_return_motion=True` per Audit #4!
    def _sync_cloth_cut_mats(cut_s: FrameCutState) -> None:
        P_s = cut_s.owner_map
        o_d0 = ops.PLAIN_D0
        d_s = torch.minimum((P_s.va - cut_s.wa).norm(dim=0), (P_s.vb - cut_s.wb).norm(dim=0)).half()
        T_s = (o_d0["tol"] + 0.03 * cut_s.wa.norm(dim=0)).half()
        e_s = (torch.nan_to_num(torch.fmin(P_s.ej.float(), P_s.ek.float()), nan=0.0) / max(float(P_s.s), 1e-3)).clamp(max=99.0).half()
        cut_s.mats = (d_s, T_s, e_s, P_s.trust.float().half(), P_s.va.clone(), P_s.vb.clone())

    for i_nb in (0, 2, 3):
        dt = i_nb - 1
        by_nb, bx_nb = by0 + dt * vy_body, bx0 + dt * vx_body
        py_nb, px_nb = py0 + dt * vy_patch, px0 + dt * vx_patch
        sy0, sx0, sy1, sx1 = max(0, py_nb), max(0, px_nb), min(H, py_nb + 12), min(W, px_nb + 12)
        nb_fg = torch.zeros(H, W, dtype=torch.bool)
        nb_fg[max(0, by_nb) : min(H, by_nb + 24), max(0, bx_nb) : min(W, bx_nb + 32)] = True
        if sy1 > sy0 and sx1 > sx0:
            nb_fg[sy0:sy1, sx0:sx1] = True
        va_nb = vel_fwd[i_nb].clone()
        vb_nb = vel_bwd[i_nb].clone()
        if contaminate_return_motion and sy1 > sy0 and sx1 > sx0:
            if i_nb == 2:
                vb_nb[:, sy0:sy1, sx0:sx1] = torch.tensor([-vx_body, -vy_body], dtype=torch.float32)[:, None, None]
            elif i_nb == 0:
                va_nb[:, sy0:sy1, sx0:sx1] = torch.tensor([vx_body, vy_body], dtype=torch.float32)[:, None, None]
        targets = (cuts_final[2], cuts_r0[2]) if i_nb == 2 else (cuts_r0[i_nb],)
        for cut_nb in targets:
            cut_nb.fg = nb_fg.clone()
            cut_nb.fg4_pre_pull = ops.u2(nb_fg)
            cut_nb.zone = ops.mx(nb_fg, 2)
            cut_nb.owner_map.va = va_nb.clone()
            cut_nb.owner_map.vb = vb_nb.clone()
            cut_nb.owner_map.ej.zero_()
            cut_nb.owner_map.ek.zero_()
            cut_nb.owner_map.trust[nb_fg] = 4.0
            _sync_cloth_cut_mats(cut_nb)

    # Ensure patch in base frame k has exact measured motion and high trust
    P_k = cuts_final[1].owner_map
    P_k.va = va_exact.clone()
    P_k.vb = vb_exact.clone()
    P_k.ej.zero_()
    P_k.ek.zero_()
    P_k.trust[fg_mask] = 4.0
    cuts_r0[1].owner_map.va = va_exact.clone()
    cuts_r0[1].owner_map.vb = vb_exact.clone()
    cuts_r0[1].owner_map.ej.zero_()
    cuts_r0[1].owner_map.ek.zero_()
    cuts_r0[1].owner_map.trust[fg_mask] = 4.0
    _sync_cloth_cut_mats(cuts_final[1])
    _sync_cloth_cut_mats(cuts_r0[1])
    return cuts_final, cuts_r0, motion_in, time_out, source, grid, patch_mask, fg_mask


def _make_breeches_fixture(
    speed: int,
    seed: int = 77,
) -> Tuple[Dict[int, FrameCutState], Dict[int, FrameCutState], MotionInOutput, TimeOutput, SyntheticSource, ops.Grid, torch.Tensor]:
    """Audit #5 breeches fixture: white patch seamless with its own white thing on 3 sides,
    white scene beside it on the 4th side, ONE dark crossing line into scene.
    Patch is occluded in k-1 and k+1 so 6b Rule 1 cannot rescue it -> genuinely tests 6n veto.
    """
    H, W = 64, 144
    grid = ops.get_grid(H, W, CPU)
    WHITE_Y = 880.0
    LINE_Y = 180.0
    NEUTRAL_UV = 512.0

    # Base textured darker surroundings outside the white scene band
    bg_Y = torch.full((2 * H, 2 * W), 260.0, dtype=torch.float32)
    bg_UV = torch.full((2, H, W), NEUTRAL_UV, dtype=torch.float32)
    # White scene band across the entire right half (extending past the thing)
    bg_Y[:, :] = WHITE_Y
    # Single dark horizontal crossing line at row 32 (full-res 62:66) running across patch & scene
    bg_Y[62:66, :] = LINE_Y

    # Dark contrasting occluder used in neighbour frames so the patch itself is unfound
    occ_Y, occ_UV = _make_lettered_patch(16, 16, seed=seed + 50)
    occ_Y = (occ_Y * 0.4 + 64.0).clamp(64.0, 400.0)
    occ_UV = torch.full((2, 16, 16), 440.0, dtype=torch.float32)

    # Thing body [16:48, bx0:bx0+40], breeches patch [24:40, bx0+24:bx0+40]
    by0, bx0 = 16, 36
    py0, px0 = 24, bx0 + 24  # right edge flush with scene at x=bx0+40=76

    frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    vel_fwd: Dict[int, torch.Tensor] = {}
    vel_bwd: Dict[int, torch.Tensor] = {}
    for i in (0, 1, 2, 3):
        dt = i - 1
        Y, UV = bg_Y.clone(), bg_UV.clone()
        vf = torch.zeros(2, H, W, dtype=torch.float32)
        vb = torch.zeros(2, H, W, dtype=torch.float32)
        bx = bx0 + dt * speed
        px = px0 + dt * speed
        # Thing body is seamless white with crossing line on frame k
        sy0, sx0, sy1, sx1 = by0, max(0, bx), by0 + 32, min(W, bx + 40)
        if sx1 > sx0:
            Y[2 * sy0 : 2 * sy1, 2 * sx0 : 2 * sx1] = WHITE_Y
            # Crossing line runs from the patch into the white scene on frame k
            Y[62:66, 2 * sx0 : 2 * sx1] = LINE_Y
            vf[:, sy0:sy1, sx0:sx1] = torch.tensor([speed, 0.0], dtype=torch.float32)[:, None, None]
            vb[:, sy0:sy1, sx0:sx1] = torch.tensor([-speed, 0.0], dtype=torch.float32)[:, None, None]
        if i != 1:
            # Occlude the patch at BOTH its carried position (px) AND its stationary scene position (px0)
            # with a moving foreground occluder so it is genuinely hidden under BOTH fg and scene motion!
            _paste_exact(Y, UV, occ_Y, occ_UV, py0, px)
            _paste_exact(Y, UV, occ_Y, occ_UV, py0, px0)
            sx0_o, sx1_o = max(0, px), min(W, px + 16)
            if sx1_o > sx0_o:
                vf[:, py0 : py0 + 16, sx0_o:sx1_o] = torch.tensor([12.0, -4.0])[:, None, None]
                vb[:, py0 : py0 + 16, sx0_o:sx1_o] = torch.tensor([-12.0, 4.0])[:, None, None]
            vf[:, py0 : py0 + 16, px0 : px0 + 16] = torch.tensor([12.0, -4.0])[:, None, None]
            vb[:, py0 : py0 + 16, px0 : px0 + 16] = torch.tensor([-12.0, 4.0])[:, None, None]
        frames[i] = _pack_frame(Y, UV)
        vel_fwd[i] = vf
        vel_bwd[i] = vb

    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
    source = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs)

    fg_mask = torch.zeros(H, W, dtype=torch.bool)
    fg_mask[by0 : by0 + 32, bx0 : bx0 + 40] = True
    patch_mask = torch.zeros(H, W, dtype=torch.bool)
    patch_mask[py0 : py0 + 16, px0 : px0 + 16] = True

    va = vel_fwd[1].clone()
    vb = vel_bwd[1].clone()
    cuts_final, cuts_r0, motion_in, time_out = _build_cut_state_from_source(
        source,
        k=1,
        grid=grid,
        fg_override=fg_mask,
        va_override=va,
        vb_override=vb,
        cache_key=("breeches", speed, seed),
    )
    # Mark neighbour occluder areas as real foreground occluders moving differently (12, -4) / (-12, 4)
    for i_nb in (0, 2):
        dt = i_nb - 1
        px = px0 + dt * speed
        occ_boxes = [(max(0, px), min(W, px + 16)), (px0, px0 + 16)]
        for sx0, sx1 in occ_boxes:
            if sx1 > sx0:
                if i_nb == 2:
                    cuts_final[2].fg[py0 : py0 + 16, sx0:sx1] = True
                    cuts_r0[2].fg[py0 : py0 + 16, sx0:sx1] = True
                    cuts_final[2].owner_map.vb[:, py0 : py0 + 16, sx0:sx1] = torch.tensor([-12.0, 4.0])[:, None, None]
                    cuts_r0[2].owner_map.vb[:, py0 : py0 + 16, sx0:sx1] = torch.tensor([-12.0, 4.0])[:, None, None]
                    cuts_final[2].owner_map.trust[py0 : py0 + 16, sx0:sx1] = 4.0
                else:
                    cuts_r0[0].fg[py0 : py0 + 16, sx0:sx1] = True
                    cuts_r0[0].owner_map.va[:, py0 : py0 + 16, sx0:sx1] = torch.tensor([12.0, -4.0])[:, None, None]
                    cuts_r0[0].owner_map.trust[py0 : py0 + 16, sx0:sx1] = 4.0

    # Keep the breeches patch moving with its own thing speed while body is strongly confirmed
    cuts_final[1].owner_map.va[:, patch_mask] = torch.tensor([speed, 0.0])[:, None]
    cuts_final[1].owner_map.vb[:, patch_mask] = torch.tensor([-speed, 0.0])[:, None]
    cuts_final[1].owner_map.va[:, by0 : by0 + 32, bx0 : bx0 + 24] = torch.tensor([speed, 0.0])[:, None, None]
    cuts_final[1].owner_map.vb[:, by0 : by0 + 32, bx0 : bx0 + 24] = torch.tensor([-speed, 0.0])[:, None, None]
    cuts_final[1].owner_map.trust[fg_mask] = 3.0
    cuts_r0[1].owner_map.va = cuts_final[1].owner_map.va.clone()
    cuts_r0[1].owner_map.vb = cuts_final[1].owner_map.vb.clone()
    cuts_r0[1].owner_map.trust = cuts_final[1].owner_map.trust.clone()
    return cuts_final, cuts_r0, motion_in, time_out, source, grid, patch_mask


def _make_occluded_white_post_fixture(
    rider_speed: int,
    covered_frac: float = 1.0,
    at_border: bool = False,
    seed: int = 88,
) -> Tuple[Dict[int, FrameCutState], Dict[int, FrameCutState], MotionInOutput, TimeOutput, SyntheticSource, ops.Grid, torch.Tensor]:
    """True occluded white post (or border horse) whose colour + crossing edge continue into
    the white scene and NOT into the dark contrasting thing beside it.

    When `covered_frac < 1.0`, only the leftmost `round(covered_frac * pw)` columns are
    occluded in the neighbours (allowing monotonic `opt6n_thr` sensitivity tests).
    When `at_border=True`, the piece sits flush on the right frame border and >50% of its
    projected motion goes out-of-bounds (OOB is NOT covered!).
    """
    H, W = 64, 128
    grid = ops.get_grid(H, W, CPU)
    WHITE_Y = 880.0
    LINE_Y = 180.0
    DARK_THING_Y = 140.0
    NEUTRAL_UV = 512.0

    # White post (pw=12 half-px) with a continuous vertical dark crossing line down its center,
    # standing on dark background: colour + crossing line continue seamlessly into the visible
    # stationary white post above and below the occluded middle, while a dark contrasting thing
    # sits directly beside it on the left (NOT seamless with the white post).
    ph, pw = 24, 12
    py0 = 20
    px0 = (W - pw) if at_border else 56
    ty0, th, tw = 16, 32, 16
    tx0_left = px0 - tw

    bg_Y = torch.full((2 * H, 2 * W), 240.0, dtype=torch.float32)
    bg_UV = torch.full((2, H, W), NEUTRAL_UV, dtype=torch.float32)
    post_y0 = max(2, py0 - 14)
    post_y1 = min(H - 2, py0 + ph + 14)
    bg_Y[2 * post_y0 : 2 * post_y1, 2 * px0 : 2 * (px0 + pw)] = WHITE_Y
    # Vertical dark crossing line down the center of the white post, continuing seamlessly into scene
    x_line = px0 + pw // 2
    bg_Y[2 * post_y0 : 2 * post_y1, 2 * x_line - 1 : 2 * x_line + 2] = LINE_Y
    bg_UV[:, post_y0:post_y1, px0 : px0 + pw] = NEUTRAL_UV

    # High-contrast moving foreground occluder covering `cov_cols` of the middle post in k-1 and k+1
    occ_Y, occ_UV = _make_lettered_patch(ph, pw, seed=seed + 33)
    occ_Y = (occ_Y * 0.4 + 120.0).clamp(64.0, 420.0)
    occ_UV = torch.full((2, ph, pw), 430.0, dtype=torch.float32)

    cov_cols = int(round(pw * covered_frac))
    rider_vx = float(rider_speed)
    rider_ivx = int(round(rider_vx))
    # Position the dark contrasting rider (moving at the SAME horizontal velocity `+rider_vx`
    # as the misattributed white post so Station 4 motion smoothing stays clean on the rider!):
    # - covered_frac > 0.0: flush against the left of the post (`px0 - tw`); for 0 < covered_frac <= 0.5
    #   only k+1 covers the post (exact 0.50 mean across k-1/k+1), while for covered_frac > 0.5 both
    #   k-1 and k+1 cover `cov_cols` of the post (`1.0` when `covered_frac == 1.0`).
    # - covered_frac == 0.0 or at_border: positioned cleanly left of `px0` in k-1, k, and k+1 (`0%` coverage).
    if cov_cols > 0 and (not at_border):
        tx0_k1 = px0 - tw
    else:
        tx0_k1 = max(2, px0 - tw - max(rider_ivx, 12) - 4)

    cover_prev = (not at_border) and (covered_frac > 0.5) and (cov_cols > 0)
    cover_next = (not at_border) and (covered_frac > 0.0) and (cov_cols > 0)
    cov_w_eff = pw if (0.0 < covered_frac <= 0.5) else cov_cols

    frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    vel_fwd: Dict[int, torch.Tensor] = {}
    vel_bwd: Dict[int, torch.Tensor] = {}
    for i in (0, 1, 2, 3):
        dt = i - 1
        Y, UV = bg_Y.clone(), bg_UV.clone()
        vf = torch.zeros(2, H, W, dtype=torch.float32)
        vb = torch.zeros(2, H, W, dtype=torch.float32)

        # Dark contrasting foreground rider (charcoal `Y=140`, neutral chroma) moving cleanly at `(+rider_vx, 0)`
        tx_cur = tx0_k1 + dt * rider_ivx
        sx0_d, sx1_d = max(0, tx_cur), min(W, tx_cur + tw)
        if sx1_d > sx0_d:
            Y[2 * ty0 : 2 * (ty0 + th), 2 * sx0_d : 2 * sx1_d] = DARK_THING_Y
            UV[:, ty0 : ty0 + th, sx0_d:sx1_d] = NEUTRAL_UV
            vf[:, ty0 : ty0 + th, sx0_d:sx1_d] = torch.tensor([rider_vx, 0.0])[:, None, None]
            vb[:, ty0 : ty0 + th, sx0_d:sx1_d] = torch.tensor([-rider_vx, 0.0])[:, None, None]

        # On neighbours (k-1, k+1), dark foreground occluder (same DARK_THING_Y so overlapping
        # rider pixels keep 0.0 photometric error!) covers `cov_w_eff` of the middle post when active
        do_cov_i = (i == 0 and cover_prev) or (i == 2 and cover_next)
        if do_cov_i and cov_w_eff > 0:
            Y[2 * py0 : 2 * (py0 + ph), 2 * px0 : 2 * (px0 + cov_w_eff)] = DARK_THING_Y
            UV[:, py0 : py0 + ph, px0 : px0 + cov_w_eff] = NEUTRAL_UV
            vf[:, py0 : py0 + ph, px0 : px0 + cov_w_eff] = torch.tensor([rider_vx, 0.0])[:, None, None]
            vb[:, py0 : py0 + ph, px0 : px0 + cov_w_eff] = torch.tensor([-rider_vx, 0.0])[:, None, None]

        if at_border:
            vf[:, py0 : py0 + ph, px0 : px0 + pw] = torch.tensor([12.0, 0.0])[:, None, None]
            vb[:, py0 : py0 + ph, px0 : px0 + pw] = torch.tensor([-12.0, 0.0])[:, None, None]
        else:
            # Misattributed post initially carries rider's exact motion (+rider_vx, 0) on frame k
            if i == 1:
                vf[:, py0 : py0 + ph, px0 : px0 + pw] = torch.tensor([rider_vx, 0.0])[:, None, None]
                vb[:, py0 : py0 + ph, px0 : px0 + pw] = torch.tensor([-rider_vx, 0.0])[:, None, None]

        frames[i] = _pack_frame(Y, UV)
        vel_fwd[i] = vf
        vel_bwd[i] = vb

    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
    source = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs)

    fg_mask = torch.zeros(H, W, dtype=torch.bool)
    fg_mask[ty0 : ty0 + th, max(0, tx0_k1) : min(W, tx0_k1 + tw)] = True
    post_mask = torch.zeros(H, W, dtype=torch.bool)
    post_mask[py0 : py0 + ph, px0 : px0 + pw] = True
    fg_mask |= post_mask

    cuts_final, cuts_r0, motion_in, time_out = _build_cut_state_from_source(
        source,
        k=1,
        grid=grid,
        fg_override=fg_mask,
        va_override=vel_fwd[1],
        vb_override=vel_bwd[1],
        cache_key=("white_post", rider_speed, float(covered_frac), bool(at_border), seed),
    )
    # Set high check-a mismatch on misattributed post in frame k (consistent with real owner map)
    cuts_final[1].owner_map.ej[post_mask] = 320.0
    cuts_final[1].owner_map.ek[post_mask] = 320.0
    # Explicitly sync neighbour fg & owner_map on rider + occluded columns cleanly!
    def _sync_cut_mats(cut_s: FrameCutState) -> None:
        P_s = cut_s.owner_map
        o_d0 = ops.PLAIN_D0
        d_s = torch.minimum((P_s.va - cut_s.wa).norm(dim=0), (P_s.vb - cut_s.wb).norm(dim=0)).half()
        T_s = (o_d0["tol"] + 0.03 * cut_s.wa.norm(dim=0)).half()
        e_s = (torch.nan_to_num(torch.fmin(P_s.ej.float(), P_s.ek.float()), nan=0.0) / max(float(P_s.s), 1e-3)).clamp(max=99.0).half()
        cut_s.mats = (d_s, T_s, e_s, P_s.trust.float().half(), P_s.va.clone(), P_s.vb.clone())

    for i_nb in (0, 2):
        dt = i_nb - 1
        tx_nb = tx0_k1 + dt * rider_ivx
        rx0, rx1 = max(0, tx_nb), min(W, tx_nb + tw)
        nb_fg = torch.zeros(H, W, dtype=torch.bool)
        if rx1 > rx0:
            nb_fg[ty0 : ty0 + th, rx0:rx1] = True
        if (cover_next if i_nb == 2 else cover_prev) and cov_w_eff > 0:
            nb_fg[py0 : py0 + ph, px0 : px0 + cov_w_eff] = True
        nb_va = torch.zeros(2, H, W, dtype=torch.float32)
        nb_vb = torch.zeros(2, H, W, dtype=torch.float32)
        nb_va[:, nb_fg] = torch.tensor([rider_vx, 0.0])[:, None]
        nb_vb[:, nb_fg] = torch.tensor([-rider_vx, 0.0])[:, None]
        targets = (cuts_final[2], cuts_r0[2]) if i_nb == 2 else (cuts_r0[0],)
        for cut_nb in targets:
            cut_nb.fg = nb_fg.clone()
            cut_nb.fg4_pre_pull = ops.u2(nb_fg)
            cut_nb.zone = ops.mx(nb_fg, 2)
            cut_nb.owner_map.va = nb_va.clone()
            cut_nb.owner_map.vb = nb_vb.clone()
            cut_nb.owner_map.trust[nb_fg] = 4.0
            _sync_cut_mats(cut_nb)
    cuts_final[1].owner_map.trust[fg_mask] = 3.0
    cuts_r0[1].owner_map.trust[fg_mask] = 3.0
    _sync_cut_mats(cuts_final[1])
    _sync_cut_mats(cuts_r0[1])
    return cuts_final, cuts_r0, motion_in, time_out, source, grid, post_mask


def _make_fold_collision_fixture(
    q_break_shift: int,
    const_luma: float = 512.0,
    x_break: int = 32,
    v_left: Tuple[float, float] = (8.0, 0.0),
    v_right: Tuple[float, float] = (-8.0, 0.0),
    q_mode: str = "single",
) -> Tuple[Any, ...]:
    """Build exact arguments for `run_station6_fold` with EQUAL-COLOUR picture everywhere.

    - Left side (x < x_break) moves with `v_left`.
    - Right side (x >= x_break) moves with `v_right`.
    - At s_eff=0.5, both sides collide around x = x_break.
    - Frame Q (`k+1`) has its real motion break shifted by `q_break_shift` half-px relative to `x_break`:
        - q_mode="single": one break at `x_break + q_break_shift`
        - q_mode="both":   two breaks matching BOTH carried positions
        - q_mode="none":   uniform field (no break anywhere in Q)
    """
    H, W = 48, 64
    grid = ops.get_grid(H, W, CPU)
    # Entire frame is EXACTLY ONE constant colour (zero luma & chroma difference!).
    Y = torch.full((2 * H, 2 * W), const_luma, dtype=torch.float32)
    UV = torch.full((2, H, W), 512.0, dtype=torch.float32)
    A = _pack_frame(Y, UV)
    B = _pack_frame(Y, UV)
    frames = {0: _pack_frame(Y, UV), 1: A, 2: B, 3: _pack_frame(Y, UV)}

    xs = torch.arange(W, dtype=torch.float32)[None, :].expand(H, W)
    left_mask = xs < float(x_break)

    def _step_vel(mask_left: torch.Tensor, vl: Tuple[float, float], vr: Tuple[float, float]) -> torch.Tensor:
        out = torch.zeros(2, H, W, dtype=torch.float32)
        out[0] = torch.where(mask_left, vl[0], vr[0])
        out[1] = torch.where(mask_left, vl[1], vr[1])
        return out

    vp_a = _step_vel(left_mask, v_left, v_right)
    vp_b = _step_vel(left_mask, (-v_left[0], -v_left[1]), (-v_right[0], -v_right[1]))

    if q_mode == "single":
        q_left = xs < float(x_break + q_break_shift)
        vq_a = _step_vel(q_left, v_left, v_right)
        vq_b = _step_vel(q_left, (-v_left[0], -v_left[1]), (-v_right[0], -v_right[1]))
    elif q_mode == "both":
        # Two breaks at both carried positions: x_break + v_left[0] and x_break + v_right[0]
        bl = float(x_break + v_left[0])
        br = float(x_break + v_right[0])
        lo_b, hi_b = min(bl, br), max(bl, br)
        vq_a = torch.zeros(2, H, W, dtype=torch.float32)
        vq_a[0] = torch.where(xs < lo_b, v_left[0], torch.where(xs < hi_b, 0.0, v_right[0]))
        vq_b = -vq_a
    elif q_mode == "none":
        vq_a = torch.full((2, H, W), 0.0, dtype=torch.float32)
        vq_b = torch.zeros_like(vq_a)
    else:
        raise ValueError(f"Unknown q_mode: {q_mode}")

    vel_fwd = {0: vp_a, 1: vp_a, 2: vq_a, 3: vq_a}
    vel_bwd = {0: vp_b, 1: vp_b, 2: vq_b, 3: vq_b}
    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
    source = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs)

    fg_full = torch.ones(H, W, dtype=torch.bool)
    cuts_final, cuts_r0, motion_in, time_out = _build_cut_state_from_source(
        source, k=1, grid=grid, fg_override=fg_full, va_override=vp_a, vb_override=vp_b
    )
    P_cut = cuts_final[1]
    Q_cut = cuts_final[2]
    Q_cut.fg = fg_full.clone()
    Q_cut.fg4_pre_pull = ops.u2(fg_full)
    P_cut.owner_map.va = vp_a.clone()
    P_cut.owner_map.vb = vp_b.clone()
    Q_cut.owner_map.va = vq_a.clone()
    Q_cut.owner_map.vb = vq_b.clone()
    P_cut.owner_map.trust = torch.full((H, W), 4.0)
    Q_cut.owner_map.trust = torch.full((H, W), 4.0)

    fg4_P = torch.ones(2 * H, 2 * W, dtype=torch.bool)
    fg4_Q = torch.ones(2 * H, 2 * W, dtype=torch.bool)
    P_tm = FrameThingMotion(frame_idx=1, ma=vp_a.clone(), mb=vp_b.clone(), stiff_models=[], thrown_pct=0.0)
    Q_tm = FrameThingMotion(frame_idx=2, ma=vq_a.clone(), mb=vq_b.clone(), stiff_models=[], thrown_pct=0.0)

    bg_z = torch.zeros(2, H, W, dtype=torch.float32)
    bg_out = BackgroundOutput(
        ba_k=bg_z.clone(),
        bb_k=bg_z.clone(),
        ba_k1=bg_z.clone(),
        bb_k1=bg_z.clone(),
        fb=torch.full((2 * H, 2 * W), 1, dtype=torch.int64),
        ib=(grid.Y4 * (2 * W) + grid.X4).long(),
        seen=torch.ones(2 * H, 2 * W, dtype=torch.bool),
        O_bg=Y.clone(),
        C_bg=UV.clone(),
    )
    O = Y.clone()
    C = UV.clone()
    fr = torch.full((2 * H, 2 * W), 1, dtype=torch.int64)
    idx = (grid.Y4 * (2 * W) + grid.X4).long()
    pasted_fg4 = torch.ones(2 * H, 2 * W, dtype=torch.bool)
    things_out = ThingsOrderOutput(cuts_final=cuts_final, cuts_round0=cuts_r0)
    return (A, B, 0.5, P_cut, Q_cut, fg4_P, fg4_Q, P_tm, Q_tm, bg_out, O, C, fr, idx, pasted_fg4, things_out, grid)


def _make_decoupling_pipeline_source(seed: int = 123) -> Tuple[SyntheticSource, torch.Tensor, torch.Tensor]:
    """Synthetic scene for end-to-end 6f vs bend_smooth decoupling tests:
    - Top-left object (`bend_mask`): smooth internal departure (>0.35 half-px on >=4 anchors,
      expanding/diverging smoothly with NO fold collision).
    - Bottom-right object (`calm_mask`): calm rigid object far away from the bending object.
    """
    H, W = 64, 96
    bg_Y, bg_UV = _make_textured_bg(H, W, seed=seed, base_luma=260.0)
    bend_Y, bend_UV = _make_lettered_patch(20, 24, seed=seed + 1)
    calm_Y, calm_UV = _make_lettered_patch(16, 20, seed=seed + 2)

    bend_mask = torch.zeros(H, W, dtype=torch.bool)
    bend_mask[8:28, 12:36] = True
    calm_mask = torch.zeros(H, W, dtype=torch.bool)
    calm_mask[40:56, 60:80] = True

    frames: Dict[int, Tuple[torch.Tensor, torch.Tensor, torch.Tensor]] = {}
    vel_fwd: Dict[int, torch.Tensor] = {}
    vel_bwd: Dict[int, torch.Tensor] = {}
    for i in (0, 1, 2, 3):
        dt = i - 1
        Y, UV = bg_Y.clone(), bg_UV.clone()
        vf = torch.zeros(2, H, W, dtype=torch.float32)
        vb = torch.zeros(2, H, W, dtype=torch.float32)
        # Calm object moves cleanly by (2, 0)
        _paste_exact(Y, UV, calm_Y, calm_UV, 40, 60 + 2 * dt)
        vf[:, 40:56, 60 + 2 * dt : 80 + 2 * dt] = torch.tensor([2.0, 0.0])[:, None, None]
        vb[:, 40:56, 60 + 2 * dt : 80 + 2 * dt] = torch.tensor([-2.0, 0.0])[:, None, None]
        # Bending object moves right by (4, 0) on left half and (6, 0) on right half (diverging, NO collision!)
        _paste_exact(Y, UV, bend_Y[:, :24], bend_UV[:, :, :12], 8, 12 + 4 * dt)
        _paste_exact(Y, UV, bend_Y[:, 24:], bend_UV[:, :, 12:], 8, 24 + 6 * dt)
        vf[:, 8:28, 12 + 4 * dt : 24 + 4 * dt] = torch.tensor([4.0, 0.0])[:, None, None]
        vb[:, 8:28, 12 + 4 * dt : 24 + 4 * dt] = torch.tensor([-4.0, 0.0])[:, None, None]
        vf[:, 8:28, 24 + 6 * dt : 36 + 6 * dt] = torch.tensor([6.0, 0.0])[:, None, None]
        vb[:, 8:28, 24 + 6 * dt : 36 + 6 * dt] = torch.tensor([-6.0, 0.0])[:, None, None]
        frames[i] = _pack_frame(Y, UV)
        vel_fwd[i] = vf
        vel_bwd[i] = vb

    raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_fwd, vel_bwd, 0, 3)
    cam_pairs = _zero_cam_pairs(0, 3, H // 4, W // 4)
    return SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs), bend_mask, calm_mask


# ==============================================================================
# Red-Team Test Suite
# ==============================================================================
class TestRedTeamOpt6bHookCPU(unittest.TestCase):
    def setUp(self) -> None:
        torch.manual_seed(0)
        self.base_switches = _load_l12_switches()

    def _sw(self, **overrides: Any) -> Dict[str, Any]:
        sw = copy.deepcopy(self.base_switches)
        sw.update(overrides)
        return sw

    def _assert_rule1_protected(
        self,
        diag: Any,
        cut_k: FrameCutState,
        patch_mask: torch.Tensor,
        fg_before: torch.Tensor,
        label: str,
    ) -> None:
        self.assertIsInstance(diag, dict, f"{label}: hook must return a diagnostics dict")
        self.assertIn(
            "opt6b_stats",
            diag,
            f"{label}: missing 'opt6b_stats' in diag (keys={list(diag.keys())})",
        )
        stats = diag["opt6b_stats"]
        self.assertIsInstance(stats, dict, f"{label}: diag['opt6b_stats'] must be a dict")
        self.assertIn(
            "kept_rule1_things",
            stats,
            f"{label}: missing 'kept_rule1_things' in diag['opt6b_stats'] (keys={list(stats.keys())})",
        )
        self.assertGreaterEqual(
            int(stats["kept_rule1_things"]),
            1,
            f"{label}: expected kept_rule1_things >= 1, got stats={stats}",
        )
        to_scene = cut_k.opt6b_to_scene
        self.assertIsNotNone(
            to_scene,
            f"{label}: opt6b_to_scene must be populated (not None)! stats={stats}",
        )
        self.assertFalse(
            bool(to_scene[patch_mask].any()),
            f"{label}: bending cloth patch was handed to scene!",
        )
        unres = getattr(cut_k, "opt6b_unresolved", None)
        self.assertTrue(
            unres is None or not bool(unres[patch_mask].any()),
            f"{label}: bending cloth patch leaked into opt6b_unresolved!",
        )
        h_uns = cut_k.hook_unsure
        if h_uns is not None:
            pm_u = ops.u2(patch_mask) if h_uns.shape != patch_mask.shape else patch_mask
            self.assertFalse(
                bool(h_uns[pm_u].any()),
                f"{label}: hook_unsure leaked onto bending cloth patch!",
            )
        self.assertTrue(
            bool(torch.equal(cut_k.fg[patch_mask], fg_before[patch_mask])),
            f"{label}: fg ownership changed on bending cloth patch!",
        )

    # ------------------------------------------------------------------
    # 1. 6b Rule 1 — Strongly bending cloth (Audit #4)
    # ------------------------------------------------------------------
    def test_01_6b_rule1_strongly_bending_cloth_untouched_6_12_20(self) -> None:
        """Audit #4: Lettered patch moving 6, 12, and 20 half-px off its thing (exact measured
        motion, even with contaminated neighbour return motion differing by > 3 + 5%) MUST stay
        untouched under 6b AND 6b+6n. Negative control: truly occluded/absent patch IS eligible.
        """
        for disp_y in (6, 12, 20):
            with self.subTest(disp_y=disp_y):
                # Protected case: exact measured motion on patch, contaminated return motion in nbrs
                cuts_final, cuts_r0, motion_in, time_out, src, grid, patch_mask, _ = (
                    _make_direct_cloth_fixture(
                        disp_y=disp_y,
                        occlude_patch_in_nbrs=False,
                        contaminate_return_motion=True,
                    )
                )
                fg_before = cuts_final[1].fg.clone()
                sw_6b_6n = self._sw(opt6b_piece_checks=True, opt6n_borrow=True, opt6n_thr=0.5)
                diag = station3_opt6b_hook(cuts_final, cuts_r0, motion_in, time_out, src, sw_6b_6n, grid)
                self._assert_rule1_protected(
                    diag, cuts_final[1], patch_mask, fg_before, f"test_01(disp_y={disp_y})"
                )

                # Negative control (exact same geometry & disp_y): patch truly ABSENT/occluded in both nbrs
                nc_final, nc_r0, nc_mi, nc_to, nc_src, nc_grid, nc_patch, _ = (
                    _make_direct_cloth_fixture(
                        disp_y=disp_y,
                        occlude_patch_in_nbrs=True,
                        contaminate_return_motion=True,
                    )
                )
                nc_fg_before = nc_final[1].fg.clone()
                station3_opt6b_hook(nc_final, nc_r0, nc_mi, nc_to, nc_src, sw_6b_6n, nc_grid)
                nc_to_scene = nc_final[1].opt6b_to_scene
                nc_unsure = nc_final[1].hook_unsure
                nc_reacted = bool(
                    (nc_to_scene is not None and nc_to_scene[nc_patch].any())
                    or (nc_unsure is not None and nc_unsure[ops.u2(nc_patch)].any())
                    or (not torch.equal(nc_final[1].fg[nc_patch], nc_fg_before[nc_patch]))
                )
                self.assertTrue(
                    nc_reacted,
                    f"Negative control failed (disp_y={disp_y}): truly occluded/unfound patch was ignored!",
                )

    def test_02_6b_scale_sensitivity_keeps_bending_cloth_safe(self) -> None:
        """6b Rule 1 must keep the bending cloth patch protected across opt6b_scale 0.7 / 1.0 / 1.3."""
        for scale in (0.7, 1.0, 1.3):
            with self.subTest(opt6b_scale=scale):
                cuts_final, cuts_r0, motion_in, time_out, src, grid, patch_mask, _ = (
                    _make_direct_cloth_fixture(
                        disp_y=12,
                        occlude_patch_in_nbrs=False,
                        contaminate_return_motion=True,
                    )
                )
                fg_before = cuts_final[1].fg.clone()
                sw = self._sw(opt6b_piece_checks=True, opt6b_scale=scale, opt6n_borrow=True)
                diag = station3_opt6b_hook(cuts_final, cuts_r0, motion_in, time_out, src, sw, grid)
                self._assert_rule1_protected(
                    diag, cuts_final[1], patch_mask, fg_before, f"test_02(opt6b_scale={scale})"
                )

                # Same-input occluded negative control inside the scale loop
                nc_final, nc_r0, nc_mi, nc_to, nc_src, nc_grid, nc_patch, _ = (
                    _make_direct_cloth_fixture(
                        disp_y=12,
                        occlude_patch_in_nbrs=True,
                        contaminate_return_motion=True,
                    )
                )
                nc_fg_before = nc_final[1].fg.clone()
                station3_opt6b_hook(nc_final, nc_r0, nc_mi, nc_to, nc_src, sw, nc_grid)
                nc_to_scene = nc_final[1].opt6b_to_scene
                nc_unsure = nc_final[1].hook_unsure
                nc_reacted = bool(
                    (nc_to_scene is not None and nc_to_scene[nc_patch].any())
                    or (nc_unsure is not None and nc_unsure[ops.u2(nc_patch)].any())
                    or (not torch.equal(nc_final[1].fg[nc_patch], nc_fg_before[nc_patch]))
                )
                self.assertTrue(
                    nc_reacted,
                    f"Negative control failed (opt6b_scale={scale}): truly occluded/unfound patch was ignored!",
                )

    # ------------------------------------------------------------------
    # 2. 6n — Breeches guard "not into the thing" (Audit #5)
    # ------------------------------------------------------------------
    def test_03_6n_breeches_guard_5_and_30_half_px(self) -> None:
        """Audit #5: White patch seamless with its own white thing on 3 sides, white scene beside
        it with one crossing line, at 5 and 30 half-px -> NEVER given to scene under 6n!
        Negative control: true occluded white post (NOT seamless with dark thing, crossing line
        into white scene) IS handed to scene under 6n.
        """
        for speed in (5, 30):
            for mode in ("6n_standalone", "6b_plus_6n"):
                with self.subTest(speed=speed, mode=mode):
                    # Breeches patch (protected)
                    cf, cr0, mi, to, src, grid, patch_mask = _make_breeches_fixture(speed=speed)
                    fg_before = cf[1].fg.clone()
                    if mode == "6n_standalone":
                        sw = self._sw(opt6b_piece_checks=False, opt6n_borrow=True, opt6n_thr=0.5)
                        station3_opt6n_hook(cf, cr0, mi, to, src, sw, grid)
                    else:
                        sw = self._sw(opt6b_piece_checks=True, opt6n_borrow=True, opt6n_thr=0.5)
                        station3_opt6b_hook(cf, cr0, mi, to, src, sw, grid)
                    if cf[1].opt6b_to_scene is not None:
                        self.assertFalse(
                            bool(cf[1].opt6b_to_scene[patch_mask].any()),
                            f"Breeches guard violated (speed={speed}, mode={mode}): white patch given to scene!",
                        )
                    self.assertTrue(
                        torch.equal(cf[1].fg[patch_mask], fg_before[patch_mask]),
                        f"Breeches guard violated (speed={speed}, mode={mode}): fg mask changed on patch!",
                    )

                    # Negative control: true occluded white post beside a dark contrasting thing
                    pf, pr0, pmi, pto, psrc, pgrid, post_mask = _make_occluded_white_post_fixture(
                        rider_speed=speed, covered_frac=1.0, at_border=False
                    )
                    pfg_before = pf[1].fg.clone()
                    if mode == "6n_standalone":
                        station3_opt6n_hook(pf, pr0, pmi, pto, psrc, sw, pgrid)
                    else:
                        station3_opt6b_hook(pf, pr0, pmi, pto, psrc, sw, pgrid)
                    post_given_to_scene = bool(
                        (pf[1].opt6b_to_scene is not None and pf[1].opt6b_to_scene[post_mask].any())
                        or ((~pf[1].fg & pfg_before)[post_mask].any())
                    )
                    self.assertTrue(
                        post_given_to_scene,
                        f"Negative control failed (speed={speed}, mode={mode}): occluded white post NOT handed to scene!",
                    )

    # ------------------------------------------------------------------
    # 3. 6n — Border / OOB guard & opt6n_thr sensitivity (0.35 / 0.50 / 0.65)
    # ------------------------------------------------------------------
    def test_04_6n_border_horse_oob_is_not_covered(self) -> None:
        """Grey horse at the right border (>50% projected OOB) is NOT covered and MUST never
        trigger 6n borrowing to scene (OOB is never evidence). Negative control: same piece moved
        in-bounds and genuinely occluded IS handed to scene.
        """
        sw = self._sw(opt6b_piece_checks=False, opt6n_borrow=True, opt6n_thr=0.5)
        cf, cr0, mi, to, src, grid, horse_mask = _make_occluded_white_post_fixture(
            rider_speed=12, covered_frac=0.0, at_border=True
        )
        fg_before = cf[1].fg.clone()
        station3_opt6n_hook(cf, cr0, mi, to, src, sw, grid)
        if cf[1].opt6b_to_scene is not None:
            self.assertFalse(
                bool(cf[1].opt6b_to_scene[horse_mask].any()),
                "6n treated out-of-bounds border region as covered and borrowed to scene!",
            )
        self.assertTrue(torch.equal(cf[1].fg[horse_mask], fg_before[horse_mask]))

        # Negative control: identical geometry moved inside frame and genuinely occluded
        nc_cf, nc_cr0, nc_mi, nc_to, nc_src, nc_grid, nc_mask = _make_occluded_white_post_fixture(
            rider_speed=12, covered_frac=1.0, at_border=False
        )
        nc_fg_before = nc_cf[1].fg.clone()
        station3_opt6n_hook(nc_cf, nc_cr0, nc_mi, nc_to, nc_src, sw, nc_grid)
        nc_handed = bool(
            (nc_cf[1].opt6b_to_scene is not None and nc_cf[1].opt6b_to_scene[nc_mask].any())
            or ((~nc_cf[1].fg & nc_fg_before)[nc_mask].any())
        )
        self.assertTrue(nc_handed, "Negative control failed: interior occluded piece was NOT borrowed by 6n!")

    def test_05_6n_threshold_monotonicity_035_050_065(self) -> None:
        """opt6n_thr sensitivity across 0.35 / 0.50 / 0.65:
        - A ~50%-covered unfound piece MUST be monotonically non-increasing in borrowed area
          as opt6n_thr rises from 0.35 -> 0.50 -> 0.65.
        - A 0%-covered piece borrows 0 px at all thresholds.
        - A 100%-covered occluded post borrows >0 px at all thresholds.
        """
        counts_mid: List[int] = []
        for thr in (0.35, 0.50, 0.65):
            sw = self._sw(opt6b_piece_checks=False, opt6n_borrow=True, opt6n_thr=thr)
            # ~50% covered in-bounds
            cf, cr0, mi, to, src, grid, mask = _make_occluded_white_post_fixture(
                rider_speed=12, covered_frac=0.5, at_border=False
            )
            fg_before = cf[1].fg.clone()
            station3_opt6n_hook(cf, cr0, mi, to, src, sw, grid)
            changed = (~cf[1].fg & fg_before)[mask].sum().item()
            if cf[1].opt6b_to_scene is not None:
                changed = max(changed, int(cf[1].opt6b_to_scene[mask].sum().item()))
            counts_mid.append(changed)

            # 0% covered negative control: never borrows at any threshold
            zcf, zcr0, zmi, zto, zsrc, zgrid, zmask = _make_occluded_white_post_fixture(
                rider_speed=12, covered_frac=0.0, at_border=False
            )
            zfg0 = zcf[1].fg.clone()
            station3_opt6n_hook(zcf, zcr0, zmi, zto, zsrc, sw, zgrid)
            if zcf[1].opt6b_to_scene is not None:
                self.assertEqual(int(zcf[1].opt6b_to_scene[zmask].sum().item()), 0)
            self.assertTrue(torch.equal(zcf[1].fg[zmask], zfg0[zmask]))

            # 100% covered positive control: borrows at every threshold (including 0.65)
            fcf, fcr0, fmi, fto, fsrc, fgrid, fmask = _make_occluded_white_post_fixture(
                rider_speed=12, covered_frac=1.0, at_border=False
            )
            ffg0 = fcf[1].fg.clone()
            station3_opt6n_hook(fcf, fcr0, fmi, fto, fsrc, sw, fgrid)
            full_changed = (~fcf[1].fg & ffg0)[fmask].sum().item()
            if fcf[1].opt6b_to_scene is not None:
                full_changed = max(full_changed, int(fcf[1].opt6b_to_scene[fmask].sum().item()))
            self.assertGreater(full_changed, 0, f"100% covered post failed to trigger at opt6n_thr={thr}")

        self.assertGreaterEqual(counts_mid[0], counts_mid[1])
        self.assertGreaterEqual(counts_mid[1], counts_mid[2])
        self.assertGreater(
            counts_mid[0],
            counts_mid[2],
            f"opt6n_thr=0.35 vs 0.65 produced no separation on 50%-covered piece: {counts_mid}",
        )

    # ------------------------------------------------------------------
    # 4. 6f vs bend_smooth strict decoupling (Audit #6)
    # ------------------------------------------------------------------
    def test_06_6f_equal_colour_fold_collision_decided_by_carried_break_only(self) -> None:
        """6f colour-blindness proof: ZERO luma/chroma difference across the entire image!
        Flipping the carried break location in frame Q MUST flip the winning source side (`idx`)
        at the collision pixels, while distant non-colliding regions remain 0.0 ULP identical.
        Repeating with a completely different flat colour must yield identical routing.
        """
        sw_on = self._sw(opt6f_fold_rule=True, bend_smooth=False)
        sw_off = self._sw(opt6f_fold_rule=False, bend_smooth=False)

        # Scenario A: Q break sits at x_break + 8 -> matches LEFT (v_left = +8) carried break
        args_a = _make_fold_collision_fixture(q_break_shift=8, const_luma=512.0, x_break=32)
        O_a, C_a, fr_a, idx_a, p_a, undec_a, _ = run_station6_fold(*args_a[:-1], sw_on, args_a[-1])

        # Scenario B: Q break sits at x_break - 8 -> matches RIGHT (v_right = -8) carried break
        args_b = _make_fold_collision_fixture(q_break_shift=-8, const_luma=512.0, x_break=32)
        O_b, C_b, fr_b, idx_b, p_b, undec_b, _ = run_station6_fold(*args_b[:-1], sw_on, args_b[-1])

        # Negative control: opt6f_fold_rule=False produces 0.0 ULP pass-through
        O_off, C_off, fr_off, idx_off, p_off, _, _ = run_station6_fold(*args_a[:-1], sw_off, args_a[-1])
        self.assertTrue(torch.equal(O_off, args_a[10]))
        self.assertTrue(torch.equal(C_off, args_a[11]))
        self.assertTrue(torch.equal(fr_off, args_a[12]))
        self.assertTrue(torch.equal(idx_off, args_a[13]))
        self.assertTrue(torch.equal(p_off, args_a[14]))

        # Source x coordinates at the collision strip (full-res columns around 2*32=64)
        W4 = 2 * args_a[-1].W
        src_xa = idx_a[:, 56:72] % W4
        src_xb = idx_b[:, 56:72] % W4
        self.assertFalse(
            torch.equal(idx_a[:, 56:72], idx_b[:, 56:72]),
            "6f equal-colour fold collision did not flip winner when carried break flipped!",
        )
        # Left wins in A (smaller mean source X), Right wins in B (larger mean source X)
        self.assertLess(
            src_xa.float().mean().item(),
            src_xb.float().mean().item(),
            "6f winner moved in the wrong direction when Q break flipped!",
        )

        # Colour-blindness check: flat luma=200 vs flat luma=820 must yield EXACT same routing
        args_dark = _make_fold_collision_fixture(q_break_shift=8, const_luma=200.0, x_break=32)
        _, _, fr_dark, idx_dark, p_dark, undec_dark, _ = run_station6_fold(*args_dark[:-1], sw_on, args_dark[-1])
        self.assertTrue(torch.equal(fr_a, fr_dark))
        self.assertTrue(torch.equal(idx_a, idx_dark))
        self.assertTrue(torch.equal(p_a, p_dark))
        if undec_a is not None or undec_dark is not None:
            self.assertTrue(torch.equal(undec_a, undec_dark))

        # Calm non-colliding far edges (cols 0:20 and W4-20:W4) MUST be 0.0 ULP L12
        for sl in (slice(0, 20), slice(W4 - 20, W4)):
            self.assertTrue(torch.equal(O_a[:, sl], args_a[10][:, sl]))
            self.assertTrue(torch.equal(fr_a[:, sl], args_a[12][:, sl]))
            self.assertTrue(torch.equal(idx_a[:, sl], args_a[13][:, sl]))
            self.assertTrue(torch.equal(p_a[:, sl], args_a[14][:, sl]))
        self.assertTrue(torch.equal(C_a[:, :, :10], args_a[11][:, :, :10]))
        self.assertTrue(torch.equal(C_a[:, :, -10:], args_a[11][:, :, -10:]))

    def test_07_6f_undecided_collisions_are_0ulp_and_marked(self) -> None:
        """Both-meet, neither-meet, and OOB carried-break collisions MUST be 0.0 ULP identical
        to L12 AND visibly marked in `fold_undecided_order4`.
        """
        sw_on = self._sw(opt6f_fold_rule=True, bend_smooth=False)
        cases = [
            ("both_meet", dict(q_break_shift=0, x_break=32, v_left=(8.0, 0.0), v_right=(-8.0, 0.0), q_mode="both")),
            ("neither_meets", dict(q_break_shift=0, x_break=32, v_left=(8.0, 0.0), v_right=(-8.0, 0.0), q_mode="none")),
            # OOB carried break: x_break=54, v_left=(+16, 0) lands at x=70 >= W=64 (OOB!), while
            # right side (-4, 0) lands in-bounds at x=50 matching Q's break. Per Audit #6 / :700-713:
            # outside the picture is NO evidence -> MUST be undecided!
            ("oob_carried_break", dict(q_break_shift=-4, x_break=54, v_left=(16.0, 0.0), v_right=(-4.0, 0.0), q_mode="single")),
        ]
        for label, kwargs in cases:
            with self.subTest(case=label):
                args = _make_fold_collision_fixture(**kwargs)
                O, C, fr, idx, pfg, undec, _ = run_station6_fold(*args[:-1], sw_on, args[-1])
                self.assertTrue(torch.equal(O, args[10]), f"{label}: O not 0.0 ULP L12!")
                self.assertTrue(torch.equal(C, args[11]), f"{label}: C not 0.0 ULP L12!")
                self.assertTrue(torch.equal(fr, args[12]), f"{label}: fr not 0.0 ULP L12!")
                self.assertTrue(torch.equal(idx, args[13]), f"{label}: idx not 0.0 ULP L12!")
                self.assertTrue(torch.equal(pfg, args[14]), f"{label}: pasted_fg4 not 0.0 ULP L12!")
                self.assertIsNotNone(undec, f"{label}: fold_undecided_order4 must not be None!")
                self.assertTrue(bool(undec.any()), f"{label}: undecided collision was NOT marked!")

        # Negative control for OOB case: same velocities moved strictly inside bounds decides!
        nc_args = _make_fold_collision_fixture(
            q_break_shift=-4, x_break=32, v_left=(16.0, 0.0), v_right=(-4.0, 0.0), q_mode="single"
        )
        _, _, nc_fr, nc_idx, _, _, _ = run_station6_fold(*nc_args[:-1], sw_on, nc_args[-1])
        self.assertTrue(
            (not torch.equal(nc_fr, nc_args[12])) or (not torch.equal(nc_idx, nc_args[13])),
            "Negative control failed: in-bounds unambiguous collision failed to decide!",
        )

    def test_08_6f_and_bend_smooth_strict_decoupling_end_to_end(self) -> None:
        """Audit #6 end-to-end via DejudderPipeline:
        - `opt6f_fold_rule=True, bend_smooth=False`: calm object AND smooth-diverging (no fold!)
          patch remain 0.0 ULP identical to L12 in BOTH motion AND picture.
        - `bend_smooth=True, opt6f_fold_rule=False`: distant calm object stays 0.0 ULP identical
          to L12 in motion AND picture, while the active departing component DOES change (neg ctrl).
        - `opt6f_scale` does NOT affect `bend_smooth` when `opt6f_fold_rule=False`.
        """
        src, bend_mask, calm_mask = _make_decoupling_pipeline_source()
        calm4 = ops.u2(calm_mask)
        bend4 = ops.u2(bend_mask)
        pipe = DejudderPipeline(device=CPU, cache=None)

        out_l12 = pipe.run(src, pair_k=1, s=0.5, preset="L12", overrides={}, bypass_cache_read=True)
        out_6f = pipe.run(
            src, pair_k=1, s=0.5, preset="L12",
            overrides={"opt6f_fold_rule": True, "bend_smooth": False},
            bypass_cache_read=True,
        )
        out_bs = pipe.run(
            src, pair_k=1, s=0.5, preset="L12",
            overrides={"opt6f_fold_rule": False, "bend_smooth": True},
            bypass_cache_read=True,
        )
        out_bs_scaled = pipe.run(
            src, pair_k=1, s=0.5, preset="L12",
            overrides={"opt6f_fold_rule": False, "bend_smooth": True, "opt6f_scale": 1.3},
            bypass_cache_read=True,
        )

        # 6f alone must NOT alter calm object or non-colliding bending motion/picture
        self.assertTrue(torch.equal(out_6f.O[calm4], out_l12.O[calm4]))
        self.assertTrue(torch.equal(out_6f.C[:, calm_mask], out_l12.C[:, calm_mask]))
        self.assertTrue(torch.equal(out_6f.O[bend4], out_l12.O[bend4]))
        self.assertTrue(torch.equal(out_6f.C[:, bend_mask], out_l12.C[:, bend_mask]))
        if out_l12.motion_a_half is not None and out_6f.motion_a_half is not None:
            self.assertTrue(
                torch.equal(out_6f.motion_a_half[:, calm_mask], out_l12.motion_a_half[:, calm_mask]),
                "opt6f_fold_rule alone modified calm object motion!",
            )
            self.assertTrue(
                torch.equal(out_6f.motion_a_half[:, bend_mask], out_l12.motion_a_half[:, bend_mask]),
                "opt6f_fold_rule alone rebuilt non-colliding bending motion (Audit #6 regression)!",
            )
        if out_l12.motion_b_half is not None and out_6f.motion_b_half is not None:
            self.assertTrue(torch.equal(out_6f.motion_b_half[:, calm_mask], out_l12.motion_b_half[:, calm_mask]))
            self.assertTrue(torch.equal(out_6f.motion_b_half[:, bend_mask], out_l12.motion_b_half[:, bend_mask]))

        # bend_smooth alone must leave distant calm object 0.0 ULP untouched
        self.assertTrue(torch.equal(out_bs.O[calm4], out_l12.O[calm4]))
        self.assertTrue(torch.equal(out_bs.C[:, calm_mask], out_l12.C[:, calm_mask]))
        if out_l12.motion_a_half is not None and out_bs.motion_a_half is not None:
            self.assertTrue(
                torch.equal(out_bs.motion_a_half[:, calm_mask], out_l12.motion_a_half[:, calm_mask]),
                "bend_smooth leaked into distant unrelated calm object!",
            )
            # Negative control: active departing component MUST actually change under bend_smooth
            bend_changed = not torch.equal(
                out_bs.motion_a_half[:, bend_mask], out_l12.motion_a_half[:, bend_mask]
            ) or not torch.equal(out_bs.O[bend4], out_l12.O[bend4])
            self.assertTrue(
                bend_changed,
                "Negative control failed: bend_smooth had zero effect on active departing component!",
            )
        # opt6f_scale must be strictly decoupled from bend_smooth
        self.assertTrue(torch.equal(out_bs.O, out_bs_scaled.O))
        self.assertTrue(torch.equal(out_bs.C, out_bs_scaled.C))
        if out_bs.motion_a_half is not None and out_bs_scaled.motion_a_half is not None:
            self.assertTrue(torch.equal(out_bs.motion_a_half, out_bs_scaled.motion_a_half))

    # ------------------------------------------------------------------
    # 5. Bit-exact L12 off-state, rejected switches, registration & handoff
    # ------------------------------------------------------------------
    def test_09_all_switches_off_bit_exact_l12_and_passthrough(self) -> None:
        """All 6b/6n/6f/bend_smooth switches off MUST equal L12 0.0 ULP; s=0 and s=1 passthrough
        must stay 0.0 ULP even when switches are enabled.
        """
        src, _, _ = _make_decoupling_pipeline_source()
        pipe = DejudderPipeline(device=CPU, cache=None)
        out_l12 = pipe.run(src, pair_k=1, s=0.5, preset="L12", overrides={}, bypass_cache_read=True)
        out_off = pipe.run(
            src,
            pair_k=1,
            s=0.5,
            preset="L12",
            overrides={
                "opt6b_piece_checks": False,
                "opt6n_borrow": False,
                "opt6f_fold_rule": False,
                "bend_smooth": False,
                "opt6b_scale": 1.0,
                "opt6n_thr": 0.5,
                "opt6f_scale": 1.0,
                "bend_smooth_scale": 1.0,
            },
            bypass_cache_read=True,
        )
        self.assertTrue(torch.equal(out_off.O, out_l12.O))
        self.assertTrue(torch.equal(out_off.C, out_l12.C))
        self.assertTrue(torch.equal(out_off.fr, out_l12.fr))
        self.assertTrue(torch.equal(out_off.idx, out_l12.idx))

        # Passthrough frames s=0.0 and s=1.0 stay 0.0 ULP even with all hooks ON
        all_on = {
            "opt6b_piece_checks": True,
            "opt6n_borrow": True,
            "opt6f_fold_rule": True,
            "bend_smooth": True,
        }
        for s_val, film_idx in ((0.0, 1), (1.0, 2)):
            out_pt = pipe.run(src, pair_k=1, s=s_val, preset="L12", overrides=all_on, bypass_cache_read=True)
            Y_ref, UV_ref, _ = src.frame(film_idx)
            self.assertTrue(out_pt.passthrough)
            self.assertTrue(torch.equal(out_pt.O, Y_ref))
            self.assertTrue(torch.equal(out_pt.C, UV_ref))

        # Rejected rule opt6_v5c_check_a stays out in settings.json and MUST raise ValueError unconditionally
        settings = json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
        rule_v5c = next(r for r in settings["rules"] if r["name"] == "opt6_v5c_check_a")
        self.assertEqual(rule_v5c["state"], "out")
        self.assertFalse(rule_v5c["default"])
        for s_bad in (0.5, 0.0):
            with self.assertRaises(ValueError):
                pipe.run(
                    src, pair_k=1, s=s_bad, preset="L12",
                    overrides={"opt6_v5c_check_a": True}, bypass_cache_read=True,
                )

    def test_10_register_and_register_station4_do_not_clobber_and_exclude_v5c(self) -> None:
        """`register` and `register_station4` populate unset slots, never register the banned
        `opt6_v5c_check_a`, and never clobber custom sentinel mocks already installed.
        """
        s3_slots: Dict[str, Any] = {}
        register(lambda name, fn: s3_slots.setdefault(name, fn))
        self.assertGreater(len(s3_slots), 0)
        self.assertNotIn("opt6_v5c_check_a", s3_slots)
        for name, fn in s3_slots.items():
            self.assertTrue(callable(fn), f"Station 3 hook {name} not callable")

        s4_slots: Dict[str, Any] = {}
        register_station4(lambda name, fn: s4_slots.setdefault(name, fn))
        self.assertGreater(len(s4_slots), 0)
        self.assertNotIn("opt6_v5c_check_a", s4_slots)
        for name, fn in s4_slots.items():
            self.assertTrue(callable(fn), f"Station 4 hook {name} not callable")

        # Sentinel mock survives re-registration intact
        sentinel = lambda *a, **kw: {"sentinel": True}
        pre_s3: Dict[str, Any] = {k: sentinel for k in s3_slots}
        register(lambda name, fn: pre_s3.setdefault(name, fn))
        for k in s3_slots:
            self.assertIs(pre_s3[k], sentinel)

        pre_s4: Dict[str, Any] = {k: sentinel for k in s4_slots}
        register_station4(lambda name, fn: pre_s4.setdefault(name, fn))
        for k in s4_slots:
            self.assertIs(pre_s4[k], sentinel)

    def test_11_station4_preserves_station3_borrowed_motion(self) -> None:
        """Station 4 hooks (6b, 6n, AND bend_smooth) MUST preserve Station 3 borrowed motion on
        `borrowed_mask` instead of overwriting it. Negative control: empty `borrowed_mask` leaves
        motions unchanged at original values.
        """
        src, bend_mask, _ = _make_decoupling_pipeline_source()
        H, W = 64, 96
        grid = ops.get_grid(H, W, CPU)
        cuts_final, cuts_r0, motion_in, time_out = _build_cut_state_from_source(src, k=1, grid=grid)

        borrowed_mask = torch.zeros(H, W, dtype=torch.bool)
        borrowed_mask[12:20, 16:24] = True
        bma = torch.zeros(2, H, W, dtype=torch.float32)
        bmb = torch.zeros(2, H, W, dtype=torch.float32)
        bma[0, borrowed_mask] = 13.5
        bma[1, borrowed_mask] = -7.25
        bmb[0, borrowed_mask] = -13.5
        bmb[1, borrowed_mask] = 7.25

        init_ma = torch.zeros(2, H, W, dtype=torch.float32)
        init_mb = torch.zeros(2, H, W, dtype=torch.float32)
        init_ma[0] = 1.0
        init_ma[1] = 2.0
        init_mb[0] = -1.0
        init_mb[1] = -2.0

        for hook_fn, sw_ov in (
            (station4_opt6b_hook, {"opt6b_piece_checks": True}),
            (station4_opt6n_hook, {"opt6n_borrow": True}),
            (station4_bend_smooth_hook, {"bend_smooth": True}),
        ):
            with self.subTest(hook=hook_fn.__name__):
                cf = copy.deepcopy(cuts_final)
                cf[1].borrowed_mask = borrowed_mask.clone()
                cf[1].borrowed_ma = bma.clone()
                cf[1].borrowed_mb = bmb.clone()
                to_obj = ThingsOrderOutput(cuts_final=cf, cuts_round0=cuts_r0)
                if hook_fn is station4_bend_smooth_hook:
                    # Realistic Station 4 ordering: borrowed motion is already in place before bend_smooth
                    ma_pre = init_ma.clone()
                    mb_pre = init_mb.clone()
                    ma_pre[:, borrowed_mask] = bma[:, borrowed_mask]
                    mb_pre[:, borrowed_mask] = bmb[:, borrowed_mask]
                    motions = {
                        1: FrameThingMotion(1, ma_pre, mb_pre, [], 0.0),
                        2: FrameThingMotion(2, init_ma.clone(), init_mb.clone(), [], 0.0),
                    }
                    sw_both = self._sw(opt6b_piece_checks=True, bend_smooth=True)
                    station4_opt6b_hook(motions, to_obj, motion_in, time_out, src, sw_both, grid)
                    station4_bend_smooth_hook(motions, to_obj, motion_in, time_out, src, sw_both, grid)
                    self.assertTrue(
                        torch.equal(motions[1].ma[:, borrowed_mask], bma[:, borrowed_mask]),
                        "station4_bend_smooth_hook overwrote Station 3 borrowed_ma!",
                    )
                    self.assertTrue(
                        torch.equal(motions[1].mb[:, borrowed_mask], bmb[:, borrowed_mask]),
                        "station4_bend_smooth_hook overwrote Station 3 borrowed_mb!",
                    )
                else:
                    motions = {
                        1: FrameThingMotion(1, init_ma.clone(), init_mb.clone(), [], 0.0),
                        2: FrameThingMotion(2, init_ma.clone(), init_mb.clone(), [], 0.0),
                    }
                    sw = self._sw(**sw_ov)
                    hook_fn(motions, to_obj, motion_in, time_out, src, sw, grid)
                    self.assertTrue(
                        torch.equal(motions[1].ma[:, borrowed_mask], bma[:, borrowed_mask]),
                        f"{hook_fn.__name__} failed to preserve borrowed_ma!",
                    )
                    self.assertTrue(
                        torch.equal(motions[1].mb[:, borrowed_mask], bmb[:, borrowed_mask]),
                        f"{hook_fn.__name__} failed to preserve borrowed_mb!",
                    )

                    # Negative control: empty borrowed_mask leaves motion at original values
                    cf_empty = copy.deepcopy(cuts_final)
                    cf_empty[1].borrowed_mask = torch.zeros(H, W, dtype=torch.bool)
                    cf_empty[1].borrowed_ma = bma.clone()
                    cf_empty[1].borrowed_mb = bmb.clone()
                    to_empty = ThingsOrderOutput(cuts_final=cf_empty, cuts_round0=cuts_r0)
                    m_empty = {
                        1: FrameThingMotion(1, init_ma.clone(), init_mb.clone(), [], 0.0),
                        2: FrameThingMotion(2, init_ma.clone(), init_mb.clone(), [], 0.0),
                    }
                    hook_fn(m_empty, to_empty, motion_in, time_out, src, sw, grid)
                    self.assertTrue(torch.equal(m_empty[1].ma[:, borrowed_mask], init_ma[:, borrowed_mask]))
                    self.assertTrue(torch.equal(m_empty[1].mb[:, borrowed_mask], init_mb[:, borrowed_mask]))

    def test_12_opt6b_and_opt6n_bundling_idempotency(self) -> None:
        """When opt6b_piece_checks=False, station3_opt6b_hook is a 0.0 ULP no-op while
        station3_opt6n_hook runs standalone. When both are True, calling station3_opt6n_hook
        after station3_opt6b_hook does not double-apply or corrupt state.
        """
        cf1, cr01, mi1, to1, src1, grid1, post1 = _make_occluded_white_post_fixture(
            rider_speed=12, covered_frac=1.0, at_border=False
        )
        fg_orig = cf1[1].fg.clone()
        sw_n_only = self._sw(opt6b_piece_checks=False, opt6n_borrow=True)
        station3_opt6b_hook(cf1, cr01, mi1, to1, src1, sw_n_only, grid1)
        self.assertTrue(torch.equal(cf1[1].fg, fg_orig), "station3_opt6b_hook acted when opt6b_piece_checks=False!")
        self.assertIsNone(cf1[1].opt6b_to_scene)

        station3_opt6n_hook(cf1, cr01, mi1, to1, src1, sw_n_only, grid1)
        n_reacted = bool(
            (cf1[1].opt6b_to_scene is not None and cf1[1].opt6b_to_scene[post1].any())
            or ((~cf1[1].fg & fg_orig)[post1].any())
        )
        self.assertTrue(n_reacted, "Standalone station3_opt6n_hook failed to act!")

        # Bundled mode: both True -> running opt6n after opt6b leaves opt6b's result intact
        cf2, cr02, mi2, to2, src2, grid2, _ = _make_occluded_white_post_fixture(
            rider_speed=12, covered_frac=1.0, at_border=False
        )
        sw_both = self._sw(opt6b_piece_checks=True, opt6n_borrow=True)
        station3_opt6b_hook(cf2, cr02, mi2, to2, src2, sw_both, grid2)
        fg_after_b = cf2[1].fg.clone()
        tos_after_b = None if cf2[1].opt6b_to_scene is None else cf2[1].opt6b_to_scene.clone()
        station3_opt6n_hook(cf2, cr02, mi2, to2, src2, sw_both, grid2)
        self.assertTrue(torch.equal(cf2[1].fg, fg_after_b))
        if tos_after_b is not None:
            self.assertTrue(torch.equal(cf2[1].opt6b_to_scene, tos_after_b))

    def test_13_non_standard_rectangular_shapes_and_nan_inf_quarantine(self) -> None:
        """Non-square rectangular shapes (no hardcoded sizes) run cleanly, and localized NaN/Inf
        injections NEVER silently corrupt clean pixels elsewhere in the frame.
        """
        for H, W in ((32, 52), (44, 60), (60, 40)):
            with self.subTest(H=H, W=W):
                bg_Y, bg_UV = _make_textured_bg(H, W, seed=H + W)
                pY, pUV = _make_lettered_patch(8, 8, seed=H * 3)
                frames, vf, vb = {}, {}, {}
                for i in (0, 1, 2, 3):
                    Y, UV = bg_Y.clone(), bg_UV.clone()
                    f = torch.zeros(2, H, W, dtype=torch.float32)
                    b = torch.zeros(2, H, W, dtype=torch.float32)
                    px = 12 + (i - 1) * 2
                    _paste_exact(Y, UV, pY, pUV, 12, px)
                    f[:, 12:20, px : px + 8] = torch.tensor([2.0, 0.0])[:, None, None]
                    b[:, 12:20, px : px + 8] = torch.tensor([-2.0, 0.0])[:, None, None]
                    frames[i] = _pack_frame(Y, UV)
                    vf[i], vb[i] = f, b
                rp, tp = _build_FG_from_half_vel(vf, vb, 0, 3)
                src = SyntheticSource(frames, rp, tp, _zero_cam_pairs(0, 3, H // 4, W // 4))
                out = DejudderPipeline(device=CPU, cache=None).run(
                    src, pair_k=1, s=0.5, preset="L12",
                    overrides={"opt6b_piece_checks": True, "opt6n_borrow": True, "opt6f_fold_rule": True, "bend_smooth": True},
                    bypass_cache_read=True,
                )
                self.assertEqual(tuple(out.O.shape), (2 * H, 2 * W))
                self.assertEqual(tuple(out.C.shape), (2, H, W))
                self.assertTrue(bool(torch.isfinite(out.O).all()))
                self.assertTrue(bool(torch.isfinite(out.C).all()))

        # Localized NaN/Inf quarantine on direct run_station6_fold & station4_bend_smooth_hook
        args = _make_fold_collision_fixture(q_break_shift=8, const_luma=512.0, x_break=32)
        P_cut, Q_cut = args[3], args[4]
        P_tm = args[7]
        # Inject NaN/Inf in a tiny patch far from the clean left strip (cols 0:16)
        P_tm.ma[0, 4:8, 40:44] = float("nan")
        P_tm.ma[1, 4:8, 44:48] = float("inf")
        P_cut.owner_map.va[0, 4:8, 40:44] = float("nan")
        clean_mask4 = torch.zeros(2 * args[-1].H, 2 * args[-1].W, dtype=torch.bool)
        clean_mask4[:, :32] = True
        sw_on = self._sw(opt6f_fold_rule=True, bend_smooth=False)
        O_f, C_f, _, _, _, _, _ = run_station6_fold(*args[:-1], sw_on, args[-1])
        self.assertTrue(bool(torch.isfinite(O_f[clean_mask4]).all()), "NaN/Inf leaked into clean region in 6f!")
        self.assertTrue(bool(torch.isfinite(C_f[:, :, :16]).all()), "NaN/Inf leaked into clean chroma in 6f!")

        # Also verify station3_opt6f_hook leaves NaN outside its clean area quarantined
        sw_f = self._sw(opt6f_fold_rule=True, bend_smooth=False)
        station3_opt6f_hook(args[15].cuts_final, args[15].cuts_round0, MotionInOutput(
            motion_source="raw", opt4_active=False, opt4_scale=1.0, opt4_hold=False,
            raw_pairs={}, trust_pairs={}, walls={}, camera_status={},
        ), TimeOutput(1, 0.5, 0.5, False, 1, None, "direct", 4.0, 24.0, (0, 1, 2, 3)), None, sw_f, args[-1])
        self.assertTrue(bool(torch.isfinite(P_cut.owner_map.va[:, :, :16]).all()))

    # ------------------------------------------------------------------
    # 6. Full End-to-End DejudderPipeline.run (Stations 1..7) Seam Tests (P0-3)
    # ------------------------------------------------------------------
    def test_14_e2e_6b_6n_bending_cloth_pipeline(self) -> None:
        """P0-3(a): Bending cloth (disp_y in 6, 12, 20) with contaminated neighbour return motion
        run end-to-end through real DejudderPipeline.run (Stations 1..7).
        Negative control: same-input occluded/absent patch through DejudderPipeline.run reacts.
        """
        pipe = DejudderPipeline(device=CPU, cache=None)
        ov_on = {"opt6b_piece_checks": True, "opt6n_borrow": True, "opt6n_thr": 0.5}
        for disp_y in (6, 12, 20):
            with self.subTest(disp_y=disp_y):
                cf, cr0, _, _, src_raw, grid, patch_mask, _ = _make_direct_cloth_fixture(
                    disp_y=disp_y,
                    occlude_patch_in_nbrs=False,
                    contaminate_return_motion=True,
                )
                src = _make_e2e_source_from_cuts(src_raw, cf, cr0, f"e2e_cloth_{disp_y}")
                out_l12, s3_l12 = _run_pipeline_capture_s3(pipe, src, pair_k=1, s=0.5, preset="L12")
                self.assertTrue(
                    bool(s3_l12.cuts_final[1].fg[patch_mask].any()),
                    f"Precondition failed (disp_y={disp_y}): L12 cut dropped the bending cloth patch!",
                )
                out_on, s3_on = _run_pipeline_capture_s3(
                    pipe, src, pair_k=1, s=0.5, preset="L12", overrides=ov_on
                )
                diag_6b = s3_on.hook_diagnostics.get("opt6b_piece_checks", {})
                self._assert_rule1_protected(
                    diag_6b,
                    s3_on.cuts_final[1],
                    patch_mask,
                    s3_l12.cuts_final[1].fg,
                    f"test_14_e2e(disp_y={disp_y})",
                )
                self.assertEqual(
                    out_on.unsure_breakdown.get("hook_unsure_pct", -1.0),
                    0.0,
                    f"test_14_e2e(disp_y={disp_y}): expected hook_unsure_pct == 0.0, got {out_on.unsure_breakdown}",
                )
                self.assertTrue(
                    torch.equal(out_on.O, out_l12.O),
                    f"test_14_e2e(disp_y={disp_y}): O differed from L12!",
                )
                self.assertTrue(
                    torch.equal(out_on.C, out_l12.C),
                    f"test_14_e2e(disp_y={disp_y}): C differed from L12!",
                )

                # Negative control: exact same geometry with patch occluded/absent in neighbours
                nc_cf, nc_cr0, _, _, nc_raw, _, nc_patch, _ = _make_direct_cloth_fixture(
                    disp_y=disp_y,
                    occlude_patch_in_nbrs=True,
                    contaminate_return_motion=True,
                )
                nc_src = _make_e2e_source_from_cuts(nc_raw, nc_cf, nc_cr0, f"e2e_cloth_nc_{disp_y}")
                nc_l12, nc_s3_l12 = _run_pipeline_capture_s3(pipe, nc_src, pair_k=1, s=0.5, preset="L12")
                nc_on, nc_s3_on = _run_pipeline_capture_s3(
                    pipe, nc_src, pair_k=1, s=0.5, preset="L12", overrides=ov_on
                )
                nc_cut = nc_s3_on.cuts_final[1]
                nc_reacted = bool(
                    (nc_cut.opt6b_to_scene is not None and nc_cut.opt6b_to_scene[nc_patch].any())
                    or (
                        nc_cut.hook_unsure is not None
                        and nc_cut.hook_unsure[
                            ops.u2(nc_patch) if nc_cut.hook_unsure.shape != nc_patch.shape else nc_patch
                        ].any()
                    )
                    or (not torch.equal(nc_cut.fg[nc_patch], nc_s3_l12.cuts_final[1].fg[nc_patch]))
                    or (nc_on.unsure_breakdown.get("hook_unsure_pct", 0.0) > 0.0)
                    or (not torch.equal(nc_on.O, nc_l12.O))
                    or (not torch.equal(nc_on.C, nc_l12.C))
                )
                self.assertTrue(
                    nc_reacted,
                    f"E2E negative control failed (disp_y={disp_y}): occluded patch had zero reaction!",
                )

    def test_15_e2e_6n_breeches_pipeline_standalone_and_with_6b(self) -> None:
        """P0-3(b): White breeches patch at speed in (5, 30) half-px through real DejudderPipeline.run
        (6n alone AND 6b+6n, all the way through Station 7) MUST never be handed to scene.
        Negative control: true occluded white post through DejudderPipeline.run IS handed to scene.
        """
        pipe = DejudderPipeline(device=CPU, cache=None)
        for speed in (5, 30):
            cf, cr0, _, _, src_raw, _, patch_mask = _make_breeches_fixture(speed=speed)
            src = _make_e2e_source_from_cuts(src_raw, cf, cr0, f"e2e_breeches_{speed}")
            patch4 = ops.u2(patch_mask)
            out_l12, s3_l12 = _run_pipeline_capture_s3(pipe, src, pair_k=1, s=0.5, preset="L12")
            self.assertTrue(
                bool(s3_l12.cuts_final[1].fg[patch_mask].any()),
                f"Precondition failed (speed={speed}): L12 cut dropped the breeches patch!",
            )

            pf, pr0, _, _, p_raw, _, post_mask = _make_occluded_white_post_fixture(
                rider_speed=speed, covered_frac=1.0, at_border=False
            )
            psrc = _make_e2e_source_from_cuts(p_raw, pf, pr0, f"e2e_post_{speed}")
            _, ps3_l12 = _run_pipeline_capture_s3(pipe, psrc, pair_k=1, s=0.5, preset="L12")
            self.assertTrue(
                bool(ps3_l12.cuts_final[1].fg[post_mask].any()),
                f"Precondition failed (speed={speed}): L12 cut dropped the occluded white post!",
            )

            for mode, ov in (
                ("6n_standalone", {"opt6b_piece_checks": False, "opt6n_borrow": True, "opt6n_thr": 0.5}),
                ("6b_plus_6n", {"opt6b_piece_checks": True, "opt6n_borrow": True, "opt6n_thr": 0.5}),
            ):
                with self.subTest(speed=speed, mode=mode):
                    out_on, s3_on = _run_pipeline_capture_s3(
                        pipe, src, pair_k=1, s=0.5, preset="L12", overrides=ov
                    )
                    cut_on = s3_on.cuts_final[1]
                    if cut_on.opt6b_to_scene is not None:
                        self.assertFalse(
                            bool(cut_on.opt6b_to_scene[patch_mask].any()),
                            f"E2E breeches violated (speed={speed}, mode={mode}): handed to scene!",
                        )
                    self.assertTrue(
                        torch.equal(cut_on.fg[patch_mask], s3_l12.cuts_final[1].fg[patch_mask]),
                        f"E2E breeches violated (speed={speed}, mode={mode}): fg changed on patch!",
                    )
                    self.assertTrue(
                        torch.equal(out_on.O[patch4], out_l12.O[patch4]),
                        f"E2E breeches violated (speed={speed}, mode={mode}): O differed on patch!",
                    )
                    self.assertTrue(
                        torch.equal(out_on.C[:, patch_mask], out_l12.C[:, patch_mask]),
                        f"E2E breeches violated (speed={speed}, mode={mode}): C differed on patch!",
                    )

                    # Negative control: true occluded white post IS handed to scene end-to-end
                    _, ps3_on = _run_pipeline_capture_s3(
                        pipe, psrc, pair_k=1, s=0.5, preset="L12", overrides=ov
                    )
                    pcut = ps3_on.cuts_final[1]
                    post_handed = bool(
                        (pcut.opt6b_to_scene is not None and pcut.opt6b_to_scene[post_mask].any())
                        or ((~pcut.fg & ps3_l12.cuts_final[1].fg)[post_mask].any())
                    )
                    self.assertTrue(
                        post_handed,
                        f"E2E negative control failed (speed={speed}, mode={mode}): occluded white post NOT handed to scene!",
                    )

    def test_16_e2e_6n_border_exit_oob_s025_and_s075_mirrored(self) -> None:
        """P0-3(c): Border-exit OOB horse at BOTH s=0.25 (unmirrored) AND s=0.75 (MirroredSource)
        end-to-end through DejudderPipeline.run MUST stay protected (OOB is never evidence).
        Negative control: same-s in-frame occluded white post IS handed to scene.
        """
        pipe = DejudderPipeline(device=CPU, cache=None)
        ov = {"opt6b_piece_checks": False, "opt6n_borrow": True, "opt6n_thr": 0.5}

        cf_b, cr0_b, _, _, raw_b, _, horse_mask = _make_border_horse_fixture(speed=12)
        src_b_fwd = _make_e2e_source_from_cuts(raw_b, cf_b, cr0_b, "e2e_border_fwd")
        src_b_mir, _ = _mirror_source_and_cuts(raw_b, cf_b, cr0_b, k=1, source_id="e2e_border_mir")

        cf_n, cr0_n, _, _, raw_n, _, post_mask = _make_occluded_white_post_fixture(
            rider_speed=12, covered_frac=1.0, at_border=False
        )
        src_n_fwd = _make_e2e_source_from_cuts(raw_n, cf_n, cr0_n, "e2e_post_fwd")
        src_n_mir, _ = _mirror_source_and_cuts(raw_n, cf_n, cr0_n, k=1, source_id="e2e_post_mir")
        horse4 = ops.u2(horse_mask)

        for s_val, expect_mirrored, src_border, src_nc in (
            (0.25, False, src_b_fwd, src_n_fwd),
            (0.75, True, src_b_mir, src_n_mir),
        ):
            with self.subTest(s=s_val, mirrored=expect_mirrored):
                out_l12, s3_l12 = _run_pipeline_capture_s3(pipe, src_border, pair_k=1, s=s_val, preset="L12")
                self.assertEqual(out_l12.mirrored, expect_mirrored)
                self.assertTrue(
                    bool(s3_l12.cuts_final[1].fg[horse_mask].any()),
                    f"Precondition failed (s={s_val}): L12 cut dropped the border horse!",
                )
                out_on, s3_on = _run_pipeline_capture_s3(
                    pipe, src_border, pair_k=1, s=s_val, preset="L12", overrides=ov
                )
                self.assertEqual(out_on.mirrored, expect_mirrored)
                cut_on = s3_on.cuts_final[1]
                if cut_on.opt6b_to_scene is not None:
                    self.assertFalse(
                        bool(cut_on.opt6b_to_scene[horse_mask].any()),
                        f"E2E border horse violated (s={s_val}): OOB piece handed to scene!",
                    )
                self.assertTrue(
                    torch.equal(cut_on.fg[horse_mask], s3_l12.cuts_final[1].fg[horse_mask]),
                    f"E2E border horse violated (s={s_val}): fg changed on border horse!",
                )
                self.assertTrue(
                    torch.equal(out_on.O[horse4], out_l12.O[horse4]),
                    f"E2E border horse violated (s={s_val}): O differed on border horse!",
                )
                self.assertTrue(
                    torch.equal(out_on.C[:, horse_mask], out_l12.C[:, horse_mask]),
                    f"E2E border horse violated (s={s_val}): C differed on border horse!",
                )

                # Negative control: in-frame occluded white post at matching s
                _, ns3_l12 = _run_pipeline_capture_s3(pipe, src_nc, pair_k=1, s=s_val, preset="L12")
                _, ns3_on = _run_pipeline_capture_s3(
                    pipe, src_nc, pair_k=1, s=s_val, preset="L12", overrides=ov
                )
                ncut = ns3_on.cuts_final[1]
                nc_handed = bool(
                    (ncut.opt6b_to_scene is not None and ncut.opt6b_to_scene[post_mask].any())
                    or ((~ncut.fg & ns3_l12.cuts_final[1].fg)[post_mask].any())
                )
                self.assertTrue(
                    nc_handed,
                    f"E2E negative control failed (s={s_val}): occluded interior post NOT handed to scene!",
                )

    def test_17_e2e_6f_oob_and_black_bar_carried_break_pipeline(self) -> None:
        """P0-3(d): One-sided OOB & black-bar carried break (`opt6f_fold_rule=True, bend_smooth=False,
        opt2_black_bar=True`) end-to-end through DejudderPipeline.run:
        - 0.0 ULP (O, C) vs L12 on non-colliding/undecided regions.
        - `undecided_order_pct > 0` flows honestly into Station 7 `would_need_fallback_pct`.
        - Black bars are strictly excluded from undecided and fallback masks.
        Negative control: in-bounds unambiguous collision DOES change fr/idx vs L12.
        """
        pipe = DejudderPipeline(device=CPU, cache=None)
        ov_l12_bar = {"opt6f_fold_rule": False, "bend_smooth": False, "opt2_black_bar": True}
        ov_6f_bar = {"opt6f_fold_rule": True, "bend_smooth": False, "opt2_black_bar": True}

        src_oob, _, _ = _make_fold_black_bar_pipeline_source(
            x_break=54, v_left=(16.0, 0.0), v_right=(-4.0, 0.0), q_break_shift=-4, source_id="e2e_6f_oob_bar"
        )
        out_l12 = pipe.run(src_oob, pair_k=1, s=0.5, preset="L12", overrides=ov_l12_bar, bypass_cache_read=True)
        out_6f = pipe.run(src_oob, pair_k=1, s=0.5, preset="L12", overrides=ov_6f_bar, bypass_cache_read=True)

        self.assertIsNotNone(out_6f.bar4_eff)
        self.assertTrue(bool(out_6f.bar4_eff.any()), "Precondition failed: opt2_black_bar detected no black bars!")
        self.assertTrue(torch.equal(out_6f.O, out_l12.O), "E2E 6f OOB: O not 0.0 ULP vs L12!")
        self.assertTrue(torch.equal(out_6f.C, out_l12.C), "E2E 6f OOB: C not 0.0 ULP vs L12!")
        undec_pct = float(out_6f.unsure_breakdown.get("undecided_order_pct", 0.0))
        self.assertGreater(
            undec_pct,
            0.0,
            f"E2E 6f OOB: undecided_order_pct did not flow into Station 7 ({out_6f.unsure_breakdown})!",
        )
        self.assertGreaterEqual(
            float(out_6f.would_need_fallback_pct),
            undec_pct,
            "E2E 6f OOB: would_need_fallback_pct must include undecided_order_pct!",
        )
        self.assertFalse(
            bool(out_6f.unsure_parts4["undecided_order"][out_6f.bar4_eff].any()),
            "E2E 6f OOB: black bar pixels leaked into undecided_order mask!",
        )
        self.assertFalse(
            bool(out_6f.unsure_mask4[out_6f.bar4_eff].any()),
            "E2E 6f OOB: black bar pixels leaked into Station 7 fallback unsure_mask4!",
        )

        # Negative control: same velocities shifted in-bounds MUST decide (change fr or idx vs L12)
        src_in, _, _ = _make_fold_black_bar_pipeline_source(
            x_break=32, v_left=(16.0, 0.0), v_right=(-4.0, 0.0), q_break_shift=-4, source_id="e2e_6f_in_bar"
        )
        nc_l12 = pipe.run(src_in, pair_k=1, s=0.5, preset="L12", overrides=ov_l12_bar, bypass_cache_read=True)
        nc_6f = pipe.run(src_in, pair_k=1, s=0.5, preset="L12", overrides=ov_6f_bar, bypass_cache_read=True)
        self.assertTrue(
            (not torch.equal(nc_6f.fr, nc_l12.fr)) or (not torch.equal(nc_6f.idx, nc_l12.idx)),
            "E2E 6f negative control failed: in-bounds unambiguous collision failed to decide!",
        )

    # ------------------------------------------------------------------
    # 7. 4-Funnel Audit Remediation H-08: Localized Station 4 Borrowed Rim
    # ------------------------------------------------------------------
    def test_18_h08_station4_borrowed_rim_localized_zero_clobber_unrelated_object(self) -> None:
        """H-08: Borrowed-motion rim propagation in Station 4 (`station4_opt6b_hook` and standalone
        `station4_opt6n_hook`) MUST stay localized to the borrowed patch's immediate exterior rim
        and MUST NEVER run global `ops.fill(..., fg_eff.float(), 1e-3)` across the entire frame,
        which clobbers Station 4's smooth exterior rim extension around unrelated foreground objects.

        Same-input negative control (Rule 3): prove naive global `ops.fill(ma_new, fg_eff.float(), 1e-3)`
        clobbers unrelated Object 2's exterior rim (`max abs diff > 0.5`) on the exact same tensors.
        """
        H, W = 64, 96
        grid = ops.get_grid(H, W, CPU)

        # Two spatially well-separated foreground objects:
        #   - Object 1 (left): body [20:44, 6:16] + Station 3 borrowed patch b_mask [24:40, 16:25]
        #   - Object 2 (right, 43 px away): [16:48, 68:88] with 5-px smooth bending exterior rim
        obj1_body = torch.zeros((H, W), dtype=torch.bool)
        obj1_body[20:44, 6:16] = True
        b_mask = torch.zeros((H, W), dtype=torch.bool)
        b_mask[24:40, 16:25] = True
        obj1_mask = obj1_body | b_mask

        # Exterior rim 1-2 px immediately adjacent to b_mask's exposed right border (outside fg_eff)
        b_rim_adj = torch.zeros((H, W), dtype=torch.bool)
        b_rim_adj[26:38, 25:27] = True

        obj2_mask = torch.zeros((H, W), dtype=torch.bool)
        obj2_mask[16:48, 68:88] = True
        obj2_rim = ops.mx(obj2_mask, 5) & (~obj2_mask)

        fg_k = obj1_mask | obj2_mask
        fg_k1 = obj1_body | obj2_mask

        # Geometric preconditions
        self.assertFalse(bool((obj1_mask & obj2_mask).any()))
        self.assertFalse(bool((b_rim_adj & fg_k).any()))
        self.assertFalse(bool((obj2_rim & fg_k).any()))
        self.assertFalse(bool((b_rim_adj & obj2_rim).any()))

        # Station 3 borrowed velocity on Object 1's patch
        bma = torch.zeros((2, H, W), dtype=torch.float32)
        bmb = torch.zeros((2, H, W), dtype=torch.float32)
        bma[0, b_mask] = 14.0
        bma[1, b_mask] = 2.0
        bmb[0, b_mask] = -14.0
        bmb[1, b_mask] = -2.0

        # Pre-hook Station 4 motion field:
        #   - Default/stale background & pre-hook b_mask / b_rim_adj: (+1.0, -3.0) / (-1.0, +3.0)
        #   - Object 1 body: (+14.0, +2.0) / (-14.0, -2.0)
        #   - Object 2 interior + custom 5-px smooth bending exterior rim:
        #     ma = (-10.0 + 0.5*dy, +6.0 + 0.2*dx), mb = -ma
        init_ma = torch.zeros((2, H, W), dtype=torch.float32)
        init_mb = torch.zeros((2, H, W), dtype=torch.float32)
        init_ma[0] = 1.0
        init_ma[1] = -3.0
        init_mb[0] = -1.0
        init_mb[1] = 3.0

        init_ma[0, obj1_body] = 14.0
        init_ma[1, obj1_body] = 2.0
        init_mb[0, obj1_body] = -14.0
        init_mb[1, obj1_body] = -2.0

        dy = grid.Y - 32.0
        dx = grid.X - 78.0
        obj2_zone = obj2_mask | obj2_rim
        init_ma[0, obj2_zone] = (-10.0 + 0.5 * dy)[obj2_zone]
        init_ma[1, obj2_zone] = (6.0 + 0.2 * dx)[obj2_zone]
        init_mb[0, obj2_zone] = (10.0 - 0.5 * dy)[obj2_zone]
        init_mb[1, obj2_zone] = (-6.0 - 0.2 * dx)[obj2_zone]

        init_ma_2 = init_ma.clone()
        init_mb_2 = init_mb.clone()

        target_a = torch.tensor([14.0, 2.0], dtype=torch.float32)[:, None]
        target_b = torch.tensor([-14.0, -2.0], dtype=torch.float32)[:, None]

        # Non-triviality preconditions: pre-hook b_mask & b_rim_adj do NOT already hold borrowed motion
        self.assertGreater(float((init_ma[:, b_mask] - target_a).abs().max().item()), 10.0)
        self.assertGreater(float((init_ma[:, b_rim_adj] - target_a).abs().max().item()), 10.0)
        self.assertGreater(float((init_mb[:, b_rim_adj] - target_b).abs().max().item()), 10.0)

        # Mandatory same-input negative control (Rule 3):
        # Naive global ops.fill(ma_new, fg_eff.float(), 1e-3) DOES clobber Object 2's exterior rim!
        naive_ma_in = torch.where(b_mask[None], bma, init_ma)
        naive_mb_in = torch.where(b_mask[None], bmb, init_mb)
        naive_ma_global = torch.where(fg_k[None], naive_ma_in, ops.fill(naive_ma_in, fg_k.float(), 1e-3))
        naive_mb_global = torch.where(fg_k[None], naive_mb_in, ops.fill(naive_mb_in, fg_k.float(), 1e-3))
        nc_diff_ma = float((naive_ma_global[:, obj2_rim] - init_ma[:, obj2_rim]).abs().max().item())
        nc_diff_mb = float((naive_mb_global[:, obj2_rim] - init_mb[:, obj2_rim]).abs().max().item())
        self.assertGreater(
            nc_diff_ma,
            0.5,
            f"Negative control failed: global ops.fill did not clobber Object 2 exterior rim ma (diff={nc_diff_ma:.4f})",
        )
        self.assertGreater(
            nc_diff_mb,
            0.5,
            f"Negative control failed: global ops.fill did not clobber Object 2 exterior rim mb (diff={nc_diff_mb:.4f})",
        )

        # Build clean, contract-valid FrameSource, FrameCutState, MotionInOutput, TimeOutput
        bg_Y, bg_UV = _make_textured_bg(H, W, seed=308)
        frames = {i: _pack_frame(bg_Y, bg_UV) for i in (0, 1, 2, 3)}
        vel_z = {i: torch.zeros((2, H, W), dtype=torch.float32) for i in (0, 1, 2, 3)}
        raw_pairs, trust_pairs = _build_FG_from_half_vel(vel_z, vel_z, 0, 3)
        cam_pairs = _zero_cam_pairs(0, 3, grid.HC, grid.WC)
        src = SyntheticSource(frames, raw_pairs, trust_pairs, cam_pairs, source_id="h08_two_objects")

        zero_w = torch.zeros((2, grid.HC, grid.WC), dtype=torch.float32)
        S4 = ops.u2(torch.arange(H * W, dtype=torch.int64).reshape(H, W))

        def _make_cut(fi: int, fg_m: torch.Tensor, with_borrow: bool) -> FrameCutState:
            va_i = init_ma.clone()
            vb_i = init_mb.clone()
            if with_borrow:
                va_i = torch.where(b_mask[None], bma, va_i)
                vb_i = torch.where(b_mask[None], bmb, vb_i)
            P_i = ops.OwnerData(
                va=va_i,
                vb=vb_i,
                trust=torch.full((H, W), 3.0, dtype=torch.float32),
                S4=S4.clone(),
                D=torch.zeros((1, 1, grid.HC, grid.WC), dtype=torch.float32),
                a=va_i[:, 2::4, 2::4][None].clone(),
                b=vb_i[:, 2::4, 2::4][None].clone(),
                n=1,
                ej=torch.zeros((H, W), dtype=torch.float32),
                ek=torch.zeros((H, W), dtype=torch.float32),
                s=6.0,
                q=torch.ones((grid.HC, grid.WC), dtype=torch.float32),
                wa=zero_w.clone(),
                wb=zero_w.clone(),
                bad4=None,
            )
            d_s = torch.minimum(va_i.norm(dim=0), vb_i.norm(dim=0)).half()
            T_s = torch.full((H, W), float(ops.PLAIN_D0["tol"]), dtype=torch.float16)
            e_s = torch.zeros((H, W), dtype=torch.float16)
            return FrameCutState(
                frame_idx=fi,
                owner_map=P_i,
                fg=fg_m.clone(),
                fg4_pre_pull=ops.u2(fg_m),
                zone=ops.mx(fg_m, ops.PLAIN_D0["zone"]),
                un=torch.zeros((H, W), dtype=torch.bool),
                bar=torch.zeros((H, W), dtype=torch.bool),
                barp=0.0,
                wa=torch.zeros((2, H, W), dtype=torch.float32),
                wb=torch.zeros((2, H, W), dtype=torch.float32),
                sc=6.0,
                unk=torch.zeros((H, W), dtype=torch.bool),
                mats=(d_s, T_s, e_s, P_i.trust.half(), va_i.clone(), vb_i.clone()),
                low="",
                borrowed_mask=b_mask.clone() if with_borrow else None,
                borrowed_ma=bma.clone() if with_borrow else None,
                borrowed_mb=bmb.clone() if with_borrow else None,
            )

        motion_in = MotionInOutput(
            motion_source="raw",
            opt4_active=False,
            opt4_scale=1.0,
            opt4_hold=False,
            raw_pairs=raw_pairs,
            trust_pairs=trust_pairs,
            walls={i: (zero_w.clone(), zero_w.clone()) for i in (0, 1, 2, 3)},
            camera_status={i: "stored_cam" for i in (0, 1, 2, 3)},
        )
        time_out = TimeOutput(1, 0.5, 0.5, False, 1, None, "direct", 4.0, 24.0, (0, 1, 2, 3))

        for label, hook_fn, sw_ov in (
            ("station4_opt6b_hook", station4_opt6b_hook, {"opt6b_piece_checks": True, "opt6n_borrow": False}),
            (
                "station4_opt6n_hook_standalone",
                station4_opt6n_hook,
                {"opt6b_piece_checks": False, "opt6n_borrow": True},
            ),
        ):
            with self.subTest(hook=label):
                cuts_final = {
                    1: _make_cut(1, fg_k, with_borrow=True),
                    2: _make_cut(2, fg_k1, with_borrow=False),
                }
                cuts_r0 = {
                    0: _make_cut(0, fg_k1, with_borrow=False),
                    1: _make_cut(1, fg_k, with_borrow=False),
                    2: _make_cut(2, fg_k1, with_borrow=False),
                    3: _make_cut(3, fg_k1, with_borrow=False),
                }
                things_out = ThingsOrderOutput(cuts_final=cuts_final, cuts_round0=cuts_r0)
                motions = {
                    1: FrameThingMotion(1, init_ma.clone(), init_mb.clone(), [], 0.0),
                    2: FrameThingMotion(2, init_ma_2.clone(), init_mb_2.clone(), [], 0.0),
                }
                sw = self._sw(**sw_ov)
                diag = hook_fn(motions, things_out, motion_in, time_out, src, sw, grid)
                self.assertIsInstance(diag, dict, f"{label}: hook must return a diagnostics dict")
                self.assertFalse(bool(diag.get("skipped", False)), f"{label}: hook unexpectedly skipped: {diag}")
                self.assertFalse(
                    bool(diag.get("bundled_with_opt6b", False)),
                    f"{label}: hook unexpectedly deferred as bundled: {diag}",
                )

                # 1. Inside b_mask: exact 0.0 ULP restoration of borrowed_ma / borrowed_mb
                self.assertTrue(
                    torch.equal(motions[1].ma[:, b_mask], bma[:, b_mask]),
                    f"{label}: motions[1].ma inside b_mask did not match borrowed_ma bit-for-bit!",
                )
                self.assertTrue(
                    torch.equal(motions[1].mb[:, b_mask], bmb[:, b_mask]),
                    f"{label}: motions[1].mb inside b_mask did not match borrowed_mb bit-for-bit!",
                )

                # 2. Immediately adjacent exterior rim around b_mask (1-2 px outside fg_eff):
                #    receives Object 1's borrowed velocity (proving local rim propagation works!)
                rim_err_a = float((motions[1].ma[:, b_rim_adj] - target_a).abs().max().item())
                rim_err_b = float((motions[1].mb[:, b_rim_adj] - target_b).abs().max().item())
                self.assertLessEqual(
                    rim_err_a,
                    1.5,
                    f"{label}: adjacent exterior rim of b_mask did not receive borrowed ma (+14, +2); max_err={rim_err_a:.4f}",
                )
                self.assertLessEqual(
                    rim_err_b,
                    1.5,
                    f"{label}: adjacent exterior rim of b_mask did not receive borrowed mb (-14, -2); max_err={rim_err_b:.4f}",
                )

                # 3. Unrelated Object 2's exterior rim (outside fg_eff, far from b_mask):
                #    MUST remain 0.0 ULP bit-identical to pre-hook Station 4 motion!
                obj2_rim_diff_a = float((motions[1].ma[:, obj2_rim] - init_ma[:, obj2_rim]).abs().max().item())
                obj2_rim_diff_b = float((motions[1].mb[:, obj2_rim] - init_mb[:, obj2_rim]).abs().max().item())
                self.assertTrue(
                    torch.equal(motions[1].ma[:, obj2_rim], init_ma[:, obj2_rim]),
                    f"{label} (H-08): unrelated Object 2 exterior rim ma clobbered! max_abs_diff={obj2_rim_diff_a:.6f}",
                )
                self.assertTrue(
                    torch.equal(motions[1].mb[:, obj2_rim], init_mb[:, obj2_rim]),
                    f"{label} (H-08): unrelated Object 2 exterior rim mb clobbered! max_abs_diff={obj2_rim_diff_b:.6f}",
                )

                # Interior of Object 2, non-borrowed body of Object 1, and untouched frame k+1 stay 0.0 ULP
                self.assertTrue(torch.equal(motions[1].ma[:, obj2_mask], init_ma[:, obj2_mask]))
                self.assertTrue(torch.equal(motions[1].mb[:, obj2_mask], init_mb[:, obj2_mask]))
                self.assertTrue(torch.equal(motions[1].ma[:, obj1_body], init_ma[:, obj1_body]))
                self.assertTrue(torch.equal(motions[1].mb[:, obj1_body], init_mb[:, obj1_body]))
                self.assertTrue(torch.equal(motions[2].ma, init_ma_2))
                self.assertTrue(torch.equal(motions[2].mb, init_mb_2))


if __name__ == "__main__":
    unittest.main()
