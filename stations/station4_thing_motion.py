"""station4_thing_motion.py: Station 4 — Motion of a thing.

Fixed invariants:
  - Smooth bending motion per pixel inside a thing (never one stiff motion for the whole thing).
  - Outside a thing, its motion only extends smoothly from the rim.

Switches owned by Station 4 (and ONLY Station 4):
  - `thing_outlier_rule`: bool (2-round outlier throw-out against same-thing neighbours unless pixel-proven)
  - `bg_no_vote_in_thing`: bool (pixels carrying background motion have zero vote inside a thing)
  - `thing_stiff_referee`: bool (fit up to 4 shift+turn+zoom stiff models as base & near/wide referee)
  - `bend_smooth`: bool (separate localized break-preserving sheet smoothing near departing internal clusters)
  - `bend_smooth_scale`: float (monotonic +-30% sensitivity scale for bend_smooth, independent of opt6f_scale)
"""
from __future__ import annotations

from typing import Any, Callable, Dict, List, Optional, Tuple
import torch
import torch.nn.functional as Fn

from contracts import (
    FrameCutState,
    FrameThingMotion,
    MotionInOutput,
    RepairedFrameMotion,
    ThingMotionOutput,
    ThingsOrderOutput,
    TimeOutput,
)
import ops

# Clean documented Station 4 hook registry for Hand-over B (6b / 6f / 6n borrowed motion).
# Runs AFTER Station 4 computes smooth thing motion (ma, mb) so borrowed velocities are NEVER overwritten!
# Signature of each Station 4 hook callable:
#   hook_fn(motions, things_out, motion_in, time_out, eff_source, switches, grid) -> Dict[str, Any]
# Hooks may update `motions[fi].ma / mb` directly OR return {"borrowed_motion": {fi: (ma, mb, mask)}, ...}.
STATION4_HOOKS: Dict[str, Optional[Callable[..., Dict[str, Any]]]] = {
    "opt6b_piece_checks": None,
    "opt6f_fold_rule": None,
    "opt6n_borrow": None,
    "bend_smooth": None,
}


def register_station4_hook(name: str, fn: Callable[..., Dict[str, Any]]) -> None:
    """Register a Station 4 hook (e.g. 6b/6n borrowed motion or bend_smooth) that runs after thing motion fitting."""
    if name not in STATION4_HOOKS:
        raise KeyError(f"Unknown Station 4 hook {name!r}; valid hooks={list(STATION4_HOOKS)}")
    STATION4_HOOKS[name] = fn


def _try_autoload_station4_hooks() -> None:
    """If a drop-in dj-base/stations/opt6b_hook.py exposes `register_station4`, auto-register it."""
    if all(STATION4_HOOKS.get(k) is not None for k in ("opt6b_piece_checks", "opt6n_borrow", "bend_smooth")):
        return
    try:
        import stations.opt6b_hook as hook_mod  # type: ignore[import-not-found]
    except ModuleNotFoundError as exc:
        if exc.name != "stations.opt6b_hook":
            raise
        return
    if hasattr(hook_mod, "register_station4"):
        hook_mod.register_station4(register_station4_hook)


