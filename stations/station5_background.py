"""station5_background.py: Station 5 — Background.

Fixed invariants:
  - Clean background assembled from up to four film frames (A=k, B=k+1, K=k-1, N=k+2) using its own motion.
  - Excludes thing interiors and outline blur skirts (`zone`).
  - Also prepares the clean background at frame k's own moment (`skipA=True`) for Station 6 rim exchange.

Switches owned by Station 5 (and ONLY Station 5):
  - `bg_frame_agreement`: bool (two agreeing background frames outvote an odd third frame)
  - `bg_covered_stays_bg`: bool (places covered by a thing in every neighbour stay background as low-priority fallback)
"""
from __future__ import annotations

from typing import Any, Dict, Optional, Sequence, Tuple
import torch
import torch.nn.functional as Fn

from contracts import (
    BackgroundOutput,
    FRAME_FETCH_THING_BG,
    FrameCutState,
    FrameFetchVisibility,
    MotionInOutput,
    RepairedFrameMotion,
    ThingsOrderOutput,
    TimeOutput,
)
import ops
from stations.frame_fetch import fetch_frame_place


def _bg_motion_for_cut(
    cut_s: FrameCutState,
    rep: Optional[RepairedFrameMotion],
    o: Dict[str, Any],
) -> Tuple[torch.Tensor, torch.Tensor, bool]:
    """Compute clean background motion (ba, bb), optionally plugging in frozen_M repaired bg motion."""
    if cut_s.override_ba is not None and cut_s.override_bb is not None:
        ba = cut_s.override_ba.to(cut_s.wa.device)
        bb = cut_s.override_bb.to(cut_s.wb.device)
    else:
        _, T_f, _, _, _, _ = [q.float() for q in cut_s.mats]
        bg = (~cut_s.zone).float()
        ba, bb = [
            w_ + ops.calm(v_ - w_, bg * ((v_ - w_).norm(dim=0) < T_f * 1.5), o)
            for w_, v_ in ((cut_s.wa, cut_s.owner_map.va), (cut_s.wb, cut_s.owner_map.vb))
        ]
    repaired_used = False
    if rep is not None and ("other motion" not in cut_s.low):
        T = rep.thing_map.to(ba.device)
        un = rep.un_scene.to(ba.device)
        bg_bool = ~cut_s.zone
        if rep.a is not None:
            v, on = rep.a[0].to(ba.device), rep.a[1].to(ba.device)
            g = (on & (T == 0) & (~un) & bg_bool).float()
            ba = torch.where(g[None] > 0, v, cut_s.wa + ops.fill(v - cut_s.wa, g, 0.02))
            repaired_used = True
        if rep.b is not None:
            v, on = rep.b[0].to(bb.device), rep.b[1].to(bb.device)
            g = (on & (T == 0) & (~un) & bg_bool).float()
            bb = torch.where(g[None] > 0, v, cut_s.wb + ops.fill(v - cut_s.wb, g, 0.02))
            repaired_used = True
    return ba, bb, repaired_used


