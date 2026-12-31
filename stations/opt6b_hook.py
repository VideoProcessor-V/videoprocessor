"""opt6b_hook.py: Clean Hand-over B drop-in bridge for 6b, 6n, 6f, and separate bend_smooth.

Bridges dj-base's 7-station contracts (`FrameCutState`, `FrameThingMotion`, `DrawingOutput`)
to the evidence-clean 6b/6n piece referee (`stations/opt6b_referee.py`) and the audited
read-only 6f/bend_smooth reference module loaded through `ext_modules.py`.

Zero clip names, zero place IDs, zero hardcoded sizes, and zero legacy module imports belong here.
"""
from __future__ import annotations

import contextlib
import sys
import types
import weakref
from typing import Any, Callable, Dict, Optional, Tuple
import torch
import torch.nn.functional as Fn

from contracts import BackgroundOutput, FrameCutState, FrameThingMotion, MotionInOutput, ThingsOrderOutput, TimeOutput
import ext_modules
import ops

# Rule 1 derived constants (contract constants & Station 6 rim geometry, zero clip-fitting):
# - _BORROWED_RIM_RADIUS: ops.PLAIN_D0["zone"] (2 half-px), matching Station 3's exterior rim zone
#   and covering Station 6's grow (1 4K px) + 5x5 soft-alpha filter (radius 2 4K px) = 3 4K px -> 2 half-px.
# - _OPT6N_DEFAULT_THR: 0.50 majority-covered contract default (settings.json `opt6n_thr`;
#   opt6b_referee.py Rule 3 >50% borrowing rule).
# - _NEUTRAL_SCALE: 1.0 unit neutral sensitivity multiplier (settings.json default for
#   opt6b_scale / opt6f_scale / bend_smooth_scale).
# - _NUM_EPS: purely numerical singularity guard for normalized local average division.
_BORROWED_RIM_RADIUS: int = int(ops.PLAIN_D0["zone"])
_OPT6N_DEFAULT_THR: float = 0.50
_NEUTRAL_SCALE: float = 1.0
_NUM_EPS: float = 1e-6

_L12_STATION4_FIXED_SWITCHES: Dict[str, Any] = {
    "thing_outlier_rule": True,
    "bg_no_vote_in_thing": True,
    "thing_stiff_referee": True,
}
_BUNDLED_S3_CUTS: Dict[int, "weakref.ref[FrameCutState]"] = {}


def _mark_bundled_s3_cut(cut_obj: Optional[FrameCutState]) -> None:
    if cut_obj is None:
        return
    key = id(cut_obj)
    _BUNDLED_S3_CUTS[key] = weakref.ref(cut_obj, lambda _r, k_id=key: _BUNDLED_S3_CUTS.pop(k_id, None))


def _is_bundled_s3_cut(cut_obj: Optional[FrameCutState]) -> bool:
    if cut_obj is None:
        return False
    ref = _BUNDLED_S3_CUTS.get(id(cut_obj))
    return ref is not None and ref() is cut_obj


@contextlib.contextmanager
def _plain_cache_shim():
    """Temporarily provide an empty `plain.CUT` namespace for fold pre-pass cache hygiene."""
    prev = sys.modules.get("plain")
    shim = types.ModuleType("plain")
    shim.CUT = {}
    sys.modules["plain"] = shim
    try:
        yield
    finally:
        if prev is None:
            sys.modules.pop("plain", None)
        else:
            sys.modules["plain"] = prev


def _frame_half(eff_source: Any, idx: int, device: torch.device) -> Optional[torch.Tensor]:
    if eff_source.lo <= idx <= eff_source.hi:
        return eff_source.frame(idx)[2].to(device)
    return None


def _build_cut_proxy(
    cut_s: FrameCutState,
    I_f: Optional[torch.Tensor],
    nb_next: Optional[torch.Tensor],
    nb_prev: Optional[torch.Tensor],
    ma: torch.Tensor,
    mb: torch.Tensor,
    ba: torch.Tensor,
    bb: torch.Tensor,
    fg4_override: Optional[torch.Tensor] = None,
) -> types.SimpleNamespace:
    return types.SimpleNamespace(
        P=cut_s.owner_map,
        I=I_f,
        nb=(nb_next, nb_prev),
        fg=cut_s.fg,
        fg4=fg4_override if fg4_override is not None else cut_s.fg4_pre_pull,
        zone=cut_s.zone,
        un=cut_s.un,
        bar=cut_s.bar,
        barp=cut_s.barp,
        sc=cut_s.sc,
        mats=cut_s.mats,
        wa=cut_s.wa,
        wb=cut_s.wb,
        ba=ba,
        bb=bb,
        ma=ma,
        mb=mb,
    )