def _compute_thing_motion_l12(
    cut_state: FrameCutState,
    I_frame: torch.Tensor,
    nb_next: Optional[torch.Tensor],
    nb_prev: Optional[torch.Tensor],
    switches: Dict[str, Any],
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
) -> FrameThingMotion:
    """Compute smooth bending thing motion (ma, mb) matching frozen_L12 plain.py:47-67 bit-for-bit."""
    use_outlier = bool(switches.get("thing_outlier_rule", True))
    use_bg_no_vote = bool(switches.get("bg_no_vote_in_thing", True))
    use_stiff_ref = bool(switches.get("thing_stiff_referee", True))

    H, W, HC, WC = grid.H, grid.W, grid.HC, grid.WC
    d, T, e, tr, va, vb = [q.float() for q in cut_state.mats]
    fg = cut_state.fg
    bg_gate = (d > T) if use_bg_no_vote else torch.ones_like(fg)

    cell = lambda q: Fn.avg_pool2d(q[None], 4)[0]
    inn = -Fn.max_pool2d(-fg.float()[None, None], 9, 1, 4)[0, 0]
    w = inn * (tr > 0.7) * (e < 1.5) * bg_gate
    wc = cell(w[None])[0]
    wc = wc * (wc > 0.7)
    vac = cell(va * w) / cell(w[None]).clamp(min=1e-3)
    vbc = cell(vb * w) / cell(w[None]).clamp(min=1e-3)

    M_models: List[torch.Tensor] = ops.stiff_models(vac, wc, H, W) if use_stiff_ref else []

    if not M_models:
        if use_stiff_ref or (not use_outlier):
            # Exact frozen_L12 plain.py:50 fallback when stiff_models returns empty (0.0 ULP parity)
            ma, mb = [
                ops.fill(ops.blur(v, fg * (0.05 + tr.clamp(max=2)), o["sig"]), ops.mx(fg, 1).float(), 1e-3)
                for v in (va, vb)
            ]
            return FrameThingMotion(
                frame_idx=cut_state.frame_idx,
                ma=ma,
                mb=mb,
                stiff_models=[],
                thrown_pct=0.0,
            )
        # Stiff referee OFF, outlier rule ON: smooth base from wide blur, reject outliers vs near blur
        lim_ = o["apart"]
        out_m: Dict[str, torch.Tensor] = {}
        thrown_pcts: List[float] = []
        for nm, v, J in (("ma", va, nb_next), ("mb", vb, nb_prev)):
            u = fg * (tr + 0.05) * (e < 2) * bg_gate
            for _ in range(2):
                cen = ops.blur(v, u + 1e-6, 3.0)
                bad = (v - cen).norm(dim=0) > lim_
                if J is not None:
                    f_err = lambda m_: Fn.avg_pool2d(
                        ((ops.bil(J, grid.X + m_[0], grid.Y + m_[1]) - I_frame).abs() * grid.WT).sum(0)[None, None],
                        3,
                        1,
                        1,
                    )[0, 0] / cut_state.sc
                    bad &= ~((f_err(cen) > f_err(v) + 1.5) & (f_err(v) < 1) & (tr > 1))
                u = u * (~bad)
            inn2 = u * fg
            wide = ops.blur(v, inn2 + 1e-6, 14.0)
            num = ops.blur(v - wide, inn2 + 1e-6, o["fine"])
            sup = ops.blur(inn2[None], torch.ones_like(inn2), o["fine"])[0]
            mm = wide + num * (sup / (sup + 0.1))
            out_m[nm] = torch.where(fg[None], mm, ops.fill(mm, fg.float(), 1e-3))
            thrown_pcts.append(100.0 * float(((u <= 0) & fg).float().sum() / fg.float().sum().clamp(min=1)))
        return FrameThingMotion(
            frame_idx=cut_state.frame_idx,
            ma=out_m["ma"],
            mb=out_m["mb"],
            stiff_models=[],
            thrown_pct=max(thrown_pcts) if thrown_pcts else 0.0,
        )

    # Exact frozen_L12 plain.py:51-67 path (bit-for-bit when all 3 switches are True)
    near_ = lambda c, v: (ops.stiff_at(c, grid.X, grid.Y, H, W) - v).norm(dim=0)
    r = torch.stack([near_(c, va) for c in M_models])
    k_mod = r.argmin(0)
    good = (r.amin(0) < 4) & fg & (tr > 0.5) & bg_gate
    cy, cx = torch.meshgrid(
        torch.arange(HC, device=device) * 4 + 2.0,
        torch.arange(WC, device=device) * 4 + 2.0,
        indexing="ij",
    )
    kc = torch.stack([(ops.stiff_at(c, cx, cy, H, W) - vac).norm(dim=0) for c in M_models]).argmin(0)
    Mb: List[torch.Tensor] = []
    for n_idx, c in enumerate(M_models):
        u_c = (wc * (kc == n_idx)).flatten()
        q = torch.nonzero(u_c > 0)[:, 0]
        cb = -c
        for t_rad in (8.0, 4.0, 3.0):
            f_ = vbc.reshape(2, -1).T[q]
            e_ = (ops.stiff_at(cb, cx.flatten()[q], cy.flatten()[q], H, W).T - f_).norm(dim=1)
            z_ = u_c[q] * (1 - (e_ / t_rad) ** 2).clamp(min=0)
            cb = ops.stiff_solve(cx.flatten()[q], cy.flatten()[q], f_, z_, H, W) if z_.sum() > 10 else cb
        Mb.append(cb)

    w_ = ops.fill(
        ops.blur(torch.stack([(good & (k_mod == n_idx)).float() for n_idx in range(len(M_models))]), good.float() + 1e-4, o["join"]),
        good.float(),
        1e-2,
    )
    w_ = w_ / w_.sum(0).clamp(min=1e-3)
    stiff_pair = [sum(w_[n_idx] * ops.stiff_at(c, grid.X, grid.Y, H, W) for n_idx, c in enumerate(L_m)) for L_m in (M_models, Mb)]

    lim_ = o["apart"]
    res_m: Dict[str, torch.Tensor] = {}
    thrown_pcts: List[float] = []
    for nm, v, J, st_ in (("ma", va, nb_next, stiff_pair[0]), ("mb", vb, nb_prev, stiff_pair[1])):
        u = fg * (tr + 0.05) * (e < 2) * bg_gate
        if use_outlier:
            for _ in range(2):
                n1, n2 = ops.blur(v, u + 1e-6, 3.0), ops.blur(v, u + 1e-6, 14.0)
                dis = (n1 - n2).norm(dim=0) > 2 * lim_
                cen = torch.where(
                    dis[None],
                    torch.where(((n1 - st_).norm(dim=0) < (n2 - st_).norm(dim=0))[None], n1, n2),
                    n1,
                )
                bad = (v - cen).norm(dim=0) > lim_
                if J is not None:
                    f_err = lambda m_: Fn.avg_pool2d(
                        ((ops.bil(J, grid.X + m_[0], grid.Y + m_[1]) - I_frame).abs() * grid.WT).sum(0)[None, None],
                        3,
                        1,
                        1,
                    )[0, 0] / cut_state.sc
                    bad &= ~((f_err(cen) > f_err(v) + 1.5) & (f_err(v) < 1) & (tr > 1))
                u = u * (~bad)
        inn2 = u * fg
        num = ops.blur(v - st_, inn2 + 1e-6, o["fine"])
        sup = ops.blur(inn2[None], torch.ones_like(inn2), o["fine"])[0]
        wide = ops.blur(v - st_, inn2 + 1e-6, 14.0)
        ws = ops.blur(inn2[None], torch.ones_like(inn2), 14.0)[0]
        wide = wide * (ws / (ws + 0.05))
        mm = st_ + wide + (num - wide) * (sup / (sup + 0.1))
        res_m[nm] = torch.where(fg[None], mm, ops.fill(mm, fg.float(), 1e-3))
        thrown_pcts.append(100.0 * float(((u <= 0) & fg).float().sum() / fg.float().sum().clamp(min=1)))

    return FrameThingMotion(
        frame_idx=cut_state.frame_idx,
        ma=res_m["ma"],
        mb=res_m["mb"],
        stiff_models=M_models,
        thrown_pct=max(thrown_pcts) if thrown_pcts else 0.0,
    )


