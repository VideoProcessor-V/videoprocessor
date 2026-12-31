"""metrics.py: Unified scoring (luma + COLOUR), area better/worse, shown-order flicker, worst-place crop, & <=1800 px sheets.

All luma numbers follow exact upstream definitions from frozen_L12 data.py, chk.py, figs.py, and flicker.py.
Colour (chroma U, V) metrics apply the exact matching 10-bit Euclidean chroma error scale & half-res tile sizes
so wrong colour is never invisible.
Real in-between pictures are read strictly here for judging — NEVER by any station module.
"""
from __future__ import annotations

import csv
import json
import os
from typing import Any, Dict, List, Optional, Sequence, Tuple, Union
import cv2
import numpy as np
import torch
import torch.nn.functional as Fn

import ops

SHEET_MAX_W = 1800
PANEL_W = 436
GAP = 8
SHEET_W = 4 * PANEL_W + 5 * GAP  # 1784 px <= 1800 px

# Derived upstream contract constants (Rule 1 — zero invented magic numbers):
# - Upstream clearly-wrong threshold is 40 codes in 10-bit (data.py / figs.py) = 10.0 levels in 8-bit BGR.
CLEARLY_WRONG_8BIT: float = 40.0 / 4.0
# - Elementary 1/2 ratio weighting F-difference alongside A/B motion disagreement when both are present.
F_DIFF_WEIGHT_WITH_AB: float = 0.5
# - Explicit judder-baseline reference modes for s in (0, 1):
#   * "hold_k"  : OLD 24p sample-and-hold reference = frame(k) for ALL s in (0, 1) (exact table_L12.txt / lay.py).
#   * "nearest" : NEW closest-film-frame reference = frame(k) if s <= 0.5 else frame(k + 1).
JUDDER_REF_MODES: Tuple[str, str] = ("hold_k", "nearest")


def select_judder_reference_idx(pair_k: int, s: float, ref_mode: str = "hold_k") -> int:
    """Return the source film frame index used as no-motion judder reference `a` for `(pair_k, s)`.

    - `ref_mode="hold_k"` (OLD / `table_L12.txt` / 24p sample-and-hold): always `pair_k` across `[k, k+1)`.
      Models a non-dejuddered 24p display holding frame `k` until frame `k+1` arrives at `s = 1`.
    - `ref_mode="nearest"` (NEW / closest-film-frame hold): `pair_k` for `s <= 0.5`, `pair_k + 1` for `s > 0.5`.
    """
    mode = str(ref_mode)
    if mode == "hold_k":
        return int(pair_k)
    if mode == "nearest":
        return int(pair_k) if float(s) <= 0.5 else int(pair_k + 1)
    raise ValueError(f"Unknown ref_mode {ref_mode!r}; expected one of {JUDDER_REF_MODES}")


def score_picture_dual_ref(
    o_y: torch.Tensor,
    frame_k_y: torch.Tensor,
    frame_k1_y: torch.Tensor,
    t_y: torch.Tensor,
    s: float,
    *,
    box: Optional[Tuple[int, int, int, int]] = None,
    margin: int = 96,
    o_uv: Optional[torch.Tensor] = None,
    frame_k_uv: Optional[torch.Tensor] = None,
    frame_k1_uv: Optional[torch.Tensor] = None,
    t_uv: Optional[torch.Tensor] = None,
) -> Dict[str, Any]:
    """Score `(o_y, o_uv)` under BOTH explicit judder references (`hold_k` and `nearest`) on the exact same crop/margin."""
    mirrored = bool(float(s) > 0.5)
    sc_hold_k = score_picture(
        o_y,
        frame_k_y,
        t_y,
        box=box,
        margin=margin,
        o_uv=o_uv,
        a_uv=frame_k_uv,
        t_uv=t_uv,
    )
    if mirrored:
        sc_nearest = score_picture(
            o_y,
            frame_k1_y,
            t_y,
            box=box,
            margin=margin,
            o_uv=o_uv,
            a_uv=frame_k1_uv,
            t_uv=t_uv,
        )
    else:
        sc_nearest = dict(sc_hold_k)
    return {
        "hold_k": sc_hold_k,
        "nearest": sc_nearest,
        "mirrored": mirrored,
        "hold_k_ref_offset": 0,
        "nearest_ref_offset": 1 if mirrored else 0,
    }


def yuv_to_bgr8(Y: torch.Tensor, UV: torch.Tensor, box: Optional[Tuple[int, int, int, int]] = None, hdr: bool = False) -> np.ndarray:
    """Convert 10-bit (Y, UV) to 8-bit BGR image (matching data.py:rgb and stock.py:see)."""
    U = Fn.interpolate(UV[None].float(), scale_factor=2, mode="bilinear", align_corners=False)[0]
    Yf = Y.float()
    if Yf.shape[-2:] != U.shape[-2:]:
        raise ValueError(
            f"yuv_to_bgr8 requires even Y dims matching 2x UV dims; got Y={tuple(Yf.shape[-2:])}, 2xUV={tuple(U.shape[-2:])}"
        )
    if box is not None:
        x, y, cw, ch = box
        Yf = Yf[y : y + ch, x : x + cw]
        U = U[:, y : y + ch, x : x + cw]
    yv, uv, vv = Yf / 4.0, U[0] / 4.0 - 128.0, U[1] / 4.0 - 128.0
    yv = 1.164 * (yv - 16.0)
    bgr = torch.stack([yv + 2.112 * uv, yv - 0.213 * uv - 0.533 * vv, yv + 1.793 * vv], -1).clamp(0, 255).byte().cpu().numpy()
    if hdr:
        p = bgr.astype(np.float32) / 255.0
        bgr = ((p ** 0.6) * 255.0).astype(np.uint8)
    return bgr