def _provisional_motions_station3(
    cut_s: FrameCutState,
    eff_source: Any,
    motion_in: MotionInOutput,
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
) -> Tuple[torch.Tensor, torch.Tensor, torch.Tensor, torch.Tensor]:
    """Compute Station-3-only provisional `(ma, mb, ba, bb)` using fixed L12 defaults (cache-sound)."""
    from stations.station4_thing_motion import (
        _apply_repaired_thing_plug,
        _compute_thing_motion_l12,
        _compute_thing_motion_opt4,
    )
    from stations.station5_background import _bg_motion_for_cut

    fi = cut_s.frame_idx
    I_f = _frame_half(eff_source, fi, device)
    assert I_f is not None, f"Frame {fi} unavailable in eff_source"
    nb_n = _frame_half(eff_source, fi + 1, device)
    nb_p = _frame_half(eff_source, fi - 1, device)

    if motion_in.opt4_active:
        fm = _compute_thing_motion_opt4(cut_s, I_f, nb_n, nb_p, motion_in, grid, device, o)
    else:
        fm = _compute_thing_motion_l12(cut_s, I_f, nb_n, nb_p, _L12_STATION4_FIXED_SWITCHES, grid, device, o)

    rep = motion_in.repaired.get(fi) if motion_in.repaired is not None else None
    if rep is not None:
        fm = _apply_repaired_thing_plug(fm, cut_s, rep)

    ba, bb, _ = _bg_motion_for_cut(cut_s, rep, o)
    return fm.ma, fm.mb, ba, bb