def _compute_thing_motion_opt4(
    cut_state: FrameCutState,
    I_frame: torch.Tensor,
    nb_next: Optional[torch.Tensor],
    nb_prev: Optional[torch.Tensor],
    motion_in: MotionInOutput,
    grid: ops.Grid,
    device: torch.device,
    o: Dict[str, Any],
) -> FrameThingMotion:
    """Compute per-component opt4 confirmed-only thing motion (via opt4_unsure.apply_opt4_cut_rest)."""
    import ext_modules

    opt4_mod = ext_modules.load_opt4(grid.H, grid.W, device)

    class _SFShim:
        @staticmethod
        def models(v, w, most=4, tol=2.0, least=0.04, tries=96):
            return ops.stiff_models(v, w, grid.H, grid.W, most=most, tol=tol, least=least, tries=tries)

        @staticmethod
        def at(c, x, y):
            return ops.stiff_at(c, x, y, grid.H, grid.W)

        @staticmethod
        def solve(x, y, v, w):
            return ops.stiff_solve(x, y, v, w, grid.H, grid.W)

    class _CutProxy:
        pass

    proxy = _CutProxy()
    proxy.P = cut_state.owner_map
    proxy.o = o
    proxy.opts = {"opt4": 1, "opt4_scale": motion_in.opt4_scale, "opt4_hold": int(motion_in.opt4_hold)}
    proxy.mats = cut_state.mats
    proxy.fg = cut_state.fg
    proxy.bar = cut_state.bar
    proxy.barp = cut_state.barp
    proxy.wa = cut_state.wa
    proxy.wb = cut_state.wb
    proxy.I = I_frame
    proxy.nb = (nb_next, nb_prev)
    proxy.sc = cut_state.sc

    opt4_mod.apply_opt4_cut_rest(proxy, ops.fill, ops.blur, ops.calm, ops.mx, _SFShim)
    return FrameThingMotion(
        frame_idx=cut_state.frame_idx,
        ma=proxy.ma,
        mb=proxy.mb,
        stiff_models=list(getattr(proxy, "M", [])),
        thrown_pct=float(getattr(proxy, "thrown", 0.0)),
        unconfirmed_mask=getattr(proxy, "unconfirmed_fg", None),
    )