def _assemble_background(
    eff_source: Any,
    A_c: FrameCutState,
    B_c: FrameCutState,
    K_c: Optional[FrameCutState],
    N_c: Optional[FrameCutState],
    A_ba: torch.Tensor,
    A_bb: torch.Tensor,
    B_ba: torch.Tensor,
    s_t: float,
    skipA: bool,
    use_agree: bool,
    use_covered_stays_bg: bool,
    grid: ops.Grid,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, float, torch.Tensor]:
    """Assemble clean background at moment `s_t` (exact frozen_L12 plain.py:background).

    Each candidate film frame is queried through the shared single-frame unit
    `fetch_frame_place(..., fetch_picture=False)`. Multi-frame agreement voting
    (`bg_frame_agreement`) and choosing which single frame wins (`VAL -> LAST` + hole fill)
    stay strictly in Station 5.
    """
    H, W = grid.H, grid.W
    x, y = ops.back(A_ba, s_t, grid)
    fr = torch.full((2 * H, 2 * W), -1, device=device)
    id_ = torch.zeros_like(fr)

    k = A_c.frame_idx
    cuts_map: Dict[int, FrameCutState] = {k: A_c, B_c.frame_idx: B_c}
    if K_c is not None:
        cuts_map[K_c.frame_idx] = K_c
    if N_c is not None:
        cuts_map[N_c.frame_idx] = N_c
    fwd_motion: Dict[int, torch.Tensor] = {k: A_ba, B_c.frame_idx: B_ba}
    bwd_motion: Dict[int, torch.Tensor] = {k: A_bb}

    candidates = [(0, k), (1, B_c.frame_idx)]
    if K_c is not None:
        candidates.append((2, K_c.frame_idx))
    if N_c is not None:
        candidates.append((3, N_c.frame_idx))

    VAL = []
    LAST = []
    for n, f_idx in candidates:
        if skipA and n == 0:
            continue
        res = fetch_frame_place(
            f_idx,
            anchor_frame_idx=k,
            moment=s_t,
            thing=FRAME_FETCH_THING_BG,
            place=None,
            eff_source=eff_source,
            cuts=cuts_map,
            fwd_motion=fwd_motion,
            bwd_motion=bwd_motion,
            grid=grid,
            device=device,
            part_pixel=False,
            fetch_picture=False,
            anchor_xy_half=(x, y),
        )
        ok = res.visibility == int(FrameFetchVisibility.VISIBLE)
        clean = ok & (res.trust >= 0.75)
        uncertain = (ok & (res.trust < 0.75)) if use_covered_stays_bg else None
        flat_q = res.flat_idx
        px_half = res.position_x4.mul_(0.5)
        py_half = res.position_y4.mul_(0.5)
        del res, ok
        if uncertain is not None:
            LAST.append((n, uncertain, flat_q, None))
        I_c = eff_source.frame(f_idx)[2].to(device)
        soft_sample = ops.bil(ops.soft3(I_c), px_half, py_half)[:, ::2, ::2]
        del px_half, py_half, I_c
        VAL.append((n, clean, flat_q, soft_sample))

    odd_pct = 0.0
    odd_mask_h = torch.zeros((H, W), dtype=torch.bool, device=device)
    if use_agree and len(VAL) > 2:
        sc = max(A_c.sc, B_c.sc)
        near_ = lambda a, b: Fn.avg_pool2d(((a - b).abs() * grid.WT).sum(0)[None, None], 5, 1, 2)[0, 0] < 1.5 * sc
        lo = lambda z: z[::2, ::2]
        bad = [torch.zeros(H, W, dtype=torch.bool, device=device) for _ in VAL]
        for a_ in range(len(VAL)):
            q_idx = [z for z in range(len(VAL)) if z != a_]
            for u_ in range(len(q_idx)):
                for w_ in range(u_ + 1, len(q_idx)):
                    c1, c2 = q_idx[u_], q_idx[w_]
                    g_m = lo(VAL[a_][1] & VAL[c1][1] & VAL[c2][1])
                    bad[a_] |= g_m & near_(VAL[c1][3], VAL[c2][3]) & ~near_(VAL[a_][3], VAL[c1][3]) & ~near_(VAL[a_][3], VAL[c2][3])
        odd_mask_h = torch.stack(bad).any(0)
        odd_pct = float(odd_mask_h.float().mean()) * 100.0
        VAL = [(n, ok & ~ops.u2(bd), q, v) for (n, ok, q, v), bd in zip(VAL, bad)]

    for n, ok, q, _ in VAL + LAST:
        ok = ok & (fr < 0)
        fr = torch.where(ok, n, fr)
        id_ = torch.where(ok, q, id_)

    seen = fr >= 0
    iy, ix = torch.nonzero(~seen, as_tuple=True)
    if len(iy) > 0:
        w = ops.bil(A_ba, (ix[None] + 0.5) / 2, (iy[None] + 0.5) / 2)[:, 0]
        u = w / w.norm(dim=0).clamp(min=1)
        bc = torch.full(iy.shape, 1e9, device=device)
        f2 = torch.full_like(iy, -1)
        i2 = torch.zeros_like(iy)
        for r in (8, 16, 32, 64, 128, 256):
            for j, i_ in ops.N8:
                y0, x0 = iy + j * r, ix + i_ * r
                ins = (y0 >= 0) & (y0 < 2 * H) & (x0 >= 0) & (x0 < 2 * W)
                f_v = torch.where(ins, ops.rd4(fr, x0, y0), -1)
                c_v = r * (2 - (u[0] * i_ + u[1] * j).abs() / ((i_ * i_ + j * j) ** 0.5))
                g_m = (f_v >= 0) & (c_v < bc)
                bc = torch.where(g_m, c_v, bc)
                f2 = torch.where(g_m, f_v, f2)
                i2 = torch.where(g_m, ops.rd4(id_, x0, y0), i2)
        fr = fr.clone()
        id_ = id_.clone()
        fr[iy, ix] = f2
        id_[iy, ix] = i2

    return fr, id_, seen, odd_pct, odd_mask_h