def _run_station3_piece_referee(
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
    *,
    do_rule2: bool,
    do_borrow: bool,
) -> Dict[str, Any]:
    """Invoke the audited 6b/6n piece referee on `(k, k+1)` and update `cuts_final` cleanly."""
    device = grid.device
    o_base = dict(ops.PLAIN_D0)
    k = time_out.pair_k
    import stations.opt6b_referee as opt6b_mod

    proxies: Dict[int, types.SimpleNamespace] = {}

    def _make_proxy(fi: int, cut_s: FrameCutState) -> types.SimpleNamespace:
        I_f = _frame_half(eff_source, fi, device)
        nb_n = _frame_half(eff_source, fi + 1, device)
        nb_p = _frame_half(eff_source, fi - 1, device)
        ma, mb, ba, bb = _provisional_motions_station3(cut_s, eff_source, motion_in, grid, device, o_base)
        return _build_cut_proxy(cut_s, I_f, nb_n, nb_p, ma, mb, ba, bb)

    for fi in (k, k + 1):
        proxies[fi] = _make_proxy(fi, cuts_final[fi])
    for fi in (k - 1, k + 2):
        c_nb = cuts_r0.get(fi)
        if c_nb is not None and eff_source.lo <= fi <= eff_source.hi:
            proxies[fi] = _make_proxy(fi, c_nb)

    def _cut_lookup(_v: Any, idx_f: int, _o_c: Any, _rnd: int = 0) -> Optional[types.SimpleNamespace]:
        return proxies.get(idx_f)

    opts_6b: Dict[str, Any] = {
        "opt6b": int(do_rule2),
        "opt6b_scale": float(switches.get("opt6b_scale", _NEUTRAL_SCALE)),
        "opt6_borrow": int(do_borrow),
        "opt6_borrow_thr": float(switches.get("opt6n_thr", _OPT6N_DEFAULT_THR)),
        "opt2": 0,
        "opt4": int(motion_in.opt4_active),
        "opt4_scale": float(motion_in.opt4_scale),
        "opt4_hold": int(motion_in.opt4_hold),
    }

    P_new, Q_new, _, res = opt6b_mod.apply_opt6b(
        eff_source,
        k,
        float(time_out.s_eff),
        proxies[k],
        proxies[k + 1],
        [None, None, None, None],
        o_base,
        opts_6b,
        _cut_lookup,
        ops.fill,
        ops.blur,
        ops.calm,
        ops.mx,
    )

    masks_6b = res.pop("_opt6b_masks", {}) or {}
    sc_A = masks_6b.get("to_scene_A")
    sc_B = masks_6b.get("to_scene_B")
    fg_A = masks_6b.get("to_fg_A")
    fg_B = masks_6b.get("to_fg_B")

    for fi, C_new, sc_m, fg_m in ((k, P_new, sc_A, fg_A), (k + 1, Q_new, sc_B, fg_B)):
        cut_f = cuts_final[fi]
        ch_h = C_new.fg != cut_f.fg
        if bool(ch_h.any()):
            cut_f.fg = C_new.fg
            cut_f.fg4_pre_pull = torch.where(ops.u2(ch_h), ops.u2(C_new.fg), cut_f.fg4_pre_pull)
            cut_f.zone = C_new.zone
            cut_f.un = C_new.un
            cut_f.override_ba = C_new.ba
            cut_f.override_bb = C_new.bb
        if sc_m is not None:
            cut_f.opt6b_to_scene = sc_m if cut_f.opt6b_to_scene is None else (cut_f.opt6b_to_scene | sc_m)
        if fg_m is not None:
            cut_f.opt6b_to_fg = fg_m if cut_f.opt6b_to_fg is None else (cut_f.opt6b_to_fg | fg_m)
        if fg_m is not None and bool(fg_m.any()):
            fg_m_b = fg_m.to(device).bool()
            if cut_f.borrowed_mask is not None and bool(cut_f.borrowed_mask.any()):
                old_m = cut_f.borrowed_mask.to(device).bool()
                cut_f.borrowed_ma = (
                    torch.where(fg_m_b[None], C_new.ma, cut_f.borrowed_ma.to(device))
                    if cut_f.borrowed_ma is not None
                    else C_new.ma.clone()
                )
                cut_f.borrowed_mb = (
                    torch.where(fg_m_b[None], C_new.mb, cut_f.borrowed_mb.to(device))
                    if cut_f.borrowed_mb is not None
                    else C_new.mb.clone()
                )
                cut_f.borrowed_mask = old_m | fg_m_b
            else:
                cut_f.borrowed_ma = C_new.ma.clone()
                cut_f.borrowed_mb = C_new.mb.clone()
                cut_f.borrowed_mask = fg_m_b.clone()

    # Record shown-frame unresolved / borrow-undecided mask onto cuts_final & diagnostics for Station 7
    mark_unres4 = res.get("mark_opt6b")
    mark_borrow4 = res.get("mark_opt6_borrow")
    unsure4 = torch.zeros((2 * grid.H, 2 * grid.W), dtype=torch.bool, device=device)
    if torch.is_tensor(mark_unres4):
        unsure4 |= mark_unres4.to(device).bool()
    if torch.is_tensor(mark_borrow4):
        unsure4 |= mark_borrow4.to(device).bool()
    if bool(unsure4.any()):
        prev_u = cuts_final[k].hook_unsure
        cuts_final[k].hook_unsure = unsure4 if prev_u is None else (prev_u.to(device).bool() | unsure4)
    res["unsure_mask4"] = unsure4
    return res


