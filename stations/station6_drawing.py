"""station6_drawing.py: Station 6 — Drawing.

Fixed invariants:
  - Things pasted whole over clean background from Station 5.
  - Part-pixel cubic chroma fetching, one source frame per patch (preserving L12 bit-for-bit when L12 switches are on).
  - Never averages A and B.

Switches owned by Station 6 (and ONLY Station 6):
  - `soft_share`: bool (continuous rim soft share & old/new background exchange)
  - `opt5_rim_limits`: bool (strictly bound soft share and decontaminated colour within local [thing, bg], opt5_rim.py)
  - `opt5_scale`: float (monotonic +-30% sensitivity scale for opt5_rim_limits)
  - `outline_pull`: bool (4K outline pull along colour projection)
  - `outline_smoothing`: bool (isophote smoothing along the outline via along())
"""
from __future__ import annotations

from typing import Any, Dict, Optional, Tuple
import torch
import torch.nn.functional as Fn

from contracts import (
    BackgroundOutput,
    DrawingOutput,
    FrameCutState,
    MotionInOutput,
    ThingMotionOutput,
    ThingsOrderOutput,
    TimeOutput,
)
import ops


def _apply_outline_pull(
    fg4: torch.Tensor,
    Y: torch.Tensor,
    U: torch.Tensor,
    W3: torch.Tensor,
    kn: torch.Tensor,
    sc: float,
    r: int,
    grid: ops.Grid,
) -> torch.Tensor:
    """Exact frozen_L12 plain.py:pull() refining 4K fg4 within r pixels of the outline."""
    f = fg4.float()
    ins = -Fn.max_pool2d(-f[None, None], 2 * r + 1, 1, r)[0, 0]
    out = 1 - Fn.max_pool2d(f[None, None], 2 * r + 1, 1, r)[0, 0]
    P3 = torch.stack([Y, ops.u2(U[0]), ops.u2(U[1])])
    bl = lambda w: Fn.avg_pool2d((P3 * w)[None], 4 * r + 1, 1, 2 * r)[0] / Fn.avg_pool2d(
        w[None, None], 4 * r + 1, 1, 2 * r
    )[0, 0].clamp(min=1e-3)
    n_ = lambda w: Fn.avg_pool2d(w[None, None], 4 * r + 1, 1, 2 * r)[0, 0] > 0.02
    T = bl(ins)
    B = torch.where(kn[None], W3, bl(out))
    dd = T - B
    n2 = (dd * dd * grid.WT).sum(0)
    e = ((P3 - B) * dd * grid.WT).sum(0) / n2.clamp(min=1)
    G = Fn.avg_pool2d(Fn.pad(f[None, None], (r,) * 4, mode="replicate"), 2 * r + 1, 1)[0, 0]
    e = ops.along(e.clamp(0, 1), G, (1, 2, 4))
    band = (G > 0) & (G < 1) & n_(ins) & (kn | n_(out)) & (n2 ** 0.5 > 4 * sc)
    return torch.where(band, e > 0.5, fg4)


def _resolve_fg4(
    cut_s: FrameCutState,
    F_frame: Tuple[torch.Tensor, torch.Tensor, torch.Tensor],
    do_pull: bool,
    r_pull: int,
    grid: ops.Grid,
    ablate_no_fullsize_cut: bool = False,
) -> torch.Tensor:
    base_fg4 = ops.u2(cut_s.fg) if ablate_no_fullsize_cut else cut_s.fg4_pre_pull
    if do_pull and cut_s.fix_Y0 is not None and cut_s.fix_C0 is not None and cut_s.fix_known is not None:
        W3 = torch.stack([cut_s.fix_Y0, ops.u2(cut_s.fix_C0[0]), ops.u2(cut_s.fix_C0[1])])
        return _apply_outline_pull(
            base_fg4, F_frame[0], F_frame[1], W3, cut_s.fix_known, cut_s.sc, r_pull, grid
        )
    return base_fg4


