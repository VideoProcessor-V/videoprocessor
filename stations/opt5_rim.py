r"""stations/opt5_rim.py: Option 5 — Rim soft-share and decontaminated-colour range bounds (Entry #41 hardened).

Physical contract:
  At every foreground rim pixel pasted over the drawn background `(O, C)`:
  1. Soft share (`aa` at 4K, `al2` at 4:2:0 half-res) stays strictly inside `[0, 1]` and
     within `[G_eff - delta_a, G_eff + delta_a]` around the smooth optical + shutter blur
     ramp `G_eff`. Where foreground-vs-background contrast is low relative to noise scale
     `cut_.sc` (e.g. smooth low-contrast surfaces), the share smoothly relaxes back to `G_eff`
     rather than snapping to a hard binary mask `g4` or amplifying noisy linear unmixing.
     Thin elongated structures (width < 5 half-px, where a 5x5 erosion has zero interior)
     retain their own foreground pixels in `Tc`, `fg_ref`, and `G_eff` ONLY where they are
     photometrically distinct from the known old background `W` (`|P - W|_WT > thr_lo = (3/scale)*sc`,
     derived directly from `P - W = alpha*(F - W)` and the existing noise contract `sc`).
     Mis-cut rim slivers sitting on the known old background (`P ≈ W`) therefore NEVER self-poison
     `Tc`, `[lw_T4, hi_T4]`, or `G_eff` (eliminating bright-rail rim slivers while
     preserving genuine high-contrast thin strands such as whips/reins!).
  2. Decontaminated foreground colour (`F_dec_Y` in 4K Luma, `F_dec_C` in 4:2:0 Chroma) is clamped
     strictly to the local FOREGROUND envelope `[lw_T4, hi_T4]` / `[lw_Tc, hi_Tc]` whenever valid
     (falling back to `[Lo, Hi]` only when no local foreground reference exists), so background
     brightness/colour can NEVER leak into `F_dec` before compositing with the new background `(O, C)`.
     The final composited rim pixel therefore stays strictly inside the convex local envelope
     `[min(thing_beside, bg_beside), max(thing_beside, bg_beside)]` in BOTH Luma and Chroma.

Sensitivity sweep (`opt5_scale` in `{0.7, 1.0, 1.3}`):
  - `delta_a = min(0.35 * scale, 0.5)`: subpixel / boundary-snap excursion around `G_eff`
    (derived from 1.75 4K-px boundary tolerance over the minimum 5-px 4K optical PSF kernel).
  - `thr_lo = (3.0 / scale) * sc`, `thr_hi = (5.0 / scale) * sc`: 3-sigma to 5-sigma contrast
    confidence ramp (centered on the 4-sigma baseline floor `4 * cut_.sc`).
  - `r_margin`: local foreground neighborhood margin scaled by `scale`, while keeping 0.0
    overshoot outside local `[min(thing_beside, bg_beside), max(thing_beside, bg_beside)]`
    across all scales.
"""
from __future__ import annotations

import cv2
import numpy as np
import torch
import torch.nn.functional as Fn


_NEG_INF = -1e5
_VALID_THR = -5e4


def _rd4_safe(M, x, y):
    h4, w4 = M.shape[-2:]
    return M[..., y.clamp(0, h4 - 1), x.clamp(0, w4 - 1)]


def _cub_safe(M, ix, iy, X4, Y4, cub_fn):
    h_h, w_h = M.shape[-2:]
    g_x = getattr(cub_fn, "__globals__", {}).get("X", None) if cub_fn is not None else None
    if cub_fn is not None and (g_x is None or tuple(g_x.shape) == (h_h, w_h)):
        return cub_fn(M, ix[..., ::2, ::2] - X4[..., ::2, ::2], iy[..., ::2, ::2] - Y4[..., ::2, ::2])
    ix0, iy0 = ix[..., ::2, ::2], iy[..., ::2, ::2]
    xi = torch.div(ix0, 2, rounding_mode="floor").long()
    yi = torch.div(iy0, 2, rounding_mode="floor").long()
    fx, fy = (ix0 % 2) > 0, (iy0 % 2) > 0
    k = (-1.0 / 16.0, 9.0 / 16.0, 9.0 / 16.0, -1.0 / 16.0)
    out = 0.0
    for a_ in range(4):
        wy = torch.where(fy, k[a_], 1.0 if a_ == 1 else 0.0)
        row = 0.0
        yc = (yi + a_ - 1).clamp(0, h_h - 1)
        for b_ in range(4):
            wx = torch.where(fx, k[b_], 1.0 if b_ == 1 else 0.0)
            xc = (xi + b_ - 1).clamp(0, w_h - 1)
            row = row + M[:, yc, xc] * wx
        out = out + row * wy
    return out


