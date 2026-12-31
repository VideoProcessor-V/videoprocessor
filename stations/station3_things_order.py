"""station3_things_order.py: Station 3 — Things and order.

Fixed invariants:
  - Owner map per film frame (loaded read-only when stored or built on the fly via ops.build_owner_frame).
  - Pairwise front/behind order per pair of things (`P.D`, `P.q`).
  - Thing vs background cut (`fg`, `fg4_pre_pull`, `zone`, `un`, `wa`, `wb`, `mats`).
  - Zero per-pixel modifications in L12 preset (exact bit-for-bit match to frozen_L12).

Switches owned by Station 3 (and ONLY Station 3):
  - `opt6b_piece_checks`: bool (clean Station 3 hook ready for Hand-over B drop-in)
  - `opt6f_fold_rule`: bool (clean Station 3 hook ready for Hand-over B drop-in)
  - `opt6n_borrow`: bool (clean Station 3 hook ready for Hand-over B drop-in)
  - `opt3_water_alone`: bool (wide-area incoherent motion stays as base F, via opt3_water.py)
  - `opt3_scale`: float (monotonic +-30% sensitivity scale)
  - `opt3_hold`: bool (separate Rule-2 fallback switch)

NOTE: `opt6_v5c_check_a` is state='out' in settings.json; its code is REMOVED and NEVER imported.
"""
from __future__ import annotations

import copy
from typing import Any, Callable, Dict, Optional, Tuple
import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

from contracts import FrameCutState, MotionInOutput, ThingsOrderOutput, TimeOutput
import ops

# Clean documented Station 3 hook registry for Hand-over B (6b / 6f / 6n drop-in).
# Signature of each hook callable:
#   hook_fn(cuts_final, cuts_round0, motion_in, time_out, eff_source, switches, grid) -> Dict[str, Any]
# Hooks mutate or return updated cut fields cleanly and return a diagnostics dict.
STATION3_HOOKS: Dict[str, Optional[Callable[..., Dict[str, Any]]]] = {
    "opt6b_piece_checks": None,
    "opt6f_fold_rule": None,
    "opt6n_borrow": None,
}


def register_station3_hook(name: str, fn: Callable[..., Dict[str, Any]]) -> None:
    """Register a Hand-over B Station 3 hook implementation for 6b / 6f / 6n."""
    if name not in STATION3_HOOKS:
        raise KeyError(f"Unknown Station 3 hook {name!r}; valid hooks={list(STATION3_HOOKS)}")
    STATION3_HOOKS[name] = fn


def _try_autoload_opt6b_hook() -> None:
    """If a drop-in dj-base/stations/opt6b_hook.py is added for Hand-over B, auto-register it."""
    if all(v is not None for v in STATION3_HOOKS.values()):
        return
    try:
        import stations.opt6b_hook as hook_mod  # type: ignore[import-not-found]
    except ModuleNotFoundError as exc:
        if exc.name != "stations.opt6b_hook":
            raise
        return
    if hasattr(hook_mod, "register"):
        hook_mod.register(register_station3_hook)