def warp_pair_bgr_for_worst_check(
    A_yu: Tuple[torch.Tensor, torch.Tensor],
    B_yu: Tuple[torch.Tensor, torch.Tensor],
    motion_a_half: Optional[torch.Tensor],
    motion_b_half: Optional[torch.Tensor],
    s_eff: float,
    *,
    box: Optional[Tuple[int, int, int, int]] = None,
    hdr: bool = False,
    direct_shown_flow: bool = False,
) -> Tuple[Optional[np.ndarray], Optional[np.ndarray], Optional[np.ndarray], Optional[np.ndarray]]:
    """Warp film pair `(A_eff, B_eff)` along available motion to the shown moment `s_eff` on CPU.

    Returns `(a_warped_bgr, a_valid_mask, b_warped_bgr, b_valid_mask)`.
    Out-of-bounds warped positions have `valid_mask=False` so outside-picture borders never count as evidence.
    """
    if motion_a_half is None and motion_b_half is None:
        return None, None, None, None

    cpu = torch.device("cpu")
    Ay, Au = A_yu[0].detach().cpu().float(), A_yu[1].detach().cpu().float()
    By, Bu = B_yu[0].detach().cpu().float(), B_yu[1].detach().cpu().float()
    H, W = Au.shape[-2:]
    grid = ops.get_grid(H, W, cpu)

    ma = motion_a_half.detach().cpu().float() if motion_a_half is not None else None
    mb = motion_b_half.detach().cpu().float() if motion_b_half is not None else None

    if direct_shown_flow and ma is not None:
        v4 = ops.u2(ma)
        xa = grid.Xh - float(s_eff) * v4[0]
        ya = grid.Yh - float(s_eff) * v4[1]
        xb = grid.Xh + float(1.0 - s_eff) * v4[0]
        yb = grid.Yh + float(1.0 - s_eff) * v4[1]
    else:
        if ma is not None:
            xa, ya = ops.back(ma, float(s_eff), grid)
        else:
            xa, ya = grid.Xh, grid.Yh
        if mb is not None:
            xb, yb = ops.back(mb, float(1.0 - s_eff), grid)
        elif ma is not None:
            vb = ops.bil(ma, xa, ya)
            xb, yb = xa + vb[0], ya + vb[1]
        else:
            xb, yb = grid.Xh, grid.Yh

    def _sample_frame(Y_f: torch.Tensor, U_f: torch.Tensor, px_h: torch.Tensor, py_h: torch.Tensor) -> Tuple[np.ndarray, np.ndarray]:
        valid = torch.isfinite(px_h) & torch.isfinite(py_h) & (px_h >= 0.0) & (px_h < float(W)) & (py_h >= 0.0) & (py_h < float(H))
        sx_h = torch.where(valid, px_h, torch.zeros_like(px_h))
        sy_h = torch.where(valid, py_h, torch.zeros_like(py_h))
        Yw = ops.bil(Y_f[None], 2.0 * sx_h, 2.0 * sy_h)[0]
        uv_x = (2.0 * sx_h[::2, ::2] - 0.5) * 0.5 + 0.5
        uv_y = (2.0 * sy_h[::2, ::2] - 0.5) * 0.5 + 0.5
        Uw = ops.bil(U_f, uv_x, uv_y)
        bgr = yuv_to_bgr8(Yw, Uw, box=box, hdr=hdr)
        v_np = valid.numpy()
        if box is not None:
            bx, by, bcw, bch = box
            v_np = v_np[by : by + bch, bx : bx + bcw]
        return bgr, v_np

    a_bgr, a_val = _sample_frame(Ay, Au, xa, ya)
    b_bgr, b_val = _sample_frame(By, Bu, xb, yb)
    return a_bgr, a_val, b_bgr, b_val