def _pool_minmax_const(hi_t, neg_lo_t, r):
    if r <= 0:
        return hi_t, neg_lo_t
    k = 2 * r + 1
    hi_p = Fn.max_pool2d(Fn.pad(hi_t[None], (r, r, r, r), mode="constant", value=_NEG_INF), k, 1)[0]
    nlo_p = Fn.max_pool2d(Fn.pad(neg_lo_t[None], (r, r, r, r), mode="constant", value=_NEG_INF), k, 1)[0]
    return hi_p, nlo_p


def _cascaded_fg_bounds(vals, mask, h_map, r0, step_deltas):
    """Band-matched foreground `[lo, hi]` envelope in source frame coordinates."""
    hi_cur = torch.where(mask[None], vals, torch.full_like(vals, _NEG_INF))
    nlo_cur = torch.where(mask[None], -vals, torch.full_like(vals, _NEG_INF))

    hi_cur, nlo_cur = _pool_minmax_const(hi_cur, nlo_cur, r0)
    hi_sel, nlo_sel = hi_cur, nlo_cur

    for thr_h, d_r in zip((3.0, 6.0, 12.0), step_deltas):
        hi_cur, nlo_cur = _pool_minmax_const(hi_cur, nlo_cur, d_r)
        use_wider = (h_map >= thr_h)[None] | (hi_sel < _VALID_THR)
        hi_sel = torch.where(use_wider, hi_cur, hi_sel)
        nlo_sel = torch.where(use_wider, nlo_cur, nlo_sel)

    return -nlo_sel, hi_sel