def _compute_bg_motion_from_cut(
    fg: torch.Tensor,
    bar: torch.Tensor,
    barp: float,
    e: torch.Tensor,
    T: torch.Tensor,
    wa: torch.Tensor,
    wb: torch.Tensor,
    P_va: torch.Tensor,
    P_vb: torch.Tensor,
    o: Dict[str, Any],
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Compute exclusion zone and clean background motion (ba, bb) (exact frozen_L12 Cut.rest lines 43-46)."""
    z = ops.mx(fg, o["zone"])
    bad = e > 1.5
    for _ in range(o["far"]):
        z = z | (ops.mx(z, 1) & bad)
    z = z | ops.mx(bar, 2) if barp else z
    bg = (~z).float()
    ba, bb = [
        w_ + ops.calm(v_ - w_, bg * ((v_ - w_).norm(dim=0) < T * 1.5), o)
        for w_, v_ in ((wa, P_va), (wb, P_vb))
    ]
    return z, ba, bb


class _Opt4VAdapter:
    """Reusable FrameSource adapter so opt4_unsure._frame_opt4_cached hits across adjacent stencil frames."""

    def __init__(self, eff_source: Any, motion_in: MotionInOutput, device: torch.device):
        self._eff_source = eff_source
        self._motion_in = motion_in
        self._dev = device
        self.lo = eff_source.lo
        self.hi = eff_source.hi
        self.trust_pairs = motion_in.trust_pairs

    def frame(self, idx: int):
        Y, U, Ih = self._eff_source.frame(idx)
        return Y.to(self._dev), U.to(self._dev), Ih.to(self._dev)

    def raw(self, idx: int):
        return self._motion_in.raw_pairs.get(idx)


def _build_owner_map_for_frame(
    eff_source: Any,
    i: int,
    motion_in: MotionInOutput,
    owner_cache: Dict[int, ops.OwnerData],
    grid: ops.Grid,
    device: torch.device,
    opt4_v_proxy: Optional[_Opt4VAdapter] = None,
) -> Optional[ops.OwnerData]:
    """Obtain owner map for effective frame `i` (loaded from stored map or computed via ops)."""
    if i < eff_source.lo or i > eff_source.hi:
        return None
    if i in owner_cache:
        return owner_cache[i]

    # Fast path: precomputed owner map (exact frozen_L12 own_plain.ready)
    stored = eff_source.stored_owner_map(
        i, opt4_active=motion_in.opt4_active, opt4_scale=motion_in.opt4_scale
    )
    if stored is not None:
        P_base = ops.owner_from_stored(stored, device)
        P_out = ops.flip_owner(P_base) if getattr(eff_source, "mirrored", False) else P_base
        owner_cache[i] = P_out
        return P_out

    # Option 4 path: unsure matcher cells receive strictly 0.0 vote inside _FrameOpt4
    if motion_in.opt4_active:
        import ext_modules

        from stations.station2_motion_in import _resolve_wall_for_frame

        opt4_mod = ext_modules.load_opt4(grid.H, grid.W, device)
        va_proxy = opt4_v_proxy if opt4_v_proxy is not None else _Opt4VAdapter(eff_source, motion_in, device)
        opt4_wall_cache: Dict[int, Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor], str]] = {}

        def walls_fn(_v, idx: int):
            if idx < eff_source.lo or idx > eff_source.hi:
                return (None, None)
            if idx in motion_in.walls:
                return motion_in.walls[idx]
            wa_t, wb_t, _ = _resolve_wall_for_frame(
                eff_source, idx, motion_in.raw_pairs, opt4_wall_cache, grid.HC, grid.WC, device
            )
            return (wa_t, wb_t)
        o4_dict = {
            **ops.OWN_PLAIN_D0,
            "opt4": 1,
            "opt4_scale": motion_in.opt4_scale,
            "opt4_hold": int(motion_in.opt4_hold),
        }
        P_opt4 = opt4_mod.ready_opt4(
            va_proxy,
            i,
            None,
            o4_dict,
            None,
            None,
            lambda z: ops.owner_from_stored(z, device),
            ops.flip_owner,
            walls_fn,
            "",
            "",
        )
        owner_cache[i] = P_opt4
        return P_opt4

    # On-the-fly L12 owner map computation (exact frozen_L12 own_plain.ready_)
    from stations.station2_motion_in import _resolve_wall_for_frame

    frame_cache: Dict[int, ops.OwnerData] = {}
    extra_wall_cache: Dict[int, Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor], str]] = {}

    def _get_raw_pair(p_idx: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        rp = motion_in.raw_pairs.get(p_idx)
        if rp is None and eff_source.lo <= p_idx and p_idx + 1 <= eff_source.hi:
            r_raw = eff_source.raw_motion(p_idx, opt4_unsure_no_vote=motion_in.opt4_active)
            if r_raw is not None:
                rp = (r_raw[0].to(device), r_raw[1].to(device))
        return rp

    def _frame_raw(idx: int) -> Optional[ops.OwnerData]:
        if idx < eff_source.lo or idx > eff_source.hi:
            return None
        if idx not in frame_cache:
            f_i = eff_source.frame(idx)
            f_n = eff_source.frame(idx + 1) if idx + 1 <= eff_source.hi else None
            f_p = eff_source.frame(idx - 1) if idx - 1 >= eff_source.lo else None
            nx = _get_raw_pair(idx)
            pv = _get_raw_pair(idx - 1)
            if idx in motion_in.walls:
                w_pair = motion_in.walls[idx]
            else:
                wa_t, wb_t, _ = _resolve_wall_for_frame(
                    eff_source, idx, motion_in.raw_pairs, extra_wall_cache, grid.HC, grid.WC, device
                )
                w_pair = (wa_t, wb_t)
            frame_cache[idx] = ops.build_owner_frame(
                idx,
                f_i[2].to(device),
                f_i[0].to(device),
                None if f_n is None else f_n[2].to(device),
                None if f_n is None else f_n[0].to(device),
                None if f_p is None else f_p[2].to(device),
                None if f_p is None else f_p[0].to(device),
                nx,
                pv,
                w_pair,
                grid,
            )
        return frame_cache[idx]

    do_o = ops.OWN_PLAIN_D0
    P = _frame_raw(i)
    if P is not None:
        nb = lambda idx: (_frame_raw(idx), _frame_raw(idx + 1), _frame_raw(idx - 1))
        ops.owner_order(*nb(i), grid)
        for _ in range(do_o["again"]):
            ops.owner_again(P, _frame_raw(i + 1), _frame_raw(i - 1), grid)
            ops.owner_order(*nb(i), grid)
        if do_o["carry"]:
            for idx_nb in (i - 1, i + 1):
                q = _frame_raw(idx_nb)
                if q is not None and not hasattr(q, "na"):
                    ops.owner_order(*nb(idx_nb), grid)
            ops.owner_finish(P, grid, ((_frame_raw(i + 1), 1), (_frame_raw(i - 1), -1)))
        P.S4 = (
            ops.owner_fine(P, grid)
            if do_o["fine"]
            else ops.u2(torch.arange(grid.H * grid.W, device=device).reshape(grid.H, grid.W))
        )
        P.bad4 = None
        P.done = 1
    owner_cache[i] = P
    return P


def _round0_cut(
    eff_source: Any,
    i: int,
    motion_in: MotionInOutput,
    owner_cache: Dict[int, ops.OwnerData],
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
    opt4_v_proxy: Optional[_Opt4VAdapter] = None,
    switches: Optional[Dict[str, Any]] = None,
) -> FrameCutState:
    """Build initial Cut(V, i, o) matching frozen_L12 plain.py:Cut.__init__ bit-for-bit."""
    H, W = grid.H, grid.W
    P = _build_owner_map_for_frame(
        eff_source, i, motion_in, owner_cache, grid, device, opt4_v_proxy=opt4_v_proxy
    )
    assert P is not None, f"Owner map unavailable for frame {i}"

    Yf = eff_source.frame(i)[:2]
    Yf = (Yf[0].to(device), Yf[1].to(device))
    I_h = eff_source.frame(i)[2].to(device)
    sc = float(P.s if hasattr(P, "s") else P.P.s)
    if i not in motion_in.walls:
        raise RuntimeError(
            f"Missing camera/wall entry in motion_in.walls for existing frame {i} "
            f"(eff bounds [{eff_source.lo}, {eff_source.hi}], walls keys={sorted(motion_in.walls.keys())}); "
            "refusing silent motion=0 fallback."
        )
    wa_cell, wb_cell = motion_in.walls[i]
    tr = (P.trust if hasattr(P, "trust") else P.P.trust).float()
    ej = (P.ej if hasattr(P, "ej") else P.P.ej).float()
    ek = (P.ek if hasattr(P, "ek") else P.P.ek).float()
    unk = torch.isnan(torch.fmin(ej, ek))
    e = torch.nan_to_num(torch.fmin(ej, ek), nan=0.0) / sc

    up = lambda z: Fn.interpolate(z[None], scale_factor=4, mode="bilinear", align_corners=False)[0]
    if motion_in.opt4_active:
        import ext_modules

        opt4_mod = ext_modules.load_opt4(H, W, device)
        va, vb = opt4_mod.joined_opt4(P, {"opt4": 1, "opt4_scale": motion_in.opt4_scale})
    else:
        va, vb = ops.owner_join(P, grid)

    wa = up(wa_cell) if wa_cell is not None else None
    wb = up(wb_cell) if wb_cell is not None else None
    if wa is None and wb is None:
        wa = ops.fill(P.va, torch.ones(H, W, device=device) * 0 + 1.0) * 0
        wb = wa
    wa = wa if wa is not None else -wb
    wb = wb if wb is not None else -wa

    d = torch.minimum((P.va - wa).norm(dim=0), (P.vb - wb).norm(dim=0))
    T = o["tol"] + 0.03 * wa.norm(dim=0)
    q_ord = ops.u4(P.q) if P.q is not None else torch.ones(H, W, device=device)

    sw = switches or {}
    use_face_whole = bool(sw.get("face_whole", False))
    use_edge_blur_order = bool(sw.get("edge_blur_order", False))
    face_scene_drop_scale: Optional[torch.Tensor] = None
    face_cut_suppression: Optional[torch.Tensor] = None
    face_damped_fill: Optional[torch.Tensor] = None
    edge_blur_order_vote4: Optional[torch.Tensor] = None
    edge_blur_dispute_mask: Optional[torch.Tensor] = None
    edge_blur_outline_points: Optional[Any] = None
    ff_diag: Optional[Dict[str, Any]] = None

    T_cut = T
    q_ord_cut = q_ord
    if use_face_whole or use_edge_blur_order:
        from stations.focus_face_hook import apply_edge_blur_order_round0, apply_face_whole_round0

        ff_diag = {}
        if use_face_whole:
            T_cut, face_scene_drop_scale, face_cut_suppression, face_damped_fill, fw_diag = apply_face_whole_round0(
                eff_source, i, P, I_h, d, T_cut, q_ord_cut, wa, wb, sc, grid, device
            )
            ff_diag["face_whole"] = fw_diag
        if use_edge_blur_order:
            q_ord_cut, edge_blur_order_vote4, edge_blur_dispute_mask, edge_blur_outline_points, ebo_diag = apply_edge_blur_order_round0(
                eff_source,
                i,
                P,
                motion_in,
                Yf[0],
                d,
                T_cut,
                q_ord_cut,
                grid,
                device,
                o,
                measure_decided=bool(sw.get("edge_blur_order_diag", False)),
            )
            ff_diag["edge_blur_order"] = ebo_diag
            if int(ebo_diag.get("pieces_decided_by_blur", 0)) > 0:
                # Re-run owner_join on a shallow copy with the blur-decided order so undecided pieces
                # moving slower than owner_join's tol=6.0 are not smeared with background motion.
                # Cached P / P.P / P.q / P.D / P.JN are NEVER mutated in place.
                q_cell_eff = Fn.avg_pool2d(q_ord_cut[None, None].float(), 4)[0, 0]
                is_flipped = hasattr(P, "P")
                P_src = P.P if is_flipped else P
                P_join = copy.copy(P_src)
                if hasattr(P_join, "JN"):
                    delattr(P_join, "JN")
                P_join.q = q_cell_eff
                if getattr(P_join, "wa", None) is not None and getattr(P_join, "a", None) is not None and getattr(P_join, "D", None) is not None:
                    w_c = ops.like(P_join.a, P_join.wa[None]).float()
                    w_c = torch.where(P_join.a[:, 0] > 9e3, 0.0, w_c)
                    o_c = (P_join.a[:, 0] < 9e3).float() * (1.0 - w_c)
                    use_c = (o_c[:, None] * w_c[None] + w_c[:, None] * o_c[None]) > 0
                    P_join.D = torch.where(
                        use_c,
                        q_cell_eff * (o_c[:, None] * w_c[None] - w_c[:, None] * o_c[None]),
                        P_join.D.clone(),
                    )
                if motion_in.opt4_active:
                    import ext_modules

                    opt4_mod = ext_modules.load_opt4(H, W, device)
                    P_join_call = ops.flip_owner(P_join) if is_flipped else P_join
                    va, vb = opt4_mod.joined_opt4(P_join_call, {"opt4": 1, "opt4_scale": motion_in.opt4_scale})
                else:
                    va_j, vb_j = ops.owner_join(P_join, grid)
                    va, vb = (vb_j, va_j) if is_flipped else (va_j, vb_j)

    m_bool = (d > T_cut) & (q_ord_cut > 0)
    if face_damped_fill is not None:
        m_bool = m_bool | (face_damped_fill & (q_ord_cut > 0))
    m = m_bool.cpu().numpy().astype(np.uint8)
    low = ""

    if m.mean() > o["most"]:
        c4 = lambda q: Fn.avg_pool2d(q[None], 4)[0]
        w_m = c4(((tr > 0.7) * (e < 1.5)).float()[None])[0]
        L_m = ops.stiff_models(
            c4(va), w_m * (w_m > 0.7) * (c4((d > T).float()[None])[0] > 0.5), H, W, 2, 3.0
        )
        low = "camera shows only %.0f %%" % (100 * (1 - m.mean()))
        if len(L_m) == 2:
            f1, f2 = [ops.stiff_at(c, grid.X, grid.Y, H, W) for c in L_m]
            r1, r2 = (f1 - va).norm(dim=0), (f2 - va).norm(dim=0)
            q0 = torch.arange(H * W, device=device)
            D_ = torch.nan_to_num(
                ops.owner_rel(P, q0, f1.reshape(2, -1), f2.reshape(2, -1), grid), nan=0.0
            ).reshape(H, W)
            D_val = float((D_ * (ops.mx((r1 < 3) & (r1 < r2), 8) & ops.mx((r2 < 3) & (r2 < r1), 8))).sum())
            n_bg = 1 if D_val > 0 else 0
            bb = (((f1, f2)[n_bg] - va).norm(dim=0) < 4) & (tr > 0.5)
            wa_sel = (f1, f2)[n_bg]
            if int(bb.sum()) > 0:
                cb = ops.stiff_solve(
                    grid.X[bb][::50],
                    grid.Y[bb][::50],
                    vb[:, bb].T[::50],
                    torch.ones(int(bb.sum()), device=device)[::50],
                    H,
                    W,
                )
                wa, wb = wa_sel, ops.stiff_at(cb, grid.X, grid.Y, H, W)
                low_suffix = ""
            else:
                wa, wb = wa_sel, -wa_sel
                low_suffix = ", empty_bb fallback (wb=-wa)"
            d = torch.minimum((P.va - wa).norm(dim=0), (P.vb - wb).norm(dim=0))
            T = 2 * o["tol"] + 0.03 * wa.norm(dim=0)
            m = (d > T).cpu().numpy().astype(np.uint8)
            low += ", background = other motion, votes %.0f, now %.0f %%%s" % (D_val, 100 * (1 - m.mean()), low_suffix)

    # Built-in L12 dark-border bar heuristic (preserved bit-for-bit in L12)
    Yh = Fn.avg_pool2d(Yf[0][None, None], 2)[0, 0]
    dark = lambda z: (z.amax(-1) - z.amin(-1) < 16) & (z.mean(-1) < 96)
    run_cum = lambda q: torch.cummin(q.int(), 0).values.bool()
    r_ = dark(Yh)
    c_ = dark(Yh.T)
    r_ = run_cum(r_) | run_cum(r_.flip(0)).flip(0)
    c_ = run_cum(c_) | run_cum(c_.flip(0)).flip(0)
    bar = r_[:, None] | c_[None]
    bar = bar if float(bar.float().mean()) < 0.6 else (bar & False)
    barp = 100.0 * float(bar.float().mean())
    m = m * (~bar).cpu().numpy()

    n_cc, l_cc, st_cc, _ = cv2.connectedComponentsWithStats(m, connectivity=8)
    keep = st_cc[:, 4] >= o["small"]
    keep[0] = False
    m = keep[l_cc].astype(np.uint8)

    fit = ((e < 1) & (tr > 1)).cpu().numpy()
    n_h, l_h, st_h, _ = cv2.connectedComponentsWithStats(1 - m, connectivity=4)
    ev = np.bincount(l_h.ravel(), weights=fit.ravel(), minlength=n_h) / np.maximum(st_h[:, 4], 1)
    hole = ((st_h[:, 4] < o["small"]) | (ev < 0.5)) & (st_h[:, 4] < H * W // 8)
    hole[0] = False
    m = np.maximum(m, hole[l_h].astype(np.uint8))
    m = cv2.morphologyEx(m, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
    fg = torch.from_numpy(m).to(device).bool()

    # Preserve exact frozen_L12 FP16 quantization on mats
    mats = (d.half(), T_cut.half(), e.clamp(max=99).half(), tr.half(), va, vb)
    d_f, T_f, e_f, _, _, _ = [q.float() for q in mats]
    zone, _, _ = _compute_bg_motion_from_cut(fg, bar, barp, e_f, T_f, wa, wb, P.va, P.vb, o)

    S = P.S4.long()
    raw4 = fg.reshape(-1)[S.reshape(-1)].reshape(2 * H, 2 * W)
    fg4 = raw4 | ops.u2(-Fn.max_pool2d(-fg[None, None].float(), 3, 1, 1)[0, 0] > 0)

    return FrameCutState(
        frame_idx=i,
        owner_map=P,
        fg=fg,
        fg4_pre_pull=fg4,
        zone=zone,
        un=torch.zeros_like(fg),
        bar=bar,
        barp=barp,
        wa=wa,
        wb=wb,
        sc=sc,
        unk=unk,
        mats=mats,
        low=low,
        face_scene_drop_scale=face_scene_drop_scale,
        face_cut_suppression=face_cut_suppression,
        edge_blur_order_vote4=edge_blur_order_vote4,
        edge_blur_dispute_mask=edge_blur_dispute_mask,
        edge_blur_outline_points=edge_blur_outline_points,
        focus_face_diag=ff_diag,
    )


def _apply_loose(
    C: FrameCutState,
    Fj: Optional[torch.Tensor],
    Fk: Optional[torch.Tensor],
    grid: ops.Grid,
    o: Dict[str, Any],
) -> None:
    """Exact frozen_L12 Cut.loose(Fj, Fk): covered background -> un, hanging unexplained -> fg."""
    H, W = grid.H, grid.W
    e = C.mats[2].float()
    m = Fn.avg_pool2d(((e > 1.5) | C.unk).float()[None, None], 9, 1, 4)[0, 0] > 0.6
    m = m & ~C.fg
    cov = torch.ones_like(m)
    some = torch.zeros_like(m)
    for F_nb, v in ((Fj, C.wa), (Fk, C.wb)):
        if F_nb is None:
            continue
        x, y = (grid.X + v[0]).long(), (grid.Y + v[1]).long()
        ins = (x >= 0) & (x < W) & (y >= 0) & (y < H)
        some |= ins
        cov &= ins & F_nb[y.clamp(0, H - 1), x.clamp(0, W - 1)]
    c = m & ~(cov & some)
    c = (Fn.avg_pool2d(c.float()[None, None], 9, 1, 4)[0, 0] > 0.5) & ~C.fg
    g = torch.zeros_like(m)
    for _ in range(96):
        g = g | (c & ops.mx(C.fg | g, 1))
    C.fg = C.fg | g
    C.fg4_pre_pull = C.fg4_pre_pull | ops.u2(g)
    C.un = m & ~g
    C.hung_pct = 100.0 * float(g.float().mean())
    C.unsure_pct = 100.0 * float(C.un.float().mean())
    _, T_f, e_f, _, _, _ = [q.float() for q in C.mats]
    C.zone, _, _ = _compute_bg_motion_from_cut(C.fg, C.bar, C.barp, e_f, T_f, C.wa, C.wb, C.owner_map.va, C.owner_map.vb, o)


def _round0_background_at_moment(
    eff_source: Any,
    cuts_r0: Dict[int, FrameCutState],
    motion_in: MotionInOutput,
    k_ref: int,
    s_ref: float,
    skipA: bool,
    only: Optional[Tuple[int, ...]],
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
    """Exact round-0 background(V, k_ref, s_ref, ..., rnd=0, far=False) for Cut.fix()."""
    H, W = grid.H, grid.W
    A_c = cuts_r0[k_ref]
    B_c = cuts_r0[k_ref + 1]
    K_c = cuts_r0.get(k_ref - 1)

    def _bg_ba_bb(C: FrameCutState):
        _, T_f, e_f, _, _, _ = [q.float() for q in C.mats]
        z_cur, ba, bb = _compute_bg_motion_from_cut(
            C.fg, C.bar, C.barp, e_f, T_f, C.wa, C.wb, C.owner_map.va, C.owner_map.vb, o
        )
        # Exact frozen_M/L12/setL/plain.py:Cut.rest() -> PLUG(s) on round-0 ba, bb before Cut.fix()
        if motion_in.repaired is not None and ("other motion" not in C.low):
            rep = motion_in.repaired.get(C.frame_idx)
            if rep is not None:
                T_m = rep.thing_map.to(ba.device)
                un_m = rep.un_scene.to(ba.device)
                bg_bool = ~z_cur
                if rep.a is not None:
                    v_a, on_a = rep.a[0].to(ba.device), rep.a[1].to(ba.device)
                    g_a = (on_a & (T_m == 0) & (~un_m) & bg_bool).float()
                    ba = torch.where(g_a[None] > 0, v_a, C.wa + ops.fill(v_a - C.wa, g_a, 0.02))
                if rep.b is not None:
                    v_b, on_b = rep.b[0].to(bb.device), rep.b[1].to(bb.device)
                    g_b = (on_b & (T_m == 0) & (~un_m) & bg_bool).float()
                    bb = torch.where(g_b[None] > 0, v_b, C.wb + ops.fill(v_b - C.wb, g_b, 0.02))
        return ba, bb

    A_ba, A_bb = _bg_ba_bb(A_c)
    x, y = ops.back(A_ba, s_ref, grid)
    fr = torch.full((2 * H, 2 * W), -1, device=device)
    id_ = torch.zeros_like(fr)
    vb = ops.bil(A_ba, x, y)
    xb, yb = x + vb[0], y + vb[1]
    L = [(0, A_c, x, y), (1, B_c, xb, yb)]
    if K_c is not None:
        v = ops.bil(A_bb, x, y)
        L.append((2, K_c, x + v[0], y + v[1]))

    VAL = []
    LAST = []
    for n, C, px_, py_ in L:
        if (skipA and n == 0) or (only is not None and n not in only):
            continue
        I_c = eff_source.frame(C.frame_idx)[2].to(device)
        ix, iy = (2 * px_).floor().long(), (2 * py_).floor().long()
        ins = (ix >= 0) & (ix < 2 * W) & (iy >= 0) & (iy < 2 * H)
        ok = ins & (ops.rd4(ops.u2(C.zone.long()), ix, iy) == 0)
        un_ = ops.rd4(ops.u2(C.un.long()), ix, iy) > 0
        flat_q = iy.clamp(0, 2 * H - 1) * 2 * W + ix.clamp(0, 2 * W - 1)
        LAST.append((n, ok & un_, flat_q, None))
        VAL.append((n, ok & ~un_, flat_q, ops.bil(ops.soft3(I_c), px_, py_)[:, ::2, ::2]))

    if o["agree"] and len(VAL) > 2:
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
    return fr, id_, seen


def _apply_fix_pre_pull(
    C: FrameCutState,
    I_frame: torch.Tensor,
    Y0: torch.Tensor,
    C0: torch.Tensor,
    known: torch.Tensor,
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
) -> FrameCutState:
    """Exact frozen_L12 Cut.fix() UP TO (and saving inputs for) Station 6 outline_pull.

    Note: In frozen_L12, `pull()` modifies ONLY `fg4` (never `fg` or `rest()`), so storing
    `(fg4_pre_pull, fix_Y0, fix_C0, fix_known)` allows Station 6 to execute `outline_pull`
    bit-for-bit while letting `outline_pull` toggles reuse Stations 1..5 from cache!
    """
    H, W = grid.H, grid.W
    out = copy.copy(C)
    d, T, e, tr, va, vb = [q.float() for q in C.mats]
    W_ = torch.cat([Fn.avg_pool2d(Y0[None, None], 2)[0], C0])
    I = C.owner_map.I if hasattr(C.owner_map, "I") else I_frame
    sc = C.sc
    kn = -Fn.max_pool2d(-known.float()[None, None], 2)[0, 0] > 0
    D = torch.full((H, W), 1e9, device=device)
    box = lambda z, r: Fn.avg_pool2d(Fn.pad(z[None, None], (r,) * 4, mode="replicate"), 2 * r + 1, 1)[0, 0]
    for i_s in range(-o["slip"], o["slip"] + 1):
        for j_s in (-1, 0, 1):
            D = torch.minimum(
                D,
                box(((ops.shift(W_, j_s, i_s) - I).abs() * grid.WT).sum(0), 2 if abs(i_s) < 2 else 5)
                + (0.0 if abs(i_s) < 2 else 0.3 * sc),
            )
    D = D / sc
    st = ((W_ - Fn.avg_pool2d(Fn.pad(W_[None], (4,) * 4, mode="replicate"), 9, 1)[0]).abs() * grid.WT).sum(0)
    st = Fn.avg_pool2d(Fn.pad(st[None, None], (2,) * 4, mode="replicate"), 5, 1)[0, 0] / sc
    sure = (C.fg & (D > 2)).float()
    tc = ops.blur(I, sure, 6.0)
    has = ops.blur(sure[None], torch.ones_like(sure), 6.0)[0] > 0.02
    other = has & (((tc - I).abs() * grid.WT).sum(0) > 3 * sc)
    if C.face_scene_drop_scale is not None:
        sd_scale = C.face_scene_drop_scale.to(device).float()
        like_ = kn & ((D * sd_scale) < 1.0) & ((st > sd_scale) | other)
    else:
        like_ = kn & (D < 1) & ((st > 1) | other)
    fg = C.fg.clone()
    for _ in range(60):
        fg = fg & ~(like_ & ops.mx(~fg, 1))
    out.off_pct = float((C.fg & ~fg).float().mean()) * 100.0
    f1 = fg.clone()
    far_ = kn & (D > 2.5) & ~((e < 1) & (tr > 1) & (d < T))
    for _ in range(60):
        fg = fg | (far_ & ops.mx(fg, 1))
    out.on_pct = float((fg & ~f1).float().mean()) * 100.0

    m = fg.cpu().numpy().astype(np.uint8)
    n_cc, l_cc, q_cc, _ = cv2.connectedComponentsWithStats(m, connectivity=8)
    keep = q_cc[:, 4] >= o["small"]
    keep[0] = False
    m = keep[l_cc].astype(np.uint8)
    n_h, l_h, q_h, _ = cv2.connectedComponentsWithStats(1 - m, connectivity=4)
    hole = q_h[:, 4] < o["small"]
    hole[0] = False
    m = np.maximum(m, hole[l_h].astype(np.uint8))
    new_fg = torch.from_numpy(m).to(device).bool()
    ch = ops.u2(new_fg != C.fg)
    out.fg4_pre_pull = torch.where(ch, ops.u2(new_fg), C.fg4_pre_pull)
    out.fg = new_fg
    out.fix_Y0 = Y0
    out.fix_C0 = C0
    out.fix_known = known
    out.zone, _, _ = _compute_bg_motion_from_cut(
        out.fg, out.bar, out.barp, e, T, out.wa, out.wb, out.owner_map.va, out.owner_map.vb, o
    )
    return out


def _detect_water_mask_station3(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    P_cut: FrameCutState,
    Q_cut: FrameCutState,
    switches: Dict[str, Any],
    grid: ops.Grid,
    device: torch.device,
) -> Tuple[Optional[torch.Tensor], str, Dict[str, Any]]:
    """Run opt3_water wide-area incoherent motion detection strictly inside Station 3."""
    if not bool(switches.get("opt3_water_alone", False)):
        return None, "off", {}

    import ext_modules

    opt3_mod = ext_modules.load_opt3(grid.H, grid.W, device)
    scale = float(switches.get("opt3_scale", 1.0))
    hold = bool(switches.get("opt3_hold", False))
    mode_str = "hold_film" if hold else "F"
    k = time_out.pair_k
    s = time_out.s_eff

    A = tuple(t.to(device) for t in eff_source.frame(k))
    B = tuple(t.to(device) for t in eff_source.frame(k + 1))
    raw_k = motion_in.raw_pairs.get(k)
    if raw_k is not None:
        F_raw, G_raw = raw_k[0].to(device).float(), raw_k[1].to(device).float()
    else:
        va_c = Fn.avg_pool2d(P_cut.owner_map.va[None], 4)[0]
        vb_c = Fn.avg_pool2d(Q_cut.owner_map.vb[None], 4)[0]
        sad_a = ops._FieldLevel(A[2], B[2], 4, 7, 1).sad(va_c)
        sad_b = ops._FieldLevel(B[2], A[2], 4, 7, 1).sad(vb_c)
        F_raw = torch.cat([va_c, sad_a[None]], dim=0)
        G_raw = torch.cat([vb_c, sad_b[None]], dim=0)

    water_c_A = opt3_mod._detect_water_cells(F_raw, G_raw, A[2], P_cut.sc, P_cut.bar, scale)
    water_c_B = opt3_mod._detect_water_cells(G_raw, F_raw, B[2], Q_cut.sc, Q_cut.bar, scale)

    H, W = grid.H, grid.W
    if not bool(water_c_A.any()) and not bool(water_c_B.any()):
        return torch.zeros((H, W), dtype=torch.bool, device=device), mode_str, {
            "pct_opt3": 0.0,
            "mode": mode_str,
            "scale": scale,
        }

    water_h_A = opt3_mod._u4_crop(water_c_A, H, W)
    water_h_B = opt3_mod._u4_crop(water_c_B, H, W)
    X_h, Y_h = grid.X, grid.Y
    xa_w, ya_w = opt3_mod._back_half(P_cut.wa.float(), s, X_h, Y_h, n=3)
    xb_w, yb_w = opt3_mod._back_half(Q_cut.wb.float(), 1.0 - s, X_h, Y_h, n=3)
    ins_a = (xa_w >= 0.0) & (xa_w < float(W)) & (ya_w >= 0.0) & (ya_w < float(H))
    ins_b = (xb_w >= 0.0) & (xb_w < float(W)) & (yb_w >= 0.0) & (yb_w < float(H))
    water_shown_h = (ins_a & opt3_mod._rd_bool(water_h_A, xa_w, ya_w)) | (
        ins_b & opt3_mod._rd_bool(water_h_B, xb_w, yb_w)
    )

    # Protect coherent foreground objects (opt3_water contract)
    class _CutProxy:
        def __init__(self, c: FrameCutState):
            self.fg = c.fg
            self.fg4 = c.fg4_pre_pull
            self.wa = c.wa
            self.wb = c.wb
            self.ma = c.mats[4]
            self.mb = c.mats[5]
            self.P = c.owner_map

    coh_fg_h = opt3_mod._coherent_fg_shown_half(
        _CutProxy(P_cut), _CutProxy(Q_cut), F_raw, G_raw, s, H, W, device, scale=scale
    )
    bar_h = P_cut.bar | Q_cut.bar
    use_F_half = water_shown_h & (~coh_fg_h) & (~bar_h)
    active_h = ~bar_h
    pct = 100.0 * float((use_F_half & active_h).float().sum()) / max(float(active_h.float().sum()), 1.0)
    return use_F_half, mode_str, {"pct_opt3": pct, "mode": mode_str, "scale": scale}


def run_station3_things_order(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> ThingsOrderOutput:
    """Station 3: owner maps, pairwise order, thing/background cuts, opt3 water mask, and 6b/6f/6n hooks."""
    # Guard against out rule (defense in depth alongside settings.py)
    if switches.get("opt6_v5c_check_a", False):
        raise ValueError("opt6_v5c_check_a is state='out' (code removed from dj-base) and cannot be enabled.")

    o = dict(ops.PLAIN_D0)
    k = time_out.pair_k
    I_ref = eff_source.frame(k)[2].to(device)
    H, W = I_ref.shape[-2:]
    grid = ops.get_grid(H, W, device)

    owner_cache: Dict[int, ops.OwnerData] = {}
    pre_masks: Dict[int, torch.Tensor] = {}
    cuts_r0: Dict[int, FrameCutState] = {}
    opt4_v_proxy = _Opt4VAdapter(eff_source, motion_in, device) if motion_in.opt4_active else None

    def _get_pre(idx: int) -> Optional[torch.Tensor]:
        if idx < eff_source.lo or idx > eff_source.hi:
            return None
        if idx not in pre_masks:
            c_tmp = _round0_cut(
                eff_source, idx, motion_in, owner_cache, grid, device, o, opt4_v_proxy=opt4_v_proxy, switches=switches
            )
            pre_masks[idx] = ops.mx(c_tmp.fg, 3)
        return pre_masks[idx]

    def _get_r0(idx: int) -> Optional[FrameCutState]:
        if idx < eff_source.lo or idx > eff_source.hi:
            return None
        if idx not in cuts_r0:
            C = _round0_cut(
                eff_source, idx, motion_in, owner_cache, grid, device, o, opt4_v_proxy=opt4_v_proxy, switches=switches
            )
            pre_masks[idx] = ops.mx(C.fg, 3)
            if o["hang"]:
                _apply_loose(C, _get_pre(idx + 1), _get_pre(idx - 1), grid, o)
            cuts_r0[idx] = C
        return cuts_r0[idx]

    # Ensure round-0 cuts exist for the full stencil [k-1, k, k+1, k+2]
    for fi in time_out.stencil_indices:
        _get_r0(fi)

    # Round-1 cut refinement for pair endpoints k and k+1 (exact frozen_L12 cut(..., rnd=1))
    cuts_final: Dict[int, FrameCutState] = {}
    fr_ = lambda q: tuple(t.to(device) for t in eff_source.frame(q)) if eff_source.lo <= q <= eff_source.hi else None

    for fi in (k, k + 1):
        C0 = _get_r0(fi)
        assert C0 is not None
        if o["rounds"]:
            if fi + 1 <= eff_source.hi:
                _get_r0(fi + 1)
                _get_r0(fi - 1)
                f0, x0, k0 = _round0_background_at_moment(
                    eff_source, cuts_r0, motion_in, fi, 0.0, skipA=True, only=None, grid=grid, device=device, o=o
                )
                F4 = [None, fr_(fi + 1), fr_(fi - 1), fr_(fi + 2)]
            else:
                _get_r0(fi - 1)
                _get_r0(fi - 2)
                f0, x0, k0 = _round0_background_at_moment(
                    eff_source, cuts_r0, motion_in, fi - 1, 1.0, skipA=False, only=(0, 2), grid=grid, device=device, o=o
                )
                F4 = [fr_(fi - 1), None, fr_(fi - 2), None]
            Y0, C0_uv = ops.fetch(F4, f0, x0, grid)
            cuts_final[fi] = _apply_fix_pre_pull(
                C0, eff_source.frame(fi)[2].to(device), Y0, C0_uv, k0, grid, device, o
            )
        else:
            cuts_final[fi] = C0

    # Clean Station 3 / Station 4 hooks for Hand-over B (6b / 6n before 6f) — zero silent fallback when enabled!
    hook_diagnostics: Dict[str, Any] = {}
    use_face_whole = bool(switches.get("face_whole", False))
    use_edge_blur_order = bool(switches.get("edge_blur_order", False))
    use_sharp_pixel = bool(switches.get("sharp_pixel", False))
    if use_sharp_pixel:
        from stations.focus_face_hook import apply_sharp_pixel_final

        sp_diags: Dict[int, Any] = {}
        for fi in (k, k + 1):
            sp_d = apply_sharp_pixel_final(
                eff_source, cuts_final[fi], motion_in, grid, device, edge_blur_order_on=use_edge_blur_order
            )
            sp_diags[fi] = sp_d
            if cuts_final[fi].focus_face_diag is None:
                cuts_final[fi].focus_face_diag = {}
            cuts_final[fi].focus_face_diag["sharp_pixel"] = sp_d
        hook_diagnostics["sharp_pixel"] = sp_diags
    if use_face_whole:
        hook_diagnostics["face_whole"] = {
            fi: (cuts_final[fi].focus_face_diag or {}).get("face_whole", {})
            for fi in sorted(cuts_final.keys())
        }
    if use_edge_blur_order:
        hook_diagnostics["edge_blur_order"] = {
            fi: (cuts_final[fi].focus_face_diag or {}).get("edge_blur_order", {})
            for fi in sorted(cuts_final.keys())
        }
    active_hooks = [
        hname for hname in ("opt6b_piece_checks", "opt6n_borrow", "opt6f_fold_rule") if bool(switches.get(hname, False))
    ]
    if active_hooks:
        from stations.station4_thing_motion import STATION4_HOOKS, _try_autoload_station4_hooks

        _try_autoload_opt6b_hook()
        _try_autoload_station4_hooks()
        for hname in active_hooks:
            fn3 = STATION3_HOOKS.get(hname)
            fn4 = STATION4_HOOKS.get(hname)
            if fn3 is None and fn4 is None:
                raise NotImplementedError(
                    f"Switch {hname!r} is enabled, but no Station 3 or Station 4 hook is registered yet. "
                    f"Drop in dj-base/stations/opt6b_hook.py or call register_station3_hook / register_station4_hook({hname!r}, fn)."
                )
            if fn3 is not None:
                hook_diagnostics[hname] = fn3(
                    cuts_final, cuts_r0, motion_in, time_out, eff_source, switches, grid
                )
            else:
                hook_diagnostics[hname] = {"deferred_to_station4": True}

    # Option 3: wide-area incoherent water detection (owned by Station 3)
    water_mask_half, water_mode, water_stats = _detect_water_mask_station3(
        eff_source, time_out, motion_in, cuts_final[k], cuts_final[k + 1], switches, grid, device
    )

    return ThingsOrderOutput(
        cuts_final=cuts_final,
        cuts_round0=cuts_r0,
        water_mask_half=water_mask_half,
        water_mode=water_mode,
        water_stats=water_stats,
        hook_diagnostics=hook_diagnostics,
    )