def _apply_repaired_thing_plug(
    fm: FrameThingMotion,
    cut_state: FrameCutState,
    rep: RepairedFrameMotion,
) -> FrameThingMotion:
    """Apply frozen_M PLUG to thing motion (ma, mb) inside cut (exact soft\\repair\\frozen_M\\L12 PLUG)."""
    T = rep.thing_map.to(fm.ma.device)
    un = rep.un_scene.to(fm.ma.device)
    fg = cut_state.fg
    ma, mb = fm.ma, fm.mb
    applied = False
    if rep.a is not None:
        v, on = rep.a[0].to(ma.device), rep.a[1].to(ma.device)
        f = (on & ((T > 0) | un) & fg).float()
        if float(f.sum()) > 100.0:
            ma = torch.where(f[None] > 0, v, ops.fill(v, f, 1e-3))
            applied = True
    if rep.b is not None:
        v, on = rep.b[0].to(mb.device), rep.b[1].to(mb.device)
        f = (on & ((T > 0) | un) & fg).float()
        if float(f.sum()) > 100.0:
            mb = torch.where(f[None] > 0, v, ops.fill(v, f, 1e-3))
            applied = True
    return FrameThingMotion(
        frame_idx=fm.frame_idx,
        ma=ma,
        mb=mb,
        stiff_models=fm.stiff_models,
        thrown_pct=fm.thrown_pct,
        repaired_applied=applied,
        unconfirmed_mask=fm.unconfirmed_mask,
    )