def station3_opt6b_hook(
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    """Station 3 hook for `opt6b_piece_checks` (bundles `opt6n_borrow` when both are active)."""
    if not bool((switches or {}).get("opt6b_piece_checks", False)):
        return {"skipped": True, "reason": "opt6b_piece_checks_disabled"}

    do_borrow = bool(switches.get("opt6n_borrow", False))
    res = _run_station3_piece_referee(
        cuts_final,
        cuts_r0,
        motion_in,
        time_out,
        eff_source,
        switches,
        grid,
        do_rule2=True,
        do_borrow=do_borrow,
    )
    if do_borrow:
        k = time_out.pair_k
        _mark_bundled_s3_cut(cuts_final.get(k))
        _mark_bundled_s3_cut(cuts_final.get(k + 1))
    return res


def station3_opt6n_hook(
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    """Station 3 hook for `opt6n_borrow` (runs standalone when `opt6b_piece_checks` is off)."""
    if not bool((switches or {}).get("opt6n_borrow", False)):
        return {"skipped": True, "reason": "opt6n_borrow_disabled"}

    from stations.station3_things_order import STATION3_HOOKS

    k = time_out.pair_k
    already_bundled = _is_bundled_s3_cut(cuts_final.get(k)) and _is_bundled_s3_cut(cuts_final.get(k + 1))
    if bool(switches.get("opt6b_piece_checks", False)) and (
        already_bundled or (STATION3_HOOKS.get("opt6b_piece_checks") is station3_opt6b_hook)
    ):
        return {"bundled_with_opt6b": True}
    return _run_station3_piece_referee(
        cuts_final,
        cuts_r0,
        motion_in,
        time_out,
        eff_source,
        switches,
        grid,
        do_rule2=False,
        do_borrow=True,
    )


def station3_opt6f_hook(
    cuts_final: Dict[int, FrameCutState],
    cuts_r0: Dict[int, FrameCutState],
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    """Station 3 hook for `opt6f_fold_rule` (colour-blind equal-colour cut recovery ONLY; bend_smooth=0!)."""
    if not bool((switches or {}).get("opt6f_fold_rule", False)):
        return {"skipped": True, "reason": "opt6f_fold_rule_disabled"}

    from stations.station5_background import _bg_motion_for_cut

    device = grid.device
    o_base = dict(ops.PLAIN_D0)
    k = time_out.pair_k
    scale_fold = float(switches.get("opt6f_scale", _NEUTRAL_SCALE))
    opt6f_mod = ext_modules.load_opt6_fold(grid.H, grid.W, device)

    z_flow = torch.zeros((2, grid.H, grid.W), dtype=torch.float32, device=device)

    def _fold_proxy(cut_s: FrameCutState) -> types.SimpleNamespace:
        rep = motion_in.repaired.get(cut_s.frame_idx) if motion_in.repaired is not None else None
        ba, bb, _ = _bg_motion_for_cut(cut_s, rep, o_base)
        return _build_cut_proxy(cut_s, None, None, None, z_flow, z_flow, ba, bb)

    P_proxy = _fold_proxy(cuts_final[k])
    Q_proxy = _fold_proxy(cuts_final[k + 1])

    r0_proxies: Dict[int, types.SimpleNamespace] = {}
    for fi in (k, k + 1):
        c0 = cuts_r0.get(fi)
        if c0 is not None:
            r0_proxies[fi] = types.SimpleNamespace(
                fg=c0.fg,
                fg4=c0.fg4_pre_pull,
                bar=c0.bar,
                P=c0.owner_map,
            )

    def _cut_r0_lookup(_v: Any, idx_f: int, _o_c: Any, _rnd: int = 0) -> Optional[types.SimpleNamespace]:
        return r0_proxies.get(idx_f)

    opt6b_masks = {
        "to_scene_A": cuts_final[k].opt6b_to_scene,
        "to_scene_B": cuts_final[k + 1].opt6b_to_scene,
        "to_fg_A": cuts_final[k].opt6b_to_fg,
        "to_fg_B": cuts_final[k + 1].opt6b_to_fg,
    }
    opts_f = {
        "opt6_fold": 1,
        "opt6_fold_scale": scale_fold,
        "bend_smooth": 0,
    }

    with _plain_cache_shim():
        P_out, Q_out, _, pre_d = opt6f_mod.prepare_fold_cuts(
            eff_source,
            k,
            float(time_out.s_eff),
            P_proxy,
            Q_proxy,
            None,
            o_base,
            o_base,
            opts_f,
            _cut_r0_lookup,
            ops.fill,
            ops.mx,
            opt6b_masks=opt6b_masks,
        )

    for fi, C_out, did_rest in (
        (k, P_out, bool(pre_d.get("eq_colour_restored_A", False))),
        (k + 1, Q_out, bool(pre_d.get("eq_colour_restored_B", False))),
    ):
        if not did_rest:
            continue
        cut_f = cuts_final[fi]
        new_only = C_out.fg & (~cut_f.fg)
        cut_f.fg = C_out.fg
        cut_f.fg4_pre_pull = C_out.fg4
        cut_f.zone = C_out.zone
        # Clear any pre-6f override_ba/bb (e.g. set by 6b/6n before equal-colour fg was restored)
        # so Station 5 recomputes clean background motion from the updated `cut_f.zone`.
        cut_f.override_ba = None
        cut_f.override_bb = None
        if bool(new_only.any()) and cut_f.owner_map is not None:
            va_f = cut_f.owner_map.va.to(device).float()
            vb_f = cut_f.owner_map.vb.to(device).float()
            if cut_f.borrowed_mask is not None and bool(cut_f.borrowed_mask.any()):
                old_m = cut_f.borrowed_mask.to(device).bool()
                add_m = new_only & (~old_m)
                cut_f.borrowed_ma = (
                    torch.where(add_m[None], va_f, cut_f.borrowed_ma.to(device))
                    if cut_f.borrowed_ma is not None
                    else va_f
                )
                cut_f.borrowed_mb = (
                    torch.where(add_m[None], vb_f, cut_f.borrowed_mb.to(device))
                    if cut_f.borrowed_mb is not None
                    else vb_f
                )
                cut_f.borrowed_mask = old_m | add_m
            else:
                cut_f.borrowed_ma = va_f.clone()
                cut_f.borrowed_mb = vb_f.clone()
                cut_f.borrowed_mask = new_only.clone()

    out_diag = dict(pre_d)
    out_diag["opt6f_scale"] = scale_fold
    return out_diag


def _propagate_borrowed_rim_local(
    base_flow: torch.Tensor,
    borrowed_flow: torch.Tensor,
    b_mask: torch.Tensor,
    fg_eff: torch.Tensor,
    radius: int = _BORROWED_RIM_RADIUS,
) -> torch.Tensor:
    """Restore exact `borrowed_flow` on `b_mask` and extend it strictly into the local exterior rim.

    Steps outward up to `radius` half-px solely through background pixels (`~fg_eff`), so:
      - `b_mask` is restored bit-for-bit (0.0 ULP) from `borrowed_flow`.
      - Non-borrowed foreground (`fg_eff & ~b_mask`) is never modified and cannot act as a bridge.
      - Unrelated objects' exterior rims and background outside the local reachable skirt stay
        bit-for-bit (0.0 ULP) identical to `base_flow`.
      - Unused non-finite values in `borrowed_flow` outside `b_mask` are zeroed before propagation.
    """
    b_flow = borrowed_flow.to(device=base_flow.device, dtype=base_flow.dtype)
    if radius <= 0 or (not bool(b_mask.any())):
        return torch.where(b_mask[None], b_flow, base_flow)

    bg_open = ~fg_eff
    cur_val = torch.where(b_mask[None], b_flow, torch.zeros_like(base_flow))
    cur_w = b_mask.to(dtype=base_flow.dtype)
    propagated = torch.zeros_like(b_mask)
    for _ in range(radius):
        sum_v = Fn.avg_pool2d(
            Fn.pad((cur_val * cur_w[None])[None], (1, 1, 1, 1), mode="replicate"),
            3,
            1,
        )[0]
        sum_w = Fn.avg_pool2d(
            Fn.pad(cur_w[None, None], (1, 1, 1, 1), mode="replicate"),
            3,
            1,
        )[0, 0]
        fill_step = (cur_w <= 0.0) & bg_open & (sum_w > 0.0)
        if not bool(fill_step.any()):
            break
        next_v = sum_v / sum_w.clamp(min=_NUM_EPS)[None]
        cur_val = torch.where(fill_step[None], next_v, cur_val)
        cur_w = torch.where(fill_step, torch.ones_like(cur_w), cur_w)
        propagated |= fill_step

    out = torch.where(propagated[None], cur_val, base_flow)
    return torch.where(b_mask[None], b_flow, out)


def _preserve_borrowed_rim_station4(
    motions: Dict[int, FrameThingMotion],
    things_out: ThingsOrderOutput,
    time_out: TimeOutput,
    grid: ops.Grid,
) -> Dict[str, Any]:
    """Ensure borrowed Station 3 velocities survive Station 4 AND propagate strictly into the local exterior rim."""
    device = grid.device
    k = time_out.pair_k
    preserved = []
    for fi in (k, k + 1):
        cut_s = things_out.cuts_final[fi]
        if cut_s.borrowed_mask is None or (not bool(cut_s.borrowed_mask.any())):
            continue
        if cut_s.borrowed_ma is None and cut_s.borrowed_mb is None:
            continue
        fm_cur = motions[fi]
        b_mask = cut_s.borrowed_mask.to(device).bool()
        fg_eff = cut_s.fg.to(device).bool() | b_mask
        ma_new = (
            _propagate_borrowed_rim_local(fm_cur.ma, cut_s.borrowed_ma, b_mask, fg_eff)
            if cut_s.borrowed_ma is not None
            else fm_cur.ma
        )
        mb_new = (
            _propagate_borrowed_rim_local(fm_cur.mb, cut_s.borrowed_mb, b_mask, fg_eff)
            if cut_s.borrowed_mb is not None
            else fm_cur.mb
        )
        motions[fi] = FrameThingMotion(
            frame_idx=fm_cur.frame_idx,
            ma=ma_new,
            mb=mb_new,
            stiff_models=fm_cur.stiff_models,
            thrown_pct=fm_cur.thrown_pct,
            repaired_applied=fm_cur.repaired_applied,
            unconfirmed_mask=fm_cur.unconfirmed_mask,
        )
        preserved.append(fi)
    return {"borrowed_preserved_frames": preserved}


def station4_opt6b_hook(
    motions: Dict[int, FrameThingMotion],
    things_out: ThingsOrderOutput,
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    if not bool((switches or {}).get("opt6b_piece_checks", False)):
        return {"skipped": True, "reason": "opt6b_piece_checks_disabled"}
    return _preserve_borrowed_rim_station4(motions, things_out, time_out, grid)


def station4_opt6n_hook(
    motions: Dict[int, FrameThingMotion],
    things_out: ThingsOrderOutput,
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    if not bool((switches or {}).get("opt6n_borrow", False)):
        return {"skipped": True, "reason": "opt6n_borrow_disabled"}

    from stations.station4_thing_motion import STATION4_HOOKS

    if bool(switches.get("opt6b_piece_checks", False)) and (
        STATION4_HOOKS.get("opt6b_piece_checks") is station4_opt6b_hook
    ):
        return {"bundled_with_opt6b": True}
    return _preserve_borrowed_rim_station4(motions, things_out, time_out, grid)


def station4_bend_smooth_hook(
    motions: Dict[int, FrameThingMotion],
    things_out: ThingsOrderOutput,
    motion_in: MotionInOutput,
    time_out: TimeOutput,
    eff_source: Any,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Dict[str, Any]:
    """Station 4 hook for separate `bend_smooth` switch (localized strictly to departing component)."""
    if not bool((switches or {}).get("bend_smooth", False)):
        return {"skipped": True, "reason": "bend_smooth_disabled"}

    device = grid.device
    o_base = dict(ops.PLAIN_D0)
    k = time_out.pair_k
    scale_bend = float(switches.get("bend_smooth_scale", _NEUTRAL_SCALE))
    opt6f_mod = ext_modules.load_opt6_fold(grid.H, grid.W, device)

    P_cut = things_out.cuts_final[k]
    Q_cut = things_out.cuts_final[k + 1]
    P_tm = motions[k]
    Q_tm = motions[k + 1]
    z_flow = torch.zeros((2, grid.H, grid.W), dtype=torch.float32, device=device)

    def _preserve_borrowed_on_mask(
        cut_s: FrameCutState,
        ma_base: torch.Tensor,
        mb_base: torch.Tensor,
        ma_cand: torch.Tensor,
        mb_cand: torch.Tensor,
    ) -> Tuple[torch.Tensor, torch.Tensor]:
        if cut_s.borrowed_mask is None:
            return ma_cand, mb_cand
        b_mask = cut_s.borrowed_mask.to(device).bool()
        if not bool(b_mask.any()):
            return ma_cand, mb_cand
        b_ma = cut_s.borrowed_ma.to(device) if cut_s.borrowed_ma is not None else ma_base
        b_mb = cut_s.borrowed_mb.to(device) if cut_s.borrowed_mb is not None else mb_base
        return torch.where(b_mask[None], b_ma, ma_cand), torch.where(b_mask[None], b_mb, mb_cand)

    P_ma_in, P_mb_in = _preserve_borrowed_on_mask(P_cut, P_tm.ma, P_tm.mb, P_tm.ma, P_tm.mb)
    Q_ma_in, Q_mb_in = _preserve_borrowed_on_mask(Q_cut, Q_tm.ma, Q_tm.mb, Q_tm.ma, Q_tm.mb)
    P_proxy = _build_cut_proxy(P_cut, None, None, None, P_ma_in, P_mb_in, z_flow, z_flow)
    Q_proxy = _build_cut_proxy(Q_cut, None, None, None, Q_ma_in, Q_mb_in, z_flow, z_flow)

    nb_proxies: Dict[int, types.SimpleNamespace] = {}
    for fi in (k - 1, k + 2):
        c_nb = things_out.cuts_round0.get(fi)
        if c_nb is not None:
            nb_proxies[fi] = types.SimpleNamespace(bar=c_nb.bar, P=c_nb.owner_map)

    def _nb_lookup(_v: Any, idx_f: int, _o_c: Any, _rnd: int = 0) -> Optional[types.SimpleNamespace]:
        return nb_proxies.get(idx_f)

    opt6b_masks = {
        "to_fg_A": P_cut.borrowed_mask,
        "to_fg_B": Q_cut.borrowed_mask,
    }
    opts_bs = {
        "opt6_fold": 0,
        "bend_smooth": 1,
        "bend_smooth_scale": scale_bend,
    }

    with _plain_cache_shim():
        P_out, Q_out, _, pre_d = opt6f_mod.prepare_fold_cuts(
            eff_source,
            k,
            float(time_out.s_eff),
            P_proxy,
            Q_proxy,
            None,
            o_base,
            o_base,
            opts_bs,
            _nb_lookup,
            ops.fill,
            ops.mx,
            opt6b_masks=opt6b_masks,
        )

    P_ma_out, P_mb_out = _preserve_borrowed_on_mask(P_cut, P_tm.ma, P_tm.mb, P_out.ma, P_out.mb)
    Q_ma_out, Q_mb_out = _preserve_borrowed_on_mask(Q_cut, Q_tm.ma, Q_tm.mb, Q_out.ma, Q_out.mb)

    motions[k] = FrameThingMotion(
        frame_idx=P_tm.frame_idx,
        ma=P_ma_out,
        mb=P_mb_out,
        stiff_models=P_tm.stiff_models,
        thrown_pct=P_tm.thrown_pct,
        repaired_applied=P_tm.repaired_applied,
        unconfirmed_mask=P_tm.unconfirmed_mask,
    )
    motions[k + 1] = FrameThingMotion(
        frame_idx=Q_tm.frame_idx,
        ma=Q_ma_out,
        mb=Q_mb_out,
        stiff_models=Q_tm.stiff_models,
        thrown_pct=Q_tm.thrown_pct,
        repaired_applied=Q_tm.repaired_applied,
        unconfirmed_mask=Q_tm.unconfirmed_mask,
    )
    return dict(pre_d.get("bend_smooth_stats", {"scale": scale_bend, "n_changed_half_A": 0, "n_changed_half_B": 0}))


def run_station6_fold(
    A: Tuple[torch.Tensor, ...],
    B: Tuple[torch.Tensor, ...],
    s_eff: float,
    P_cut: FrameCutState,
    Q_cut: FrameCutState,
    fg4_P: torch.Tensor,
    fg4_Q: torch.Tensor,
    P_tm: FrameThingMotion,
    Q_tm: FrameThingMotion,
    bg_out: BackgroundOutput,
    O: torch.Tensor,
    C: torch.Tensor,
    fr: torch.Tensor,
    idx: torch.Tensor,
    pasted_fg4: torch.Tensor,
    things_out: ThingsOrderOutput,
    switches: Dict[str, Any],
    grid: ops.Grid,
) -> Tuple[
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    torch.Tensor,
    Optional[torch.Tensor],
    Dict[str, Any],
]:
    """Station 6 fold collision resolver (`opt6f_fold_rule=True`): 0.0 ULP on non-colliding/undecided regions."""
    if not bool((switches or {}).get("opt6f_fold_rule", False)):
        return O, C, fr, idx, pasted_fg4, None, {"skipped": True, "reason": "opt6f_fold_rule_disabled"}

    device = grid.device
    o_base = dict(ops.PLAIN_D0)
    opt6f_mod = ext_modules.load_opt6_fold(grid.H, grid.W, device)

    P_proxy = _build_cut_proxy(
        P_cut, None, None, None, P_tm.ma, P_tm.mb, bg_out.ba_k, bg_out.bb_k, fg4_override=fg4_P
    )
    Q_proxy = _build_cut_proxy(
        Q_cut, None, None, None, Q_tm.ma, Q_tm.mb, bg_out.ba_k1, bg_out.bb_k1, fg4_override=fg4_Q
    )

    raw_pre = things_out.hook_diagnostics.get("opt6f_fold_rule")
    pre_stats = (
        {k_: v_ for k_, v_ in raw_pre.items() if not torch.is_tensor(v_)}
        if isinstance(raw_pre, dict)
        else {}
    )
    opts_6f = {
        "opt6_fold": 1,
        "opt6_fold_scale": float(switches.get("opt6f_scale", _NEUTRAL_SCALE)),
        "bend_smooth": int(bool(switches.get("bend_smooth", False))),
        # opt2_black_bar is owned and cache-keyed strictly by Station 7 (where bar masks live and
        # fetch_clamped + lock_bar_output run); keep Station 6 independent of Station 7 switches.
        "opt2": 0,
    }

    O_work = O.clone()
    C_work = C.clone()
    fr_work = fr.clone()
    idx_work = idx.clone()
    fold_info: Dict[str, Any] = {}
    cub_wrap = lambda M_c, dx_c, dy_c: ops.cub(M_c, dx_c, dy_c, grid)

    O_out, C_out, fr_out, idx_out = opt6f_mod.resolve_fold_collisions(
        A,
        B,
        float(s_eff),
        P_proxy,
        Q_proxy,
        O_work,
        C_work,
        fr_work,
        idx_work,
        o_base,
        opts_6f,
        pre_stats,
        fold_info,
        cub_wrap,
        grid.X4,
        grid.Y4,
    )

    changed4 = (fr_out != fr) | (idx_out != idx)
    pasted_out = pasted_fg4
    if bool(changed4.any()):
        H4, W4 = fr_out.shape[-2:]
        q_safe = idx_out.clamp(0, H4 * W4 - 1).reshape(-1)
        src_fg_a = fg4_P.reshape(-1)[q_safe].reshape(H4, W4)
        src_fg_b = fg4_Q.reshape(-1)[q_safe].reshape(H4, W4)
        src_is_fg = torch.where(
            fr_out == 0, src_fg_a, torch.where(fr_out == 1, src_fg_b, torch.zeros_like(pasted_fg4))
        )
        pasted_out = torch.where(changed4, src_is_fg, pasted_fg4)

    mark_fold4 = fold_info.get("mark_opt6_fold")
    fold_stats = dict(fold_info.get("opt6_fold_stats", {}))
    return O_out, C_out, fr_out, idx_out, pasted_out, mark_fold4, fold_stats


def register(register_fn: Callable[[str, Callable[..., Dict[str, Any]]], None]) -> None:
    """Auto-register Station 3 hooks strictly into unset global slots (or all 3 for custom registrars)."""
    from stations.station3_things_order import STATION3_HOOKS, register_station3_hook

    use_global_guard = register_fn is register_station3_hook
    for name, fn in (
        ("opt6b_piece_checks", station3_opt6b_hook),
        ("opt6n_borrow", station3_opt6n_hook),
        ("opt6f_fold_rule", station3_opt6f_hook),
    ):
        if (not use_global_guard) or (STATION3_HOOKS.get(name) is None):
            register_fn(name, fn)


def register_station4(register_fn: Callable[[str, Callable[..., Dict[str, Any]]], None]) -> None:
    """Auto-register Station 4 hooks strictly into unset global slots (or all 3 for custom registrars)."""
    from stations.station4_thing_motion import STATION4_HOOKS, register_station4_hook

    use_global_guard = register_fn is register_station4_hook
    for name, fn in (
        ("opt6b_piece_checks", station4_opt6b_hook),
        ("opt6n_borrow", station4_opt6n_hook),
        ("bend_smooth", station4_bend_smooth_hook),
    ):
        if (not use_global_guard) or (STATION4_HOOKS.get(name) is None):
            register_fn(name, fn)