def soft_tiles_pct(o_y: torch.Tensor, t_y: torch.Tensor) -> float:
    """Exact frozen_L12 chk.py:soft_tiles — share (%) of busy 32 px tiles under 70% of real fine detail."""
    f = lambda z: (z - Fn.avg_pool2d(z[None, None], 3, 1, 1)[0, 0]) ** 2
    n = lambda q: (
        q[: q.shape[0] // 32 * 32, : q.shape[1] // 32 * 32]
        .reshape(q.shape[0] // 32, 32, q.shape[1] // 32, 32)
        .mean((1, 3))
        ** 0.5
    )
    a, b = n(f(o_y.float())), n(f(t_y.float()))
    busy = b > b.median()
    if not bool(busy.any()):
        return 0.0
    return 100.0 * float((a[busy] < 0.7 * b[busy]).float().mean())


def score_picture(
    o_y: torch.Tensor,
    a_y: torch.Tensor,
    t_y: torch.Tensor,
    box: Optional[Tuple[int, int, int, int]] = None,
    margin: int = 96,
    o_uv: Optional[torch.Tensor] = None,
    a_uv: Optional[torch.Tensor] = None,
    t_uv: Optional[torch.Tensor] = None,
) -> Dict[str, float]:
    """Exact frozen_L12 data.py:score + chk.py:soft_tiles + worst 1%/5% tiles for LUMA AND COLOUR (chroma U, V)."""
    o = o_y.float()
    a = a_y.float()
    t = t_y.float()
    if box is not None:
        x, y, cw, ch = box
        o = o[y : y + ch, x : x + cw]
        a = a[y : y + ch, x : x + cw]
        t = t[y : y + ch, x : x + cw]
    H, W = o.shape
    m = min(margin, H // 4, W // 4)
    e_fn = lambda z: (z - t).abs()[m : H - m, m : W - m]
    h_err, w_err = e_fn(a), e_fn(o)
    pool_b = lambda q, b: q[: q.shape[0] // b * b, : q.shape[1] // b * b].reshape(
        q.shape[0] // b, b, q.shape[1] // b, b
    ).mean((1, 3))

    h_sum = float(h_err.sum())
    removed = 100.0 * float(1.0 - float(w_err.sum()) / max(h_sum, 1e-6))
    eh, ew = int(w_err.shape[0]), int(w_err.shape[1])
    if eh > 0 and ew > 0:
        b_big = min(32, eh, ew)
        b_sm = min(8, eh, ew)
        damaged = 100.0 * float(((pool_b(w_err, b_big) - pool_b(h_err, b_big)) / 4.0 > 6.0).float().mean())
        small = 100.0 * float((pool_b(w_err, b_sm) - pool_b(h_err, b_sm) > 40.0).float().mean())
    else:
        damaged = 0.0
        small = 0.0
    mv = h_err > 40.0
    held = 100.0 * float((((o - a).abs()[m : H - m, m : W - m] < 4.0) & mv).sum() / mv.sum().clamp(min=1))

    soft = soft_tiles_pct(o, t)
    k_tile = min(32, H, W)
    if k_tile > 0:
        tile_e = Fn.avg_pool2d((o - t).abs()[None, None], k_tile)[0, 0].flatten() / 4.0
        top = tile_e.sort(descending=True).values
        w1 = float(top[: max(1, len(top) // 100)].mean())
        w5 = float(top[: max(1, len(top) // 20)].mean())
    else:
        w1 = 0.0
        w5 = 0.0

    res: Dict[str, float] = {
        "removed_pct": round(removed, 2),
        "damaged_pct": round(damaged, 3),
        "small_pct": round(small, 3),
        "held_pct": round(held, 2),
        "soft_tiles_pct": round(soft, 2),
        "worst_1pct": round(w1, 2),
        "worst_5pct": round(w5, 2),
    }

    if o_uv is not None and a_uv is not None and t_uv is not None:
        oc = o_uv.float()
        ac = a_uv.float()
        tc = t_uv.float()
        if box is not None:
            x, y, cw, ch = box
            if (x % 2) or (y % 2) or (cw % 2) or (ch % 2):
                raise ValueError(f"Chroma score_picture requires even box (x, y, w, h), got {box!r}")
            xh, yh, cwh, chh = x // 2, y // 2, cw // 2, ch // 2
            oc = oc[:, yh : yh + chh, xh : xh + cwh]
            ac = ac[:, yh : yh + chh, xh : xh + cwh]
            tc = tc[:, yh : yh + chh, xh : xh + cwh]
        Hh, Wh = oc.shape[-2:]
        mh = min(margin // 2, Hh // 4, Wh // 4)
        # Rotation-invariant Euclidean chroma distance sqrt(dU^2 + dV^2) in 10-bit codes (exact match to 10-bit |dY| scale)
        ec_fn = lambda z: (z - tc).norm(dim=0)[mh : Hh - mh, mh : Wh - mh]
        hc_err, wc_err = ec_fn(ac), ec_fn(oc)
        hc_sum = float(hc_err.sum())
        wc_sum = float(wc_err.sum())
        if hc_sum > 1e-6:
            c_removed = 100.0 * float(1.0 - wc_sum / hc_sum)
        else:
            c_removed = 0.0 if wc_sum <= 1e-6 else -100.0
        # 16x16 half-res tile == 32x32 4K tile; 4x4 half-res tile == 8x8 4K tile
        ceh, cew = int(wc_err.shape[0]), int(wc_err.shape[1])
        if ceh > 0 and cew > 0:
            tb_big = min(16, ceh, cew)
            tb_sm = min(4, ceh, cew)
            c_damaged = 100.0 * float(((pool_b(wc_err, tb_big) - pool_b(hc_err, tb_big)) / 4.0 > 6.0).float().mean())
            c_small = 100.0 * float((pool_b(wc_err, tb_sm) - pool_b(hc_err, tb_sm) > 40.0).float().mean())
        else:
            c_damaged = 0.0
            c_small = 0.0
        c_full_e = (oc - tc).norm(dim=0)
        tb_full = min(16, Hh, Wh)
        if tb_full > 0:
            c_tile_e = Fn.avg_pool2d(c_full_e[None, None], tb_full)[0, 0].flatten() / 4.0
            c_top = c_tile_e.sort(descending=True).values
            cw1 = float(c_top[: max(1, len(c_top) // 100)].mean())
            cw5 = float(c_top[: max(1, len(c_top) // 20)].mean())
        else:
            cw1 = 0.0
            cw5 = 0.0
        c_mae8 = float(wc_err.mean()) / 4.0 if ceh > 0 and cew > 0 else 0.0
        res.update(
            {
                "colour_removed_pct": round(c_removed, 2),
                "colour_damaged_pct": round(c_damaged, 3),
                "colour_small_pct": round(c_small, 3),
                "colour_worst_1pct": round(cw1, 2),
                "colour_worst_5pct": round(cw5, 2),
                "colour_mae_8bit": round(c_mae8, 3),
            }
        )

    return res


def score_made_figure(
    o_y: torch.Tensor,
    t_y: torch.Tensor,
    labels: torch.Tensor,
    margin: int = 96,
    o_uv: Optional[torch.Tensor] = None,
    t_uv: Optional[torch.Tensor] = None,
) -> Dict[str, Any]:
    """Exact soft\\owner\\figs.py pixel counts (>8 wrong, >40 clearly wrong, split by bg/body/extra) + COLOUR."""
    e = (o_y.float() - t_y.float()).abs()
    H4, W4 = e.shape
    m = min(margin, H4 // 4, W4 // 4)
    in_m = torch.zeros_like(e, dtype=torch.bool)
    in_m[m : H4 - m, m : W4 - m] = True
    w_px = (e > 8.0) & in_m
    big_px = (e > 40.0) & in_m
    res: Dict[str, Any] = {
        "wrong_px": int(w_px.sum()),
        "clearly_wrong_px": int(big_px.sum()),
        "clearly_bg_px": int((big_px & (labels == 0)).sum()),
        "clearly_body_px": int((big_px & (labels == 1)).sum()),
        "clearly_extra_px": int((big_px & (labels > 1)).sum()),
        "soft_tiles_pct": round(soft_tiles_pct(o_y, t_y), 2),
    }
    if o_uv is not None and t_uv is not None:
        ec = (o_uv.float() - t_uv.float()).norm(dim=0)
        Hh, Wh = ec.shape
        mh = min(margin // 2, Hh // 4, Wh // 4)
        in_mh = torch.zeros_like(ec, dtype=torch.bool)
        in_mh[mh : Hh - mh, mh : Wh - mh] = True
        tb_full = min(16, Hh, Wh)
        c_tile_e = Fn.avg_pool2d(ec[None, None], tb_full)[0, 0].flatten() / 4.0
        c_top = c_tile_e.sort(descending=True).values
        res.update(
            {
                "colour_wrong_px": int(((ec > 8.0) & in_mh).sum()) * 4,
                "colour_clearly_wrong_px": int(((ec > 40.0) & in_mh).sum()) * 4,
                "colour_worst_1pct": round(float(c_top[: max(1, len(c_top) // 100)].mean()), 2),
                "colour_mae_8bit": round(float(ec[in_mh].mean()) / 4.0, 3) if bool(in_mh.any()) else 0.0,
            }
        )
    return res


def compare_area_vs_reference(
    cand_y: torch.Tensor,
    ref_y: torch.Tensor,
    truth_y: torch.Tensor,
    box: Optional[Tuple[int, int, int, int]] = None,
    margin: int = 96,
    sig_delta_codes: float = 8.0,
    cand_uv: Optional[torch.Tensor] = None,
    ref_uv: Optional[torch.Tensor] = None,
    truth_uv: Optional[torch.Tensor] = None,
) -> Dict[str, float]:
    """Compute area (%) clearly better vs worse than a reference (BEST or F) against truth for LUMA and COLOUR."""
    c, r, t = cand_y.float(), ref_y.float(), truth_y.float()
    if box is not None:
        x, y, cw, ch = box
        c, r, t = c[y : y + ch, x : x + cw], r[y : y + ch, x : x + cw], t[y : y + ch, x : x + cw]
    H, W = c.shape
    m = min(margin, H // 4, W // 4)
    ec = (c - t).abs()[m : H - m, m : W - m]
    er = (r - t).abs()[m : H - m, m : W - m]
    better = (er - ec) > sig_delta_codes
    worse = (ec - er) > sig_delta_codes
    denom = float(max(1, ec.numel()))
    res: Dict[str, float] = {
        "area_better_pct": round(100.0 * float(better.sum()) / denom, 3),
        "area_worse_pct": round(100.0 * float(worse.sum()) / denom, 3),
        "area_better_px": int(better.sum()),
        "area_worse_px": int(worse.sum()),
    }
    if cand_uv is not None and ref_uv is not None and truth_uv is not None:
        cu, ru, tu = cand_uv.float(), ref_uv.float(), truth_uv.float()
        if box is not None:
            x, y, cw, ch = box
            if (x % 2) or (y % 2) or (cw % 2) or (ch % 2):
                raise ValueError(f"Chroma compare_area_vs_reference requires even box (x, y, w, h), got {box!r}")
            xh, yh, cwh, chh = x // 2, y // 2, cw // 2, ch // 2
            cu = cu[:, yh : yh + chh, xh : xh + cwh]
            ru = ru[:, yh : yh + chh, xh : xh + cwh]
            tu = tu[:, yh : yh + chh, xh : xh + cwh]
        Hh, Wh = cu.shape[-2:]
        mh = min(margin // 2, Hh // 4, Wh // 4)
        ecu = (cu - tu).norm(dim=0)[mh : Hh - mh, mh : Wh - mh]
        eru = (ru - tu).norm(dim=0)[mh : Hh - mh, mh : Wh - mh]
        c_better = (eru - ecu) > sig_delta_codes
        c_worse = (ecu - eru) > sig_delta_codes
        c_denom = float(max(1, ecu.numel()))
        res.update(
            {
                "colour_area_better_pct": round(100.0 * float(c_better.sum()) / c_denom, 3),
                "colour_area_worse_pct": round(100.0 * float(c_worse.sum()) / c_denom, 3),
                "colour_area_better_px": int(c_better.sum()),
                "colour_area_worse_px": int(c_worse.sum()),
            }
        )
    return res


def compute_shown_order_flicker(
    rendered_bgrs: Sequence[Optional[np.ndarray]],
    real_bgrs: Sequence[Optional[np.ndarray]],
    scene_offsets: Optional[Sequence[np.ndarray]] = None,
) -> Dict[str, Dict[str, float]]:
    """Compute exact soft\\owner\\flicker.py metrics across consecutive shown refreshes (film frames = 0 error)."""
    ref_shape = next((im.shape[:2] for im in rendered_bgrs if im is not None), None)
    if ref_shape is None:
        return {}
    H, W = ref_shape
    E = []
    for pic, real in zip(rendered_bgrs, real_bgrs):
        if pic is None or real is None:
            E.append(np.zeros((H, W), dtype=np.float32))
        else:
            E.append((pic.astype(np.float32) - real.astype(np.float32)).mean(axis=2))
    if scene_offsets is not None and len(scene_offsets) != len(E):
        raise ValueError(f"scene_offsets length {len(scene_offsets)} != sequence length {len(E)}")
    offs = scene_offsets if scene_offsets is not None else [np.zeros(2, dtype=np.float64) for _ in E]
    tw, th = max(1, W // 32), max(1, H // 32)
    out: Dict[str, Dict[str, float]] = {}
    for track in ("fixed", "scene"):
        T_list = []
        for e, off in zip(E, offs):
            e_t = e
            if track == "scene":
                e_t = cv2.warpAffine(
                    e,
                    np.float32([[1, 0, -off[0]], [0, 1, -off[1]]]),
                    (W, H),
                    borderValue=np.nan,
                )
            T_list.append(cv2.resize(e_t, (tw, th), interpolation=cv2.INTER_AREA))
        T = np.stack(T_list)
        J = np.abs(np.diff(T, axis=0))
        m = np.abs(T)
        ok = ~np.isnan(J)
        jj = np.sort(J[ok])[::-1] if ok.any() else np.array([0.0], dtype=np.float32)
        if len(T) >= 3:
            mid = slice(1, -1)
            nb = np.maximum(m[:-2], m[2:])
            big = m[mid]
            jn = np.maximum(J[:-1], J[1:])
            fl = (big > 10) & (nb < 4)
            ch = (big > 6) & (~fl) & (nb > 6) & (jn > 6)
            st = (big > 6) & (~fl) & (jn <= 6)
            denom = float(max(1, len(big)))
            c_fl, c_ch, c_st = float(fl.sum()) / denom, float(ch.sum()) / denom, float(st.sum()) / denom
        else:
            c_fl = c_ch = c_st = 0.0
        out[track] = {
            "worst_1pct_jump_255": round(float(jj[: max(1, len(jj) // 100)].mean()), 2),
            "comes_and_goes_tiles": round(c_fl, 2),
            "changes_tiles": round(c_ch, 2),
            "steady_tiles": round(c_st, 2),
        }
    return out


def compute_shown_order_flicker_notruth(
    shown_bgrs: Sequence[np.ndarray],
    scene_offsets: Optional[Sequence[np.ndarray]] = None,
) -> Dict[str, Dict[str, float]]:
    """Compute shown-order frame-to-frame 32px-tile temporal jump for multi-frame 24p sequences without truth.

    Measures consecutive brightness jump (2nd-order temporal spike |T[t] - 0.5*(T[t-1]+T[t+1])| and 1st-order
    worst-1% jump) along fixed and scene-tracked coordinates, including untouched film frames in shown order.
    """
    if len(shown_bgrs) < 2:
        return {}
    H, W = shown_bgrs[0].shape[:2]
    if scene_offsets is not None and len(scene_offsets) != len(shown_bgrs):
        raise ValueError(f"scene_offsets length {len(scene_offsets)} != sequence length {len(shown_bgrs)}")
    offs = scene_offsets if scene_offsets is not None else [np.zeros(2, dtype=np.float64) for _ in shown_bgrs]
    tw, th = max(1, W // 32), max(1, H // 32)
    imgs = [im.astype(np.float32).mean(axis=2) for im in shown_bgrs]
    out: Dict[str, Dict[str, float]] = {}
    for track in ("fixed", "scene"):
        T_list = []
        for im, off in zip(imgs, offs):
            im_t = im
            if track == "scene":
                im_t = cv2.warpAffine(
                    im,
                    np.float32([[1, 0, -off[0]], [0, 1, -off[1]]]),
                    (W, H),
                    borderValue=np.nan,
                )
            T_list.append(cv2.resize(im_t, (tw, th), interpolation=cv2.INTER_AREA))
        T = np.stack(T_list)
        J = np.abs(np.diff(T, axis=0))
        ok = ~np.isnan(J)
        jj = np.sort(J[ok])[::-1] if ok.any() else np.array([0.0], dtype=np.float32)
        if len(T) >= 3:
            # Temporal flicker spike: tile deviates from midpoint of its two temporal neighbours
            spike = np.abs(T[1:-1] - 0.5 * (T[:-2] + T[2:]))
            ok_s = ~np.isnan(spike)
            sp = np.sort(spike[ok_s])[::-1] if ok_s.any() else np.array([0.0], dtype=np.float32)
            worst_spike = float(sp[: max(1, len(sp) // 100)].mean())
            spike_tiles = float((spike[ok_s] > CLEARLY_WRONG_8BIT).sum()) / float(max(1, len(T) - 2))
        else:
            worst_spike = 0.0
            spike_tiles = 0.0
        out[track] = {
            "worst_1pct_jump_255": round(float(jj[: max(1, len(jj) // 100)].mean()), 2),
            "worst_1pct_spike_255": round(worst_spike, 2),
            "spike_tiles": round(spike_tiles, 2),
        }
    return out


def find_worst_crop(
    cand_bgr: np.ndarray,
    truth_bgr: Optional[np.ndarray],
    crop_w: int = 218,
    crop_h: int = 132,
    *,
    a_warped_bgr: Optional[np.ndarray] = None,
    b_warped_bgr: Optional[np.ndarray] = None,
    a_valid_mask: Optional[np.ndarray] = None,
    b_valid_mask: Optional[np.ndarray] = None,
    f_bgr: Optional[np.ndarray] = None,
    unsure_mask: Optional[np.ndarray] = None,
    active_mask: Optional[np.ndarray] = None,
    return_reason: bool = False,
) -> Union[Tuple[int, int], Tuple[int, int, str]]:
    """Locate the worst-error crop window AND report honestly how it was chosen.

    - With `truth_bgr`: largest smoothed RGB error vs true picture (`"worst: vs true"`).
    - Without `truth_bgr` (real 24p film places): combines
        1. Largest difference from what BOTH film frames show along the motion
           (`min(|cand - A_warped|, |cand - B_warped|)` on in-bounds pixels),
        2. Difference from `F` (`|cand - F|` when `f_bgr` is provided),
        3. The `unsure_mask` (weighted by upstream clearly-wrong level `40/4 = 10.0` in 8-bit),
      strictly excluding black bars (`active_mask`) and searching the FULL active frame (including corners!).
    """
    H, W = cand_bgr.shape[:2]
    cw = min(crop_w, W)
    ch = min(crop_h, H)
    act = (
        active_mask.astype(bool)
        if (active_mask is not None and active_mask.shape == (H, W))
        else np.ones((H, W), dtype=bool)
    )
    cand_f = cand_bgr.astype(np.float32)

    if truth_bgr is not None:
        err = np.abs(cand_f - truth_bgr.astype(np.float32)).mean(axis=2)
        err = np.where(act, err, 0.0)
        kw, kh = max(1, min(64, cw)), max(1, min(64, ch))
        sm = cv2.boxFilter(err, -1, (kw, kh), borderType=cv2.BORDER_CONSTANT)
        if float(sm.max()) > 0.0:
            cy, cx = np.unravel_index(int(np.argmax(sm)), sm.shape)
        else:
            cy, cx = H // 2, W // 2
        reason = "worst: vs true"
    else:
        score = np.zeros((H, W), dtype=np.float32)
        parts: List[str] = []

        # 1. Disagreement with BOTH film frames along motion (min(|cand - A_warped|, |cand - B_warped|))
        has_ab = (a_warped_bgr is not None) or (b_warped_bgr is not None)
        if has_ab:
            va = (
                a_valid_mask.astype(bool)
                if (a_valid_mask is not None and a_valid_mask.shape == (H, W))
                else np.ones((H, W), dtype=bool)
            )
            vb = (
                b_valid_mask.astype(bool)
                if (b_valid_mask is not None and b_valid_mask.shape == (H, W))
                else np.ones((H, W), dtype=bool)
            )
            if a_warped_bgr is not None and b_warped_bgr is not None:
                da = np.abs(cand_f - a_warped_bgr.astype(np.float32)).mean(axis=2)
                db = np.abs(cand_f - b_warped_bgr.astype(np.float32)).mean(axis=2)
                ab_err = np.where(
                    va & vb,
                    np.minimum(da, db),
                    np.where(va, da, np.where(vb, db, 0.0)),
                )
            elif a_warped_bgr is not None:
                ab_err = np.where(va, np.abs(cand_f - a_warped_bgr.astype(np.float32)).mean(axis=2), 0.0)
            else:
                ab_err = np.where(vb, np.abs(cand_f - b_warped_bgr.astype(np.float32)).mean(axis=2), 0.0)
            score = score + ab_err
            parts.append("A/B motion")

        # 2. Difference from F (when provided and non-identical to candidate)
        if f_bgr is not None:
            f_err = np.abs(cand_f - f_bgr.astype(np.float32)).mean(axis=2)
            if float(np.where(act, f_err, 0.0).max()) > 0.0:
                w_f = F_DIFF_WEIGHT_WITH_AB if has_ab else 1.0
                score = score + w_f * f_err
                parts.append("F")

        # 3. Post-decision unsure mask (weighted at upstream clearly-wrong level 40/4 = 10.0)
        if unsure_mask is not None and unsure_mask.shape == (H, W):
            u_f = unsure_mask.astype(np.float32)
            score = score + u_f * CLEARLY_WRONG_8BIT
            parts.append("unsure")

        score = np.where(act, score, 0.0)
        kw, kh = max(1, min(48, cw // 2)), max(1, min(48, ch // 2))
        sm = cv2.boxFilter(score, -1, (kw, kh), borderType=cv2.BORDER_CONSTANT)
        sm_act = np.where(act, sm, -1.0)
        if parts and float(sm_act.max()) > 0.0:
            cy, cx = np.unravel_index(int(np.argmax(sm_act)), sm_act.shape)
            reason = "worst: vs " + " + ".join(parts)
        else:
            cy, cx = H // 2, W // 2
            reason = "worst: centre fallback (zero diff/unsure)"

    x0 = max(0, min(W - cw, int(cx - cw // 2)))
    y0 = max(0, min(H - ch, int(cy - ch // 2)))
    if return_reason:
        return x0, y0, reason
    return x0, y0


def build_worst_places_sheet(
    rows: List[Dict[str, Any]],
    out_path: str,
    header_title: str,
) -> Tuple[str, Tuple[int, int, int]]:
    """Build ONE PNG contact sheet strictly <= 1800 px wide (1784 px = 4x436 + 5x8) showing worst places."""
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    canvas: List[np.ndarray] = []

    hdr = np.full((36, SHEET_W, 3), 24, dtype=np.uint8)
    cv2.putText(hdr, header_title[:145], (10, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.54, (255, 240, 180), 1, cv2.LINE_AA)
    canvas.append(hdr)

    def _crop_panel(img: Optional[np.ndarray], x0: int, y0: int, cw: int, ch: int, zoom: int, lbl: str, sub: str = "") -> np.ndarray:
        ph = ch * zoom
        if img is None:
            p = np.full((ph, PANEL_W, 3), 38, dtype=np.uint8)
            cv2.putText(p, "N/A (no truth)", (16, ph // 2), cv2.FONT_HERSHEY_SIMPLEX, 0.52, (205, 205, 205), 1, cv2.LINE_AA)
        else:
            patch = img[y0 : y0 + ch, x0 : x0 + cw]
            p = cv2.resize(patch, (PANEL_W, ph), interpolation=cv2.INTER_NEAREST)
        bar_h = 38 if sub else 22
        p[:bar_h, :] = (p[:bar_h, :].astype(np.float32) * 0.28).astype(np.uint8)
        cv2.putText(p, lbl[:46], (6, 16), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (255, 255, 255), 1, cv2.LINE_AA)
        if sub:
            cv2.putText(p, sub[:56], (6, 32), cv2.FONT_HERSHEY_SIMPLEX, 0.37, (210, 235, 255), 1, cv2.LINE_AA)
        return p

    for row in rows:
        zoom = int(row.get("zoom", 2))
        panel_h = int(row.get("panel_h", 264))
        cw, ch = PANEL_W // zoom, panel_h // zoom
        x0, y0 = row["crop_xy"]
        title_txt = str(row["title"])
        method_txt = str(row.get("worst_crop_method", "")).strip()
        if method_txt and method_txt not in title_txt:
            title_txt = f"{title_txt} | {method_txt}"
        rhdr = np.full((26, SHEET_W, 3), 42, dtype=np.uint8)
        cv2.putText(rhdr, title_txt[:185], (10, 18), cv2.FONT_HERSHEY_SIMPLEX, 0.43, (240, 245, 240), 1, cv2.LINE_AA)
        canvas.append(rhdr)

        gap_c = np.full((panel_h, GAP, 3), 18, dtype=np.uint8)
        panels = [
            _crop_panel(row.get("real"), x0, y0, cw, ch, zoom, "real (truth)"),
            _crop_panel(row.get("F"), x0, y0, cw, ch, zoom, "F (frozen_plain)"),
            _crop_panel(row.get("BEST"), x0, y0, cw, ch, zoom, "BEST"),
            _crop_panel(row.get("cand"), x0, y0, cw, ch, zoom, row.get("cand_label", "candidate"), row.get("cand_sub", "")),
        ]
        strip = np.hstack([gap_c, panels[0], gap_c, panels[1], gap_c, panels[2], gap_c, panels[3], gap_c])
        assert strip.shape[1] == SHEET_W <= SHEET_MAX_W
        canvas.append(strip)
        canvas.append(np.full((GAP, SHEET_W, 3), 18, dtype=np.uint8))

    sheet = np.vstack(canvas)
    assert sheet.shape[1] <= SHEET_MAX_W, f"Sheet width {sheet.shape[1]} > {SHEET_MAX_W}"
    cv2.imwrite(out_path, sheet)
    return out_path, sheet.shape


def summarize_by_group(rows: List[Dict[str, Any]]) -> Dict[str, Dict[str, Any]]:
    """Aggregate per-label & per-group stats (races, film_places, made_figures strictly apart),
    including luma + colour means and mean/WORST picture `would_need_fallback_pct` with exact worst `case_id`."""
    grouped: Dict[Tuple[str, str], List[Dict[str, Any]]] = {}
    for r in rows:
        key = (str(r.get("label", "")), str(r.get("group", "unknown")))
        grouped.setdefault(key, []).append(r)

    summary: Dict[str, Dict[str, Any]] = {}
    for (lbl, grp), items in sorted(grouped.items()):
        def _mean_num(col: str) -> Optional[float]:
            vals = [float(x[col]) for x in items if isinstance(x.get(col), (int, float))]
            return round(sum(vals) / len(vals), 3) if vals else None

        fb_pairs = [
            (float(x["would_need_fallback_pct"]), str(x.get("case_id", "")))
            for x in items
            if isinstance(x.get("would_need_fallback_pct"), (int, float))
        ]
        if fb_pairs:
            fb_mean = round(sum(v for v, _ in fb_pairs) / len(fb_pairs), 4)
            fb_worst_val, fb_worst_case = max(fb_pairs, key=lambda p: p[0])
            fb_worst_val = round(fb_worst_val, 4)
        else:
            fb_mean = None
            fb_worst_val = None
            fb_worst_case = ""

        summary.setdefault(lbl, {})[grp] = {
            "count": len(items),
            "mean_removed_pct": _mean_num("removed_pct"),
            "mean_damaged_pct": _mean_num("damaged_pct"),
            "mean_small_pct": _mean_num("small_pct"),
            "mean_nearest_removed_pct": _mean_num("nearest_removed_pct"),
            "mean_nearest_damaged_pct": _mean_num("nearest_damaged_pct"),
            "mean_colour_removed_pct": _mean_num("colour_removed_pct"),
            "mean_colour_damaged_pct": _mean_num("colour_damaged_pct"),
            "mean_colour_worst_1pct": _mean_num("colour_worst_1pct"),
            "mean_clearly_wrong_px": _mean_num("clearly_wrong_px"),
            "mean_soft_tiles_pct": _mean_num("soft_tiles_pct"),
            "mean_would_need_fallback_pct": fb_mean,
            "worst_would_need_fallback_pct": fb_worst_val,
            "worst_would_need_fallback_case": fb_worst_case,
        }
    return summary


def write_unified_report(
    rows: List[Dict[str, Any]],
    out_dir: str,
    run_tag: str,
    flicker_summary: Optional[Dict[str, Any]] = None,
    *,
    cases_omitted: int = 0,
    omitted_case_ids: Optional[Sequence[str]] = None,
    time_limit_s: Optional[float] = None,
) -> Dict[str, str]:
    """Write unified Markdown + JSON + CSV summary tables including hold_k primary luma + COLOUR scores,
    explicit nearest secondary columns, unified `would_need_fallback_pct` + ALL doubt breakdown parts,
    cold compute station timing, worst-crop selection method, time-limit omitted cases, and flicker."""
    os.makedirs(out_dir, exist_ok=True)
    json_path = os.path.join(out_dir, f"{run_tag}_table.json")
    csv_path = os.path.join(out_dir, f"{run_tag}_table.csv")
    md_path = os.path.join(out_dir, f"{run_tag}_table.md")

    omitted_list = list(omitted_case_ids or [])
    n_omitted = max(int(cases_omitted), len(omitted_list))
    group_summary = summarize_by_group(rows)
    payload = {
        "run_tag": run_tag,
        "judder_ref_primary": "hold_k",
        "cases_omitted": n_omitted,
        "omitted_case_ids": omitted_list,
        "time_limit_s": time_limit_s,
        "rows": rows,
        "group_summary": group_summary,
        "flicker": flicker_summary or {},
    }
    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)

    fieldnames = [
        "label", "group", "case_id",
        "removed_pct", "damaged_pct", "small_pct",
        "nearest_removed_pct", "nearest_damaged_pct", "nearest_small_pct",
        "colour_removed_pct", "colour_damaged_pct", "colour_worst_1pct",
        "nearest_colour_removed_pct", "nearest_colour_damaged_pct",
        "clearly_wrong_px", "colour_clearly_wrong_px", "soft_tiles_pct",
        "would_need_fallback_pct", "would_need_fallback_full_pct", "would_need_fallback_scope",
        "fb_unseen_pct", "fb_bg_un_pct", "fb_fg_unk_pct", "fb_matcher_trust_low_pct",
        "fb_odd_frame_disagree_pct", "fb_undecided_order_pct", "fb_repaired_unknown_pct",
        "fb_opt4_unconf_pct", "fb_hook_unsure_pct", "fb_opt3_water_unsure_pct", "fb_other_union_pct",
        "better_vs_BEST_pct", "worse_vs_BEST_pct", "colour_better_vs_BEST_pct", "colour_worse_vs_BEST_pct",
        "better_vs_F_pct", "worse_vs_F_pct", "colour_better_vs_F_pct", "colour_worse_vs_F_pct",
        "flicker_status", "worst_crop_method",
        "st1_ms", "st2_ms", "st3_ms", "st4_ms", "st5_ms", "st6_ms", "st7_ms", "total_ms", "wall_ms",
    ]
    with open(csv_path, "w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=fieldnames, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)

    lines = [
        f"# Unified Results Table — `{run_tag}`",
        "",
        "*(Primary measure: **`hold_k`** — against film frame `k` held as on a real 24p screen. `Nearest` is shown strictly as a second named column. `Would need fallback %` uses ONE unified definition across ALL presets, excluding black bars. `Time/station` reports genuine cold compute ms.)*",
    ]
    if n_omitted > 0:
        tl_txt = f" (time limit {time_limit_s:g}s)" if time_limit_s is not None else ""
        lines.append("")
        lines.append(f"**{n_omitted} cases left out{tl_txt}:** {', '.join(omitted_list) if omitted_list else '(unlisted)'}")
    lines.extend(
        [
            "",
            "| Label | Group | Case | Luma hold_k Rem/Dmg/Sm % | Nearest Rem/Dmg % | Colour hold_k Rem/Dmg/W1% | Clearly wrong px | Soft tiles % | Would need fallback % (unseen/trust/odd/order/rep/other) | Luma vs BEST (+ / -) | Colour vs BEST (+ / -) | Luma vs F (+ / -) | Colour vs F (+ / -) | Flicker | Time/station cold ms (1/2/3/4/5/6/7) |",
            "|---|---|---|---|---|---|---:|---:|---|---|---|---|---|---|---|",
        ]
    )
    for r in rows:
        l_rd = f"{r.get('removed_pct', '-')}/{r.get('damaged_pct', '-')}/{r.get('small_pct', '-')}"
        nr_rd = f"{r.get('nearest_removed_pct', '-')}/{r.get('nearest_damaged_pct', '-')}"
        c_rd = f"{r.get('colour_removed_pct', '-')}/{r.get('colour_damaged_pct', '-')}/{r.get('colour_worst_1pct', '-')}"
        b_best = f"{r.get('better_vs_BEST_pct', '-')}/{r.get('worse_vs_BEST_pct', '-')}"
        cb_best = f"{r.get('colour_better_vs_BEST_pct', '-')}/{r.get('colour_worse_vs_BEST_pct', '-')}"
        b_f = f"{r.get('better_vs_F_pct', '-')}/{r.get('worse_vs_F_pct', '-')}"
        cb_f = f"{r.get('colour_better_vs_F_pct', '-')}/{r.get('colour_worse_vs_F_pct', '-')}"
        tms = "/".join(f"{float(r.get(f'st{i}_ms', 0.0)):.0f}" for i in range(1, 8))
        fb_val = r.get("would_need_fallback_pct", "-")
        if "fb_other_union_pct" in r and isinstance(r.get("fb_other_union_pct"), (int, float)):
            other_fb = round(float(r["fb_other_union_pct"]), 2)
        else:
            raw_other_sum = (
                float(r.get("fb_bg_un_pct", 0.0))
                + float(r.get("fb_fg_unk_pct", 0.0))
                + float(r.get("fb_opt4_unconf_pct", 0.0))
                + float(r.get("fb_hook_unsure_pct", 0.0))
                + float(r.get("fb_opt3_water_unsure_pct", 0.0))
            )
            if isinstance(fb_val, (int, float)):
                raw_other_sum = min(raw_other_sum, float(fb_val))
            other_fb = round(raw_other_sum, 2)
        fb_str = (
            f"{fb_val} ("
            f"{r.get('fb_unseen_pct', 0.0)}/"
            f"{r.get('fb_matcher_trust_low_pct', 0.0)}/"
            f"{r.get('fb_odd_frame_disagree_pct', 0.0)}/"
            f"{r.get('fb_undecided_order_pct', 0.0)}/"
            f"{r.get('fb_repaired_unknown_pct', 0.0)}/"
            f"{other_fb})"
        )
        cw_str = r.get("clearly_wrong_px", "-")
        fl_str = r.get("flicker_status", "n/a (not evaluated)")
        lines.append(
            f"| {r.get('label','')} | {r.get('group','')} | {r.get('case_id','')} | "
            f"{l_rd} | {nr_rd} | {c_rd} | {cw_str} | {r.get('soft_tiles_pct','-')} | "
            f"{fb_str} | {b_best} | {cb_best} | {b_f} | {cb_f} | {fl_str} | {tms} |"
        )

    # Mandatory group-split summary (races and film places apart, per picture mean + worst picture)
    lines.extend(
        [
            "",
            "## Group Summary — Races vs Film Places Apart (Primary: `hold_k`; Secondary: `nearest`)",
            "",
            "| Label | Group | Pictures | Mean hold_k Rem % | Mean hold_k Dmg % | Mean hold_k Sm % | Mean Nearest Rem % | Mean Colour hold_k Rem % | Mean Colour hold_k Dmg % | Mean Clearly wrong px | Mean Soft tiles % | Mean Would need fallback % | Worst Would need fallback % (Case) |",
            "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|",
        ]
    )
    for lbl, grps in group_summary.items():
        for grp in ("races", "film_places", "made_figures"):
            if grp not in grps:
                continue
            g = grps[grp]
            worst_s = (
                f"{g['worst_would_need_fallback_pct']} ({g['worst_would_need_fallback_case']})"
                if g["worst_would_need_fallback_pct"] is not None
                else "-"
            )
            lines.append(
                f"| {lbl} | {grp} | {g['count']} | "
                f"{g['mean_removed_pct'] if g['mean_removed_pct'] is not None else '-'} | "
                f"{g['mean_damaged_pct'] if g['mean_damaged_pct'] is not None else '-'} | "
                f"{g['mean_small_pct'] if g['mean_small_pct'] is not None else '-'} | "
                f"{g['mean_nearest_removed_pct'] if g['mean_nearest_removed_pct'] is not None else '-'} | "
                f"{g['mean_colour_removed_pct'] if g['mean_colour_removed_pct'] is not None else '-'} | "
                f"{g['mean_colour_damaged_pct'] if g['mean_colour_damaged_pct'] is not None else '-'} | "
                f"{g['mean_clearly_wrong_px'] if g['mean_clearly_wrong_px'] is not None else '-'} | "
                f"{g['mean_soft_tiles_pct'] if g['mean_soft_tiles_pct'] is not None else '-'} | "
                f"{g['mean_would_need_fallback_pct'] if g['mean_would_need_fallback_pct'] is not None else '-'} | "
                f"{worst_s} |"
            )

    # ALWAYS emit Flicker in Shown Order section (never silently omit!)
    lines.extend(["", "## Flicker in Shown Order", ""])
    if flicker_summary:
        lines.extend(["```json", json.dumps(flicker_summary, indent=2), "```"])
    else:
        lines.append("| Label | Group | Case | Flicker Status |")
        lines.append("|---|---|---|---|")
        for r in rows:
            lines.append(
                f"| {r.get('label', '')} | {r.get('group', '')} | {r.get('case_id', '')} | "
                f"{r.get('flicker_status', 'n/a (single-frame place)')} |"
            )

    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")

    return {"json": json_path, "csv": csv_path, "md": md_path}