def run_station4_thing_motion(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    things_out: ThingsOrderOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> ThingMotionOutput:
    """Station 4: compute smooth bending motion inside things for pair frames k and k+1."""
    o = dict(ops.PLAIN_D0)
    k = time_out.pair_k
    I_ref = eff_source.frame(k)[2].to(device)
    H, W = I_ref.shape[-2:]
    grid = ops.get_grid(H, W, device)

    motions: Dict[int, FrameThingMotion] = {}
    diag: Dict[str, Any] = {}
    for fi in (k, k + 1):
        cut_s = things_out.cuts_final[fi]
        I_f = eff_source.frame(fi)[2].to(device)
        nb_n = eff_source.frame(fi + 1)[2].to(device) if fi + 1 <= eff_source.hi else None
        nb_p = eff_source.frame(fi - 1)[2].to(device) if fi - 1 >= eff_source.lo else None

        if motion_in.opt4_active:
            fm = _compute_thing_motion_opt4(cut_s, I_f, nb_n, nb_p, motion_in, grid, device, o)
        else:
            fm = _compute_thing_motion_l12(cut_s, I_f, nb_n, nb_p, switches, grid, device, o)

        if motion_in.repaired is not None and fi in motion_in.repaired:
            fm = _apply_repaired_thing_plug(fm, cut_s, motion_in.repaired[fi])

        # Preserve any borrowed motion attached by a Station 3 hook (never silently overwritten by Station 4!)
        borrowed_s3 = False
        if cut_s.borrowed_mask is not None:
            b_mask = cut_s.borrowed_mask.to(device).bool()
            if bool(b_mask.any()):
                ma_new = (
                    torch.where(b_mask[None], cut_s.borrowed_ma.to(device), fm.ma)
                    if cut_s.borrowed_ma is not None
                    else fm.ma
                )
                mb_new = (
                    torch.where(b_mask[None], cut_s.borrowed_mb.to(device), fm.mb)
                    if cut_s.borrowed_mb is not None
                    else fm.mb
                )
                fm = FrameThingMotion(
                    frame_idx=fm.frame_idx,
                    ma=ma_new,
                    mb=mb_new,
                    stiff_models=fm.stiff_models,
                    thrown_pct=fm.thrown_pct,
                    repaired_applied=fm.repaired_applied,
                    unconfirmed_mask=fm.unconfirmed_mask,
                )
                borrowed_s3 = True

        motions[fi] = fm
        diag[f"frame_{fi}"] = {
            "n_stiff_models": len(fm.stiff_models),
            "thrown_pct": round(fm.thrown_pct, 3),
            "repaired_applied": fm.repaired_applied,
            "borrowed_from_station3": borrowed_s3,
        }

    # Invoke registered Station 4 hooks (6b / 6n / 6f / bend_smooth) AFTER base motion fitting!
    hook_diagnostics: Dict[str, Any] = {}
    active_hooks = [
        hname
        for hname in ("opt6b_piece_checks", "opt6n_borrow", "opt6f_fold_rule", "bend_smooth")
        if bool(switches.get(hname, False))
    ]
    if active_hooks:
        _try_autoload_station4_hooks()
        for hname in active_hooks:
            fn4 = STATION4_HOOKS.get(hname)
            if fn4 is None:
                if hname == "bend_smooth":
                    raise NotImplementedError(
                        "Switch 'bend_smooth' is enabled, but no Station 4 hook is registered yet. "
                        "Drop in dj-base/stations/opt6b_hook.py or call register_station4_hook('bend_smooth', fn)."
                    )
                continue
            res_h = fn4(motions, things_out, motion_in, time_out, eff_source, switches, grid)
            if isinstance(res_h, dict) and isinstance(res_h.get("borrowed_motion"), dict):
                for fi_b, spec_b in res_h["borrowed_motion"].items():
                    if fi_b not in motions or spec_b is None:
                        continue
                    b_ma, b_mb, b_mask = spec_b
                    bm = b_mask.to(device).bool()
                    if bool(bm.any()):
                        fm_cur = motions[fi_b]
                        motions[fi_b] = FrameThingMotion(
                            frame_idx=fm_cur.frame_idx,
                            ma=torch.where(bm[None], b_ma.to(device), fm_cur.ma) if b_ma is not None else fm_cur.ma,
                            mb=torch.where(bm[None], b_mb.to(device), fm_cur.mb) if b_mb is not None else fm_cur.mb,
                            stiff_models=fm_cur.stiff_models,
                            thrown_pct=fm_cur.thrown_pct,
                            repaired_applied=fm_cur.repaired_applied,
                            unconfirmed_mask=fm_cur.unconfirmed_mask,
                        )
            hook_diagnostics[hname] = res_h

    return ThingMotionOutput(motions=motions, diagnostics=diag, hook_diagnostics=hook_diagnostics)