def run_station5_background(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    things_out: ThingsOrderOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> BackgroundOutput:
    """Station 5: build clean background motion and up-to-4-frame background plate."""
    o = dict(ops.PLAIN_D0)
    use_agree = bool(switches.get("bg_frame_agreement", True))
    use_covered = bool(switches.get("bg_covered_stays_bg", True))

    k = time_out.pair_k
    s = time_out.s_eff
    fr_ = lambda idx: tuple(t.to(device) for t in eff_source.frame(idx)) if eff_source.lo <= idx <= eff_source.hi else None
    A = fr_(k)
    B = fr_(k + 1)
    assert A is not None and B is not None
    F4 = [A, B, fr_(k - 1), fr_(k + 2)]

    H, W = A[2].shape[-2:]
    grid = ops.get_grid(H, W, device)

    A_c = things_out.cuts_final[k]
    B_c = things_out.cuts_final[k + 1]
    K_c = things_out.cuts_round0.get(k - 1)
    N_c = things_out.cuts_round0.get(k + 2)

    rep_k = motion_in.repaired.get(k) if motion_in.repaired is not None else None
    rep_k1 = motion_in.repaired.get(k + 1) if motion_in.repaired is not None else None

    ba_k, bb_k, rep_used_k = _bg_motion_for_cut(A_c, rep_k, o)
    ba_k1, bb_k1, rep_used_k1 = _bg_motion_for_cut(B_c, rep_k1, o)

    fb, ib, seen, odd_pct, odd_mask_h = _assemble_background(
        eff_source, A_c, B_c, K_c, N_c, ba_k, bb_k, ba_k1, s, False, use_agree, use_covered, grid, device
    )
    O_bg, C_bg = ops.fetch(F4, fb, ib, grid)

    # Also build clean background at frame k's own moment (skipA=True) for Station 6 rim exchange
    f0, i0, s0, _, _ = _assemble_background(
        eff_source, A_c, B_c, K_c, N_c, ba_k, bb_k, ba_k1, 0.0, True, use_agree, use_covered, grid, device
    )
    Wo_Y0, Wo_C0 = ops.fetch(F4, f0, i0, grid)

    return BackgroundOutput(
        ba_k=ba_k,
        bb_k=bb_k,
        ba_k1=ba_k1,
        bb_k1=bb_k1,
        fb=fb,
        ib=ib,
        seen=seen,
        O_bg=O_bg,
        C_bg=C_bg,
        Wo_Y0=Wo_Y0,
        Wo_C0=Wo_C0,
        Wo_seen=s0,
        odd_frame_pct=odd_pct,
        odd_frame_mask=odd_mask_h,
        repaired_bg_applied=bool(rep_used_k or rep_used_k1),
        diagnostics={
            "bg_seen_pct": round(100.0 * float(seen.float().mean()), 3),
            "odd_frame_pct": round(odd_pct, 3),
            "bg_frame_agreement": use_agree,
            "bg_covered_stays_bg": use_covered,
            "repaired_bg_applied": bool(rep_used_k or rep_used_k1),
        },
    )