def apply_opt5_rim(
    cut_, F, m, ix, iy, q, ins, only, al, a, y_, c_, O, C, Wo,
    o_base, opts, fill, along, cub, rd4, u2, WT, X4, Y4
):
    H4, W4 = O.shape
    H_h, W_h = C.shape[-2:]
    scale = max(float(opts.get("opt5_scale", 1.0)), 1e-3)
    wo, wc, kn = Wo
    lo = lambda z: z[..., ::2, ::2]

    do_opt2 = bool(opts.get("opt2", 0))
    fg_h = cut_.fg
    fg4 = cut_.fg4
    if do_opt2 and hasattr(cut_, "bar"):
        fg_h = fg_h & (~cut_.bar)
    if do_opt2 and hasattr(cut_, "bar4"):
        fg4 = fg4 & (~cut_.bar4)

    fg_hf = fg_h.float()
    g4 = fg4.float()

    h = u2(1.5 + m.norm(dim=0) * o_base["shut"]).clamp(max=16.0)

    # Derived noise-scale contrast thresholds (3-sigma .. 5-sigma around baseline 4 * sc)
    sc_val = float(cut_.sc) if not torch.is_tensor(cut_.sc) else cut_.sc
    thr_lo = (3.0 / scale) * sc_val
    thr_hi = (5.0 / scale) * sc_val

    # Source vs known old background colour evidence (P - W = alpha * (F - W)):
    # A thin-strand pixel where old background W is known can ONLY be treated as a real thin
    # foreground strand when |P - W|_WT > thr_lo. Mis-cut rim slivers sitting on known old
    # background (|P - W|_WT <= thr_lo) must NEVER self-poison Tc, fg_ref, or G_eff!
    wt = WT.to(device=O.device, dtype=O.dtype)
    I3 = torch.cat([Fn.avg_pool2d(F[0][None, None], 2)[0], F[1]], dim=0)
    Wh = torch.cat([Fn.avg_pool2d(wo[None, None], 2)[0], wc], dim=0)
    P3 = torch.stack([F[0], u2(F[1][0]), u2(F[1][1])], dim=0)
    W3 = torch.stack([wo, u2(wc[0]), u2(wc[1])], dim=0)
    kn_h_src = (-Fn.max_pool2d(-kn.float()[None, None], 2)[0, 0]) > 0

    bg_diff_h = ((I3 - Wh) * (I3 - Wh) * wt).sum(0).clamp(min=0.0).sqrt()
    not_old_bg_h = (~kn_h_src) | (bg_diff_h > thr_lo)
    bg_diff_4 = ((P3 - W3) * (P3 - W3) * wt).sum(0).clamp(min=0.0).sqrt()
    not_old_bg_4 = (~kn) | (bg_diff_4 > thr_lo)

    ins2_h = -Fn.max_pool2d(-fg_hf[None, None], 5, 1, 2)[0, 0]
    ins1_h = -Fn.max_pool2d(-fg_hf[None, None], 3, 1, 1)[0, 0]
    cov1_h = Fn.max_pool2d(ins1_h[None, None], 5, 1, 2)[0, 0] > 0
    # Connected-component + shutter-reach invariant (zero magic constants):
    # Any foreground pixel belonging to a connected component that has a real 5x5 deep interior
    # (`ins2_h > 0`), or lying within max shutter-blur reach (`r_reach_h = h_max // 2 = 8` half-px)
    # of `ins2_h > 0`, is part of a body's rim skirt — NEVER a standalone thin strand.
    # Its `Tc` MUST come strictly from `ins2_h` and its blur ramp MUST stay `G`, eliminating
    # circular self-bootstrap (`Tc = P => est == 1.0`) and `G_thin = 1.0` bright rim slivers!
    near_body_h = Fn.max_pool2d(ins2_h[None, None], 17, 1, 8)[0, 0] > 0
    if bool((ins2_h > 0).any()) and bool(fg_h.any()):
        fg_np = fg_h.detach().cpu().numpy().astype(np.uint8)
        n_cc, cc_lbl = cv2.connectedComponents(fg_np, connectivity=8)
        ins2_np = (ins2_h > 0).detach().cpu().numpy()
        has_int = np.zeros(n_cc, dtype=bool)
        has_int[cc_lbl[ins2_np]] = True
        has_int[0] = False
        body_comp_h = torch.from_numpy(has_int[cc_lbl]).to(device=O.device, dtype=torch.bool)
    else:
        body_comp_h = torch.zeros_like(fg_h)
    is_body_h = body_comp_h | near_body_h
    thin_h = fg_h & (~is_body_h)
    thin_real_h = thin_h & not_old_bg_h

    w_tc = torch.where(is_body_h, ins2_h, (fg_h & not_old_bg_h).float())
    if not bool((w_tc > 0).any()):
        w_tc = torch.where(cov1_h, ins1_h * not_old_bg_h.float(), (fg_h & not_old_bg_h).float())
    if not bool((w_tc > 0).any()):
        w_tc = fg_hf
    fg_ref_h = torch.where(cov1_h, ins1_h > 0, fg_h & not_old_bg_h)

    ins1_4 = -Fn.max_pool2d(-g4[None, None], 3, 1, 1)[0, 0]
    cov1_4 = Fn.max_pool2d(ins1_4[None, None], 5, 1, 2)[0, 0] > 0
    fg_ref_4 = torch.where(cov1_4, ins1_4 > 0, fg4 & not_old_bg_4)

    G = torch.zeros_like(g4)
    for r, lo_, hi_ in ((2, 0.0, 3.0), (4, 3.0, 6.0), (8, 6.0, 12.0), (16, 12.0, 99.0)):
        G = torch.where(
            (h >= lo_) & (h < hi_),
            Fn.avg_pool2d(Fn.pad(g4[None, None], (r,) * 4, mode="replicate"), 2 * r + 1, 1)[0, 0],
            G,
        )
    thin_zone4 = u2(Fn.max_pool2d(thin_real_h.float()[None, None], 3, 1, 1)[0, 0] > 0) & not_old_bg_4
    G_thin = Fn.avg_pool2d(Fn.pad(g4[None, None], (1,) * 4, mode="replicate"), 3, 1)[0, 0]
    G_eff = torch.where(thin_zone4, torch.maximum(G, G_thin), G)
    if do_opt2 and hasattr(cut_, "bar4"):
        G_eff = G_eff * (~cut_.bar4).float()

    # Bound 1: Soft share within [0, 1] and [G_eff - delta_a, G_eff + delta_a]
    if o_base.get("share", 1):
        Tc = fill(I3, w_tc, 1e-3)
        dd = Tc - Wh
        n2 = (dd * dd * wt).sum(0)
        est = ((P3 - W3) * u2(dd) * wt).sum(0) / u2(n2).clamp(min=1.0)
        est = along(est.clamp(0.0, 1.0), G_eff, (1, 2, 4) if o_base.get("smooth", 1) else ())

        delta_a = min(0.35 * scale, 0.5)
        denom_snr = (thr_hi - thr_lo)
        if torch.is_tensor(denom_snr):
            denom_snr = denom_snr.clamp(min=1e-6)
        else:
            denom_snr = max(float(denom_snr), 1e-6)

        sqrt_n2 = u2(n2).clamp(min=0.0).sqrt()
        w_est = kn.float() * ((sqrt_n2 - thr_lo) / denom_snr).clamp(0.0, 1.0)
        est_b = torch.minimum(torch.maximum(est, G_eff - delta_a), G_eff + delta_a).clamp(0.0, 1.0)
        a_src = (G_eff + w_est * (est_b - G_eff)).clamp(0.0, 1.0)
        a_src = torch.where(G_eff >= 0.999, 1.0, torch.where(G_eff <= 0.001, 0.0, a_src))
        a_src = torch.where(a_src < 0.03, 0.0, torch.where(a_src > 0.97, 1.0, a_src))
        a_src = torch.where(kn, a_src, g4)
        if do_opt2 and hasattr(cut_, "bar4"):
            a_src = a_src * (~cut_.bar4).float()

        a_q = _rd4_safe(a_src, ix, iy)
        on = ins & (a_q > 0.0) & only
        aa = torch.where(on, a_q, 0.0)
    else:
        a_src = a.clamp(0.0, 1.0)
        if do_opt2 and hasattr(cut_, "bar4"):
            a_src = a_src * (~cut_.bar4).float()
        on = ins & (_rd4_safe(al, ix, iy) > 0.0) & only
        aa = torch.where(on, _rd4_safe(a_src, ix, iy), 0.0)
        aa = torch.where(aa > 0.999, 1.0, aa)

    on_c = lo(on)
    al2 = torch.where(on_c, Fn.avg_pool2d(aa[None, None], 2)[0, 0], 0.0).clamp(0.0, 1.0)

    # Bound 2: Decontaminated foreground colour stays strictly inside local FOREGROUND envelope
    # `[lw_T4, hi_T4]` / `[lw_Tc, hi_Tc]` when valid, and final composited rim pixel stays inside
    # local `[min(thing_beside, bg_beside), max(thing_beside, bg_beside)]` in Luma AND Chroma.
    r0_4 = 3 + max(1, int(round(2.0 * scale)))
    lw_T4_src, hi_T4_src = _cascaded_fg_bounds(F[0][None], fg_ref_4, h, r0_4, (2, 4, 8))
    lw_T4 = _rd4_safe(lw_T4_src[0], ix, iy)
    hi_T4 = _rd4_safe(hi_T4_src[0], ix, iy)
    valid_T4 = hi_T4 > _VALID_THR

    B_Y_hi = Fn.max_pool2d(Fn.pad(O[None, None], (1, 1, 1, 1), mode="replicate"), 3, 1)[0, 0]
    B_Y_lo = -Fn.max_pool2d(-Fn.pad(O[None, None], (1, 1, 1, 1), mode="replicate"), 3, 1)[0, 0]
    Lo_Y = torch.where(valid_T4, torch.minimum(lw_T4, B_Y_lo), B_Y_lo)
    Hi_Y = torch.where(valid_T4, torch.maximum(hi_T4, B_Y_hi), B_Y_hi)
    F_lo_Y = torch.where(valid_T4, lw_T4, Lo_Y)
    F_hi_Y = torch.where(valid_T4, hi_T4, Hi_Y)

    q_flat = q.reshape(-1)
    wo_q = wo.reshape(-1)[q_flat].reshape(H4, W4)
    kn_q = kn.reshape(-1)[q_flat].reshape(H4, W4)
    G_q = _rd4_safe(G_eff, ix, iy)

    # Gate foreground decontamination & remix strictly on known background (`kn_q`);
    # clamp `F_dec_Y` strictly to `[F_lo_Y, F_hi_Y]` so new-background brightness never leaks into FG!
    rim_y = on & kn_q & (aa < 1.0)
    aa_safe = aa.clamp(min=0.03)
    F_dec_Y = torch.where(kn_q, (y_ - (1.0 - aa) * wo_q) / aa_safe, y_)
    F_dec_Y = torch.minimum(torch.maximum(F_dec_Y, F_lo_Y), F_hi_Y)
    y_mix = aa * F_dec_Y + (1.0 - aa) * O
    y_mix = torch.minimum(torch.maximum(y_mix, Lo_Y), Hi_Y)

    y_bnd = torch.minimum(torch.maximum(y_, Lo_Y), Hi_Y)
    y_out = torch.where(rim_y, y_mix, torch.where(on & ((G_q < 0.999) | (aa < 1.0)), y_bnd, y_))
    y_out = torch.where(on, y_out, O)

    # Chroma (2, H_h, W_h): exact 4:2:0 subpixel-aligned decontamination and foreground-envelope bound
    h_h = Fn.avg_pool2d(h[None, None], 2)[0, 0]
    r0_2 = max(2, int(round(3.0 * scale)))
    lw_Tc_src, hi_Tc_src = _cascaded_fg_bounds(F[1], fg_ref_h, h_h, r0_2, (1, 2, 4))

    ix0, iy0 = lo(ix), lo(iy)
    xi0 = torch.div(ix0, 2, rounding_mode="floor").long()
    yi0 = torch.div(iy0, 2, rounding_mode="floor").long()
    fx_c = (ix0 % 2) > 0
    fy_c = (iy0 % 2) > 0

    x_c0 = xi0.clamp(0, W_h - 1)
    x_c1 = (xi0 + 1).clamp(0, W_h - 1)
    y_c0 = yi0.clamp(0, H_h - 1)
    y_c1 = (yi0 + 1).clamp(0, H_h - 1)

    lw_Tc = lw_Tc_src[:, y_c0, x_c0]
    hi_Tc = hi_Tc_src[:, y_c0, x_c0]
    lw_Tc = torch.where(fx_c[None], torch.minimum(lw_Tc, lw_Tc_src[:, y_c0, x_c1]), lw_Tc)
    hi_Tc = torch.where(fx_c[None], torch.maximum(hi_Tc, hi_Tc_src[:, y_c0, x_c1]), hi_Tc)
    lw_Tc = torch.where(fy_c[None], torch.minimum(lw_Tc, lw_Tc_src[:, y_c1, x_c0]), lw_Tc)
    hi_Tc = torch.where(fy_c[None], torch.maximum(hi_Tc, hi_Tc_src[:, y_c1, x_c0]), hi_Tc)
    lw_Tc = torch.where((fx_c & fy_c)[None], torch.minimum(lw_Tc, lw_Tc_src[:, y_c1, x_c1]), lw_Tc)
    hi_Tc = torch.where((fx_c & fy_c)[None], torch.maximum(hi_Tc, hi_Tc_src[:, y_c1, x_c1]), hi_Tc)
    valid_Tc = hi_Tc > _VALID_THR

    B_C_hi = Fn.max_pool2d(Fn.pad(C[None], (1, 1, 1, 1), mode="replicate"), 3, 1)[0]
    B_C_lo = -Fn.max_pool2d(-Fn.pad(C[None], (1, 1, 1, 1), mode="replicate"), 3, 1)[0]
    Lo_C = torch.where(valid_Tc, torch.minimum(lw_Tc, B_C_lo), B_C_lo)
    Hi_C = torch.where(valid_Tc, torch.maximum(hi_Tc, B_C_hi), B_C_hi)
    F_lo_C = torch.where(valid_Tc, lw_Tc, Lo_C)
    F_hi_C = torch.where(valid_Tc, hi_Tc, Hi_C)

    if do_opt2 and hasattr(cut_, "bar_box4"):
        import ext_modules
        OPT2 = ext_modules.load_opt2()
        Xh_grid = torch.div(X4[0::2, 0::2], 2, rounding_mode="floor").to(wc.dtype) + 0.5
        Yh_grid = torch.div(Y4[0::2, 0::2], 2, rounding_mode="floor").to(wc.dtype) + 0.5
        wc_q = OPT2.cub_clamped(wc, ix0 - X4[0::2, 0::2], iy0 - Y4[0::2, 0::2], cut_.bar_box4, Xh_grid, Yh_grid)
    else:
        wc_q = _cub_safe(wc, ix, iy, X4, Y4, cub)

    # Bilinearly sample `a_src_2x2` at the EXACT same subpixel coordinate `(xi0 + 0.5*fx_c, yi0 + 0.5*fy_c)`
    # as `c_` and `wc_q` (eliminating up to 2-4K-px nearest-floor misalignment under odd subpixel shifts).
    wx1 = torch.where(fx_c, 0.5, 0.0)
    wy1 = torch.where(fy_c, 0.5, 0.0)
    wx0 = 1.0 - wx1
    wy0 = 1.0 - wy1

    a_src_2x2 = Fn.avg_pool2d(a_src[None, None], 2)[0, 0]
    al_src = (
        wy0 * (wx0 * a_src_2x2[y_c0, x_c0] + wx1 * a_src_2x2[y_c0, x_c1])
        + wy1 * (wx0 * a_src_2x2[y_c1, x_c0] + wx1 * a_src_2x2[y_c1, x_c1])
    ).clamp(0.0, 1.0)

    kn_c = kn_h_src[y_c0, x_c0]
    kn_c = torch.where(fx_c, kn_c & kn_h_src[y_c0, x_c1], kn_c)
    kn_c = torch.where(fy_c, kn_c & kn_h_src[y_c1, x_c0], kn_c)
    kn_c = torch.where(fx_c & fy_c, kn_c & kn_h_src[y_c1, x_c1], kn_c)

    F_dec_C = torch.where(
        (kn_c & (al_src >= 0.03))[None],
        (c_ - (1.0 - al_src)[None] * wc_q) / al_src.clamp(min=0.03)[None],
        c_,
    )
    F_dec_C = torch.minimum(torch.maximum(F_dec_C, F_lo_C), F_hi_C)
    c_mix = al2[None] * F_dec_C + (1.0 - al2)[None] * C
    c_mix = torch.minimum(torch.maximum(c_mix, Lo_C), Hi_C)

    deep_h_src = ins2_h > 0
    deep_c = deep_h_src[y_c0, x_c0]
    deep_c = torch.where(fx_c, deep_c & deep_h_src[y_c0, x_c1], deep_c)
    deep_c = torch.where(fy_c, deep_c & deep_h_src[y_c1, x_c0], deep_c)
    deep_c = torch.where(fx_c & fy_c, deep_c & deep_h_src[y_c1, x_c1], deep_c)

    c_bnd = torch.minimum(torch.maximum(c_, Lo_C), Hi_C)
    rim_c = on_c & kn_c & (al_src >= 0.03) & (al2 < 1.0)
    near_rim_c = on_c & ((~deep_c) | (al2 < 1.0))
    c_out = torch.where(rim_c[None], c_mix, torch.where(near_rim_c[None], c_bnd, c_))
    c_out = torch.where(on_c[None], c_out, C)

    return y_out, c_out, on, aa, al2