def run_station6_drawing(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: MotionInOutput,
    things_out: ThingsOrderOutput,
    thing_motion: ThingMotionOutput,
    bg_out: BackgroundOutput,
    switches: Dict[str, Any],
    device: torch.device,
    *,
    ablate_no_fullsize_cut: bool = False,
) -> DrawingOutput:
    """Station 6: paste things whole over clean background with rim exchange & cubic chroma."""
    o = dict(ops.PLAIN_D0)
    use_soft_share = bool(switches.get("soft_share", True))
    use_opt5 = bool(switches.get("opt5_rim_limits", False))
    opt5_scale = float(switches.get("opt5_scale", 1.0))
    use_pull = bool(switches.get("outline_pull", True))
    use_smooth = bool(switches.get("outline_smoothing", True))

    o["share"] = 1 if use_soft_share else 0
    o["smooth"] = 1 if use_smooth else 0
    o["pull"] = ops.PLAIN_D0["pull"] if use_pull else 0

    k = time_out.pair_k
    s = time_out.s_eff
    A = tuple(t.to(device) for t in eff_source.frame(k))
    B = tuple(t.to(device) for t in eff_source.frame(k + 1))
    H, W = A[2].shape[-2:]
    grid = ops.get_grid(H, W, device)

    P_cut = things_out.cuts_final[k]
    Q_cut = things_out.cuts_final[k + 1]
    P_tm = thing_motion.motions[k]
    Q_tm = thing_motion.motions[k + 1]

    fg4_P = _resolve_fg4(
        P_cut, A, use_pull, ops.PLAIN_D0["pull"], grid, ablate_no_fullsize_cut=ablate_no_fullsize_cut
    )
    fg4_Q = _resolve_fg4(
        Q_cut, B, use_pull, ops.PLAIN_D0["pull"], grid, ablate_no_fullsize_cut=ablate_no_fullsize_cut
    )

    O = bg_out.O_bg.clone()
    C = bg_out.C_bg.clone()
    fr = bg_out.fb.clone()
    idx = bg_out.ib.clone()
    pasted_fg4 = torch.zeros((2 * H, 2 * W), dtype=torch.bool, device=device)
    lo = lambda z: z[..., ::2, ::2]

    def _paste(
        cut_s: FrameCutState,
        fg4_cur: torch.Tensor,
        F_frame: Tuple[torch.Tensor, ...],
        m: torch.Tensor,
        t: float,
        n_src: int,
        only: torch.Tensor,
        Wo: Optional[Tuple[torch.Tensor, torch.Tensor, torch.Tensor]],
    ) -> None:
        nonlocal O, C, fr, idx, pasted_fg4
        x, y = ops.back(m, t, grid)
        xy_fin = torch.isfinite(x) & torch.isfinite(y)
        x_s = torch.where(xy_fin, x, torch.zeros_like(x))
        y_s = torch.where(xy_fin, y, torch.zeros_like(y))
        ix, iy = (2 * x_s).floor().long(), (2 * y_s).floor().long()
        ins = xy_fin & (ix >= 0) & (ix < 2 * W) & (iy >= 0) & (iy < 2 * H)
        al = fg4_cur.float()
        if o["grow"]:
            al = Fn.max_pool2d(al[None, None], 2 * o["grow"] + 1, 1, o["grow"])[0, 0]
        a = Fn.avg_pool2d(al[None, None], 5, 1, 2)[0, 0] if o["soft"] else al
        q = iy.clamp(0, 2 * H - 1) * 2 * W + ix.clamp(0, 2 * W - 1)
        on = ins & (ops.rd4(al, ix, iy) > 0) & only
        aa = torch.where(on, ops.rd4(a, ix, iy), 0.0)
        aa = torch.where(aa > 0.999, 1.0, aa)
        y_ = F_frame[0].reshape(-1)[q.reshape(-1)].reshape(2 * H, 2 * W)
        c_ = ops.cub(F_frame[1], lo(ix - grid.X4), lo(iy - grid.Y4), grid)
        al2 = lo(aa)

        if use_opt5 and o["soft"] and Wo is not None:
            import ext_modules

            opt5_mod = ext_modules.load_opt5()

            class _CutRimProxy:
                fg = cut_s.fg
                fg4 = fg4_cur
                sc = cut_s.sc
                bar = cut_s.bar

            cub_wrap = lambda M_c, dx_c, dy_c: ops.cub(M_c, dx_c, dy_c, grid)
            y_, c_, on, aa, al2 = opt5_mod.apply_opt5_rim(
                _CutRimProxy(),
                F_frame,
                m,
                ix,
                iy,
                q,
                ins,
                only,
                al,
                a,
                y_,
                c_,
                O,
                C,
                Wo,
                o,
                {"opt5": 1, "opt5_scale": opt5_scale, "opt2": 0},
                ops.fill,
                ops.along,
                cub_wrap,
                ops.rd4,
                ops.u2,
                grid.WT,
                grid.X4,
                grid.Y4,
            )
        else:
            if o["soft"] and Wo is not None:
                wo, wc, kn = Wo
                if o["share"]:
                    h = ops.u2(1.5 + m.norm(dim=0) * o["shut"]).clamp(max=16.0)
                    g4 = fg4_cur.float()
                    G = torch.zeros_like(g4)
                    for r_b, lo_, hi_ in ((2, 0.0, 3.0), (4, 3.0, 6.0), (8, 6.0, 12.0), (16, 12.0, 99.0)):
                        G = torch.where(
                            (h >= lo_) & (h < hi_),
                            Fn.avg_pool2d(Fn.pad(g4[None, None], (r_b,) * 4, mode="replicate"), 2 * r_b + 1, 1)[0, 0],
                            G,
                        )
                    ins_ = -Fn.max_pool2d(-cut_s.fg.float()[None, None], 5, 1, 2)[0, 0]
                    I3 = torch.cat([Fn.avg_pool2d(F_frame[0][None, None], 2)[0], F_frame[1]])
                    Tc = ops.fill(I3, ins_, 1e-3)
                    Wh = torch.cat([Fn.avg_pool2d(wo[None, None], 2)[0], wc])
                    dd = Tc - Wh
                    n2 = (dd * dd * grid.WT).sum(0)
                    P3 = torch.stack([F_frame[0], ops.u2(F_frame[1][0]), ops.u2(F_frame[1][1])])
                    W3 = torch.stack([wo, ops.u2(wc[0]), ops.u2(wc[1])])
                    est = ((P3 - W3) * ops.u2(dd) * grid.WT).sum(0) / ops.u2(n2).clamp(min=1)
                    est = ops.along(est.clamp(0, 1), G, (1, 2, 4) if o["smooth"] else ())
                    clear = kn & (ops.u2(n2) ** 0.5 > 4 * cut_s.sc)
                    a_ = torch.where(clear, torch.minimum(torch.maximum(est, G - 0.4), G + 0.4).clamp(0, 1), g4)
                    a_ = torch.where(G >= 0.999, 1.0, torch.where(G <= 0.001, 0.0, a_))
                    a_ = torch.where(a_ < 0.03, 0.0, torch.where(a_ > 0.97, 1.0, a_))
                    on = ins & (ops.rd4(a_, ix, iy) > 0) & only
                    aa = torch.where(on, ops.rd4(a_, ix, iy), 0.0)
                    al2 = lo(aa)
                kn_ = kn.reshape(-1)[q.reshape(-1)].reshape(2 * H, 2 * W)
                y2 = y_ + (1 - aa) * (O - wo.reshape(-1)[q.reshape(-1)].reshape(2 * H, 2 * W))
                y_ = torch.where(kn_ & (aa < 1), y2, y_)
                c2 = c_ + (1 - al2) * (C - ops.cub(wc, lo(ix - grid.X4), lo(iy - grid.Y4), grid))
                c_ = torch.where((lo(kn_) & (al2 < 1))[None], c2, c_)
            if o["soft"] and Wo is not None and o["keep"]:
                rim = (aa > 0) & (aa < 1)
                Ti = torch.where(fg4_cur, F_frame[0], torch.nan)
                r_ = 3
                hi = Fn.max_pool2d(torch.nan_to_num(Ti, nan=-1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
                lw = -Fn.max_pool2d(-torch.nan_to_num(Ti, nan=1e4)[None, None], 2 * r_ + 1, 1, r_)[0, 0]
                hi, lw = ops.rd4(hi, ix, iy), ops.rd4(lw, ix, iy)
                ok = rim & (hi > -1e3)
                y_ = torch.where(
                    ok,
                    torch.minimum(torch.maximum(y_, torch.minimum(lw, O) - 8), torch.maximum(hi, O) + 8),
                    y_,
                )

        O = torch.where(on, y_, O)
        C = torch.where(lo(on)[None], c_, C)
        fr = torch.where(on, n_src, fr)
        idx = torch.where(on, q, idx)
        pasted_fg4 = pasted_fg4 | on

    all_ = torch.ones(2 * H, 2 * W, dtype=torch.bool, device=device)

    # 1. Paste what of the things only the other frame (B) has (outside A or hidden behind P)
    xo, yo = ops.back(Q_tm.mb, 1 - s, grid)
    v_q = ops.bil(Q_tm.mb, xo, yo)
    xa, ya = xo + v_q[0], yo + v_q[1]
    out_q = (xa < 1) | (xa > W - 1) | (ya < 1) | (ya > H - 1)
    hid_q = ops.rd4(fg4_P.long(), (2 * xa).long(), (2 * ya).long()) > 0
    _paste(Q_cut, fg4_Q, B, Q_tm.mb, 1 - s, 1, out_q | hid_q, None)

    # 2. Paste closest-frame (A) things on top with rim background exchange
    Wo = (bg_out.Wo_Y0, bg_out.Wo_C0, bg_out.Wo_seen) if (o["soft"] and bg_out.Wo_Y0 is not None) else None
    _paste(P_cut, fg4_P, A, P_tm.ma, s, 0, all_, Wo)

    diag: Dict[str, Any] = {
        "soft_share": use_soft_share,
        "opt5_rim_limits": use_opt5,
        "outline_pull": use_pull,
        "outline_smoothing": use_smooth,
        "ablate_no_fullsize_cut": bool(ablate_no_fullsize_cut),
    }

    # 2b. Option 6f motion-break fold collision resolver (strictly 0.0 ULP when off or undecided/non-colliding!)
    fold_undecided_order4: Optional[torch.Tensor] = None
    if bool(switches.get("opt6f_fold_rule", False)):
        from stations.opt6b_hook import run_station6_fold

        O, C, fr, idx, pasted_fg4, fold_undecided_order4, fold_stats = run_station6_fold(
            A,
            B,
            s,
            P_cut,
            Q_cut,
            fg4_P,
            fg4_Q,
            P_tm,
            Q_tm,
            bg_out,
            O,
            C,
            fr,
            idx,
            pasted_fg4,
            things_out,
            switches,
            grid,
        )
        diag["opt6_fold_stats"] = fold_stats

    # 3. Respect Station 2 opt4_unsure_no_vote unconfirmed marking / separate opt4_hold
    opt4_unconf_mask4: Optional[torch.Tensor] = None
    if motion_in.opt4_active:
        import ext_modules

        opt4_mod = ext_modules.load_opt4(H, W, device)

        class _P4Proxy:
            def __init__(self, c_s: FrameCutState, tm: Any, fg4_m: torch.Tensor):
                self.P = c_s.owner_map
                self.fg4 = fg4_m
                self.ma = tm.ma
                self.mb = tm.mb
                self.unconfirmed_fg = tm.unconfirmed_mask

        o4_info: Dict[str, Any] = {}
        o4_opts: Dict[str, Any] = {
            "opt4": 1,
            "opt4_scale": motion_in.opt4_scale,
            "opt4_hold": int(motion_in.opt4_hold),
        }
        if motion_in.opt4_hold:
            o4_opts["_bg"] = (bg_out.O_bg, bg_out.C_bg, bg_out.fb, bg_out.ib)
        O, C, fr, idx = opt4_mod.apply_opt4_draw(
            A,
            B,
            s,
            _P4Proxy(P_cut, P_tm, fg4_P),
            _P4Proxy(Q_cut, Q_tm, fg4_Q),
            O,
            C,
            fr,
            idx,
            o4_opts,
            o4_info,
            lambda m_v, t_v: ops.back(m_v, t_v, grid),
            ops.rd4,
            ops.u2,
        )
        diag["opt4_stats"] = o4_info.get("opt4_stats", {})
        opt4_unconf_mask4 = o4_info.get("mark_opt4")

    # 4. Respect Station 3 opt3_water_alone mask (binary switch to base F or film hold — zero blending)
    water_replaced4: Optional[torch.Tensor] = None
    water_unsure4: Optional[torch.Tensor] = None
    if things_out.water_mask_half is not None and bool(things_out.water_mask_half.any()):
        use_F_half = things_out.water_mask_half.to(device).bool()
        use_F_4k = ops.u2(use_F_half)
        water_replaced4 = use_F_4k
        if things_out.water_mode == "hold_film":
            id_hold = torch.arange(2 * H * 2 * W, dtype=idx.dtype, device=device).reshape(2 * H, 2 * W)
            O = torch.where(use_F_4k, A[0], O)
            C = torch.where(use_F_half[None], A[1], C)
            fr = torch.where(use_F_4k, torch.zeros_like(fr), fr)
            idx = torch.where(use_F_4k, id_hold, idx)
            pasted_fg4 = pasted_fg4 & (~use_F_4k)
            water_unsure4 = torch.zeros_like(use_F_4k)
        else:
            import ext_modules

            # 4 GB VRAM discipline: offload non-needed 4K CUDA buffers before running frozen_plain
            offloaded = device.type == "cuda" and torch.cuda.is_available()
            if offloaded:
                O_sv, C_sv, fr_sv, idx_sv = O.cpu(), C.cpu(), fr.cpu(), idx.cpu()
                pf_sv, fgP_sv, fgQ_sv = pasted_fg4.cpu(), fg4_P.cpu(), fg4_Q.cpu()
                uFh_sv, uF4_sv = use_F_half.cpu(), use_F_4k.cpu()
                del O, C, fr, idx, pasted_fg4, fg4_P, fg4_Q, use_F_half, use_F_4k, Wo, all_, xo, yo, v_q, xa, ya, out_q, hid_q
                torch.cuda.empty_cache()

            # Call authentic frozen_plain on base source for exact F pixels on water mask
            O_F, C_F, info_F = ext_modules.run_frozen_plain(
                eff_source.base, time_out.pair_k, time_out.s_requested, device
            )
            if offloaded:
                O, C, fr, idx = O_sv.to(device), C_sv.to(device), fr_sv.to(device), idx_sv.to(device)
                pasted_fg4, fg4_P, fg4_Q = pf_sv.to(device), fgP_sv.to(device), fgQ_sv.to(device)
                use_F_half, use_F_4k = uFh_sv.to(device), uF4_sv.to(device)
                water_replaced4 = use_F_4k

            fr_F_raw = info_F.get("fr")
            if torch.is_tensor(fr_F_raw):
                fr_F = fr_F_raw.to(device=device, dtype=fr.dtype)
            else:
                src_h = info_F.get("src", torch.zeros((H, W), dtype=torch.bool, device=device)).to(device).bool()
                fr_F = ops.u2(src_h.long()).to(dtype=fr.dtype)
            idx_F_raw = info_F.get("idx")
            if torch.is_tensor(idx_F_raw):
                idx_F = idx_F_raw.to(device=device, dtype=idx.dtype)
            elif bool(info_F.get("passthrough", False)):
                idx_F = torch.arange(2 * H * 2 * W, dtype=idx.dtype, device=device).reshape(2 * H, 2 * W)
            else:
                idx_F = torch.full_like(idx, -1)

            f_unsure_h = torch.zeros((H, W), dtype=torch.bool, device=device)
            kind_F = info_F.get("kind")
            if torch.is_tensor(kind_F) and not bool(info_F.get("passthrough", False)):
                u_k = kind_F.to(device) == 2
                if torch.is_tensor(info_F.get("plate")):
                    u_k = u_k & (info_F["plate"].to(device) < 0.5)
                f_unsure_h |= u_k
            beside_F = info_F.get("beside_unseen")
            if torch.is_tensor(beside_F) and not bool(info_F.get("passthrough", False)):
                f_unsure_h |= beside_F.to(device).bool()
            water_unsure4 = ops.u2(f_unsure_h) & use_F_4k

            O = torch.where(use_F_4k, O_F, O)
            C = torch.where(use_F_half[None], C_F, C)
            fr = torch.where(use_F_4k, fr_F.to(fr.dtype), fr)
            idx = torch.where(use_F_4k, idx_F, idx)
            pasted_fg4 = pasted_fg4 & (~use_F_4k)
        diag["opt3_stats"] = dict(things_out.water_stats)

    return DrawingOutput(
        O=O,
        C=C,
        fr=fr,
        idx=idx,
        fg4_P=fg4_P,
        fg4_Q=fg4_Q,
        pasted_fg4=pasted_fg4,
        opt4_unconf_mask4=opt4_unconf_mask4,
        water_replaced4=water_replaced4,
        water_unsure4=water_unsure4,
        fold_undecided_order4=fold_undecided_order4,
        diagnostics=diag,
    )
