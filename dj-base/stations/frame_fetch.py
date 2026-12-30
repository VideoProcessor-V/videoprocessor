"""frame_fetch.py: Shared self-contained single-frame fetch unit (Added 11:40).

ONE contract shared by Station 5 (Background) and future Temporal Detail frame borrowing:
  - Inputs:
      * `frame_idx`: ANY integer film frame number (NOT restricted to the 4 de-judder frames).
      * `anchor_frame_idx`: Base film pair anchor frame index `k`.
      * `moment`: Effective shift `s_eff` relative to `[k, k+1]`.
      * `thing`: `0` (`FRAME_FETCH_THING_BG`) for background/scene, `> 0` for a foreground thing.
      * `place`: Optional explicit full-res `(place_x4, place_y4)` coordinates, or `None` for the
                 full picture grid.
      * `part_pixel`: `True` for continuous sub-pixel bicubic fetch (zero half-pixel offset);
                      `False` for whole-pixel luma + 4-tap `(-1, 9, 9, -1)/16` cubic chroma.
      * `fetch_picture`: `True` to sample `(luma, chroma)` in the same call; `False` to query
                         position, visibility, trust, and whole-pixel indices with zero extra
                         picture fetches or extra memory (used by Station 5 candidate scoring).
  - Outputs (`FrameFetchResult`):
      * `position_x4`, `position_y4`: Continuous full-res source coordinates (`align_corners=False`
        pixel-center convention where integer pixel `i` has center `i + 0.5`).
      * `luma`, `chroma`: Sampled picture planes (or `None` when `fetch_picture=False`).
      * `visibility`: `uint8` 4-state (`0=VISIBLE`, `1=HIDDEN`, `2=OUTSIDE`, `3=UNKNOWN`).
      * `trust`: `float32` scalar certainty in `[0.0, 1.0]` (`0.0` outside/hidden/unknown, `0.5` visible
        but marked uncertain `un`/`unk`, `1.0` clean visible).
      * `whole_x4`, `whole_y4`, `flat_idx`: Clamped integer coordinates & flat index.

Explicitly OUTSIDE this unit (stays strictly in `station5_background.py`):
  - Multi-frame agreement voting (`bg_frame_agreement`).
  - Choosing which single frame wins (`VAL -> LAST` priority + directional hole fill).
"""
from __future__ import annotations

from typing import Any, Mapping, Optional, Tuple
import torch

from contracts import (
    FRAME_FETCH_THING_BG,
    FrameCutState,
    FrameFetchResult,
    FrameFetchVisibility,
)
import ops


def _back_at(
    m: torch.Tensor,
    t: float,
    xyh_x: torch.Tensor,
    xyh_y: torch.Tensor,
    n: int = 5,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """5-iteration fixed-point lookback at arbitrary half-res coordinates `(xyh_x, xyh_y)`."""
    x, y = xyh_x, xyh_y
    for _ in range(n):
        v = ops.bil(m, x, y)
        x = x * 0.3 + 0.7 * (xyh_x - t * v[0])
        y = y * 0.3 + 0.7 * (xyh_y - t * v[1])
    v = ops.bil(m, x, y)
    return xyh_x - t * v[0], xyh_y - t * v[1]


def _back_at_safe(
    m: torch.Tensor,
    t: float,
    is_full_grid: bool,
    xyh_x: torch.Tensor,
    xyh_y: torch.Tensor,
    grid: ops.Grid,
    n: int = 5,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """5-iteration fixed-point lookback preserving 0.0 ULP on finite fields and NaN fail-closed on non-finite cells."""
    if bool(torch.isfinite(m).all()):
        if is_full_grid:
            return ops.back(m, t, grid, n=n)
        return _back_at(m, t, xyh_x, xyh_y, n=n)
    x, y = (grid.Xh, grid.Yh) if is_full_grid else (xyh_x, xyh_y)
    bad = torch.zeros_like(x, dtype=torch.bool)
    z0 = torch.zeros_like(x)
    for _ in range(n):
        sx = torch.where(bad, z0, x)
        sy = torch.where(bad, z0, y)
        v = ops.bil(m, sx, sy)
        bad = bad | (~torch.isfinite(v[0])) | (~torch.isfinite(v[1]))
        x = torch.where(bad, x, x * 0.3 + 0.7 * (xyh_x - t * v[0]))
        y = torch.where(bad, y, y * 0.3 + 0.7 * (xyh_y - t * v[1]))
    sx = torch.where(bad, z0, x)
    sy = torch.where(bad, z0, y)
    v = ops.bil(m, sx, sy)
    bad = bad | (~torch.isfinite(v[0])) | (~torch.isfinite(v[1]))
    nan_t = torch.full_like(x, float("nan"))
    return torch.where(bad, nan_t, xyh_x - t * v[0]), torch.where(bad, nan_t, xyh_y - t * v[1])


def _infer_grid(
    grid: Optional[ops.Grid],
    device: Optional[torch.device],
    anchor_frame_idx: int,
    eff_source: Optional[Any],
    cuts: Optional[Mapping[int, FrameCutState]],
    target_cut: Optional[FrameCutState],
    fwd_motion: Optional[Mapping[int, torch.Tensor]],
    bwd_motion: Optional[Mapping[int, torch.Tensor]],
    target_frame_yu: Optional[Tuple[torch.Tensor, torch.Tensor]],
    anchor_xy_half: Optional[Tuple[torch.Tensor, torch.Tensor]],
) -> ops.Grid:
    """Derive `(H, W)` and target device cleanly from supplied inputs without hardcoded sizes."""
    if grid is not None:
        if device is None or grid.device == torch.device(device):
            return grid
        return ops.get_grid(grid.H, grid.W, device)
    if target_cut is not None:
        H, W = target_cut.fg.shape[-2:]
        dev = device or target_cut.fg.device
        return ops.get_grid(H, W, dev)
    if cuts:
        any_cut = next(iter(cuts.values()))
        H, W = any_cut.fg.shape[-2:]
        dev = device or any_cut.fg.device
        return ops.get_grid(H, W, dev)
    for mp in (fwd_motion, bwd_motion):
        if mp:
            any_m = next(iter(mp.values()))
            H, W = any_m.shape[-2:]
            dev = device or any_m.device
            return ops.get_grid(H, W, dev)
    if target_frame_yu is not None:
        H, W = target_frame_yu[1].shape[-2:]
        dev = device or target_frame_yu[0].device
        return ops.get_grid(H, W, dev)
    if anchor_xy_half is not None:
        H4, W4 = anchor_xy_half[0].shape[-2:]
        dev = device or anchor_xy_half[0].device
        return ops.get_grid(H4 // 2, W4 // 2, dev)
    if eff_source is not None and eff_source.lo <= anchor_frame_idx <= eff_source.hi:
        I_a = eff_source.frame(anchor_frame_idx)[2]
        H, W = I_a.shape[-2:]
        dev = device or I_a.device
        return ops.get_grid(H, W, dev)
    raise ValueError("fetch_frame_place requires grid, cuts, motion, target_frame_yu, or an in-range eff_source.")


def _outside_result(
    frame_idx: int,
    orig_shape: Tuple[int, ...],
    chroma_shape: Tuple[int, ...],
    fetch_picture: bool,
    width4: int,
    dev: torch.device,
) -> FrameFetchResult:
    """Construct a fail-closed OUTSIDE result with trust=0.0."""
    zeros_f = torch.zeros(orig_shape, dtype=torch.float32, device=dev)
    zeros_i = torch.zeros(orig_shape, dtype=torch.long, device=dev)
    vis = torch.full(orig_shape, int(FrameFetchVisibility.OUTSIDE), dtype=torch.uint8, device=dev)
    luma = torch.zeros(orig_shape, dtype=torch.float32, device=dev) if fetch_picture else None
    chroma = torch.zeros((2, *chroma_shape), dtype=torch.float32, device=dev) if fetch_picture else None
    return FrameFetchResult(
        frame_idx=int(frame_idx),
        position_x4=zeros_f,
        position_y4=zeros_f.clone(),
        luma=luma,
        chroma=chroma,
        visibility=vis,
        trust=zeros_f.clone(),
        flat_idx=zeros_i,
        width4=int(width4),
    )


def _sample_bicubic(img_chw: torch.Tensor, pos_x: torch.Tensor, pos_y: torch.Tensor) -> torch.Tensor:
    """Exact 4x4 Catmull-Rom cubic (a=-0.5) at `align_corners=False` pixel centers.

    - At integer pixel centers (`pos = i + 0.5`): weights=(0, 1, 0, 0) -> exact 0.0 ULP copy.
    - At half-pixel midpoints (`pos = i + 1.0`): weights=(-1, 9, 9, -1)/16 -> exact match to ops.cub.
    - Reproduces constant and linear gradients exactly on interior pixels.
    """
    h_in, w_in = img_chw.shape[-2:]
    px = pos_x - 0.5
    py = pos_y - 0.5
    ix0 = px.floor().long()
    iy0 = py.floor().long()
    fx = px - ix0.float()
    fy = py - iy0.float()

    fx2 = fx * fx
    fx3 = fx2 * fx
    wx = (
        -0.5 * fx + fx2 - 0.5 * fx3,
        1.0 - 2.5 * fx2 + 1.5 * fx3,
        0.5 * fx + 2.0 * fx2 - 1.5 * fx3,
        -0.5 * fx2 + 0.5 * fx3,
    )
    fy2 = fy * fy
    fy3 = fy2 * fy
    wy = (
        -0.5 * fy + fy2 - 0.5 * fy3,
        1.0 - 2.5 * fy2 + 1.5 * fy3,
        0.5 * fy + 2.0 * fy2 - 1.5 * fy3,
        -0.5 * fy2 + 0.5 * fy3,
    )

    out = torch.zeros((img_chw.shape[0], *pos_x.shape), dtype=img_chw.dtype, device=img_chw.device)
    for a_ in range(4):
        yi = (iy0 + a_ - 1).clamp(0, h_in - 1)
        row = torch.zeros_like(out)
        for b_ in range(4):
            xi = (ix0 + b_ - 1).clamp(0, w_in - 1)
            row = row + img_chw[:, yi, xi] * wx[b_]
        out = out + row * wy[a_]
    return out


def _sample_chroma_point_cubic(
    UV: torch.Tensor,
    whole_x4: torch.Tensor,
    whole_y4: torch.Tensor,
    H: int,
    W: int,
) -> torch.Tensor:
    """Exact 4-tap `(-1, 9, 9, -1)/16` chroma cubic at arbitrary full-res whole coordinates."""
    xi = torch.div(whole_x4, 2, rounding_mode="floor")
    yi = torch.div(whole_y4, 2, rounding_mode="floor")
    fx = (whole_x4 % 2) > 0
    fy = (whole_y4 % 2) > 0
    out = torch.zeros((2, *whole_x4.shape), dtype=UV.dtype, device=UV.device)
    k = (-1.0 / 16.0, 9.0 / 16.0, 9.0 / 16.0, -1.0 / 16.0)
    for a_ in range(4):
        wy = torch.where(fy, k[a_], 1.0 if a_ == 1 else 0.0)
        row = torch.zeros_like(out)
        y_idx = (yi + a_ - 1).clamp(0, H - 1)
        for b_ in range(4):
            wx = torch.where(fx, k[b_], 1.0 if b_ == 1 else 0.0)
            x_idx = (xi + b_ - 1).clamp(0, W - 1)
            row = row + UV[:, y_idx, x_idx] * wx
        out = out + row * wy
    return out


def _project_to_frame_half(
    frame_idx: int,
    anchor_frame_idx: int,
    moment: float,
    thing: int,
    is_full_grid: bool,
    xyh_x: torch.Tensor,
    xyh_y: torch.Tensor,
    grid: ops.Grid,
    fwd_motion: Optional[Mapping[int, torch.Tensor]],
    bwd_motion: Optional[Mapping[int, torch.Tensor]],
    anchor_xy_half: Optional[Tuple[torch.Tensor, torch.Tensor]],
    dev: torch.device,
) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
    """Project `(xyh_x, xyh_y)` at `moment` to ANY target `frame_idx` in half-res coordinates.

    Returns `None` (fail closed) if required motion step(s) to reach `frame_idx` are unavailable.
    """
    k = int(anchor_frame_idx)
    f = int(frame_idx)
    t = float(moment)
    fwd = fwd_motion or {}
    bwd = bwd_motion or {}

    def _get_m(mp: Mapping[int, torch.Tensor], idx: int) -> Optional[torch.Tensor]:
        m = mp.get(idx)
        return None if m is None else m.to(dev)

    def _lookback(m: torch.Tensor, shift_t: float) -> Tuple[torch.Tensor, torch.Tensor]:
        return _back_at_safe(m, shift_t, is_full_grid, xyh_x, xyh_y, grid)

    def _step_chain(px: torch.Tensor, py: torch.Tensor, m_step: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
        bad_in = (~torch.isfinite(px)) | (~torch.isfinite(py))
        if bool(bad_in.any()):
            z0 = torch.zeros_like(px)
            v = ops.bil(m_step, torch.where(bad_in, z0, px), torch.where(bad_in, z0, py))
            nan_t = torch.full_like(px, float("nan"))
            return torch.where(bad_in, nan_t, px + v[0]), torch.where(bad_in, nan_t, py + v[1])
        v = ops.bil(m_step, px, py)
        return px + v[0], py + v[1]

    # Foreground thing direct backward lookback at k+1 when bwd_motion[k+1] is provided
    if thing != FRAME_FETCH_THING_BG and anchor_xy_half is None and f >= k + 1:
        mb_k1 = _get_m(bwd, k + 1)
        if mb_k1 is not None and (f == k + 1 or k not in fwd):
            px, py = _lookback(mb_k1, 1.0 - t)
            for cur_f in range(k + 1, f):
                m_step = _get_m(fwd, cur_f)
                if m_step is None:
                    return None
                px, py = _step_chain(px, py, m_step)
            return px, py

    # Establish base point `(p0_x, p0_y)` in anchor frame `k`
    if anchor_xy_half is not None:
        p0_x, p0_y = anchor_xy_half[0].to(dev), anchor_xy_half[1].to(dev)
    else:
        ma_k = _get_m(fwd, k)
        if ma_k is not None:
            p0_x, p0_y = _lookback(ma_k, t)
        elif f == k and abs(t) <= 1e-7:
            p0_x, p0_y = xyh_x, xyh_y
        else:
            return None

    if f == k:
        return p0_x, p0_y

    px, py = p0_x, p0_y
    if f > k:
        for cur_f in range(k, f):
            m_step = _get_m(fwd, cur_f)
            if m_step is None:
                return None
            px, py = _step_chain(px, py, m_step)
        return px, py

    # f < k: chain backward motion k -> k-1 -> ... -> f
    for cur_f in range(k, f, -1):
        m_step = _get_m(bwd, cur_f)
        if m_step is None:
            return None
        px, py = _step_chain(px, py, m_step)
    return px, py


def fetch_frame_place(
    frame_idx: int,
    *,
    anchor_frame_idx: int,
    moment: float,
    thing: int = FRAME_FETCH_THING_BG,
    place: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    eff_source: Optional[Any] = None,
    cuts: Optional[Mapping[int, FrameCutState]] = None,
    fwd_motion: Optional[Mapping[int, torch.Tensor]] = None,
    bwd_motion: Optional[Mapping[int, torch.Tensor]] = None,
    thing_labels: Optional[Mapping[int, torch.Tensor]] = None,
    grid: Optional[ops.Grid] = None,
    device: Optional[torch.device] = None,
    part_pixel: bool = True,
    fetch_picture: bool = True,
    anchor_xy_half: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    target_frame_yu: Optional[Tuple[torch.Tensor, torch.Tensor]] = None,
    target_cut: Optional[FrameCutState] = None,
) -> FrameFetchResult:
    """Query where `(place, thing, moment)` lands in ANY `frame_idx`, its visibility, trust, and picture.

    Multi-frame agreement and choosing which single frame wins stay strictly OUTSIDE this function.
    Fails closed cleanly to `FrameFetchVisibility.OUTSIDE` with `trust = 0.0` whenever `frame_idx`
    lies outside source range or lacks cuts/motion needed to reach or verify it.
    """
    thing_id = int(thing)
    if thing_id < 0:
        raise ValueError(f"thing must be >= 0 (0=background, >0=thing), got {thing_id}")

    g = _infer_grid(
        grid=grid,
        device=device,
        anchor_frame_idx=anchor_frame_idx,
        eff_source=eff_source,
        cuts=cuts,
        target_cut=target_cut,
        fwd_motion=fwd_motion,
        bwd_motion=bwd_motion,
        target_frame_yu=target_frame_yu,
        anchor_xy_half=anchor_xy_half,
    )
    H, W = g.H, g.W
    H4, W4 = 2 * H, 2 * W
    dev = g.device

    is_full_grid = place is None
    if is_full_grid:
        orig_shape: Tuple[int, ...] = (H4, W4)
        chroma_shape: Tuple[int, ...] = (H, W)
        xyh_x, xyh_y = g.Xh, g.Yh
    else:
        px4_in, py4_in = torch.broadcast_tensors(
            torch.as_tensor(place[0], dtype=torch.float32, device=dev),
            torch.as_tensor(place[1], dtype=torch.float32, device=dev),
        )
        orig_shape = tuple(px4_in.shape)
        chroma_shape = orig_shape
        if px4_in.numel() == 0:
            return _outside_result(frame_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)
        if px4_in.ndim == 2:
            p2x, p2y = px4_in, py4_in
        else:
            p2x, p2y = px4_in.reshape(1, -1), py4_in.reshape(1, -1)
        xyh_x = (p2x + 0.5) * 0.5
        xyh_y = (p2y + 0.5) * 0.5

    f_idx = int(frame_idx)

    # 1. Fail closed if target frame is outside source range (unless explicitly provided)
    if eff_source is not None and not (eff_source.lo <= f_idx <= eff_source.hi) and target_frame_yu is None:
        return _outside_result(f_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)

    # 2. Fail closed if no cut/owner state exists to determine visibility in target frame
    cut_t = target_cut if target_cut is not None else (cuts.get(f_idx) if cuts is not None else None)
    if cut_t is None:
        return _outside_result(f_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)

    # 2b. Fail closed if multi-thing labels were supplied without an entry for f_idx (no silent fallback)
    lbl_t: Optional[torch.Tensor] = None
    if thing_id != FRAME_FETCH_THING_BG and thing_labels is not None:
        raw_lbl = thing_labels.get(f_idx)
        if raw_lbl is None:
            unk_res = _outside_result(f_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)
            unk_res.visibility.fill_(int(FrameFetchVisibility.UNKNOWN))
            return unk_res
        lbl_t = raw_lbl.to(dev, dtype=torch.long)

    # 3. Verify picture availability before running work when fetch_picture=True
    if fetch_picture and target_frame_yu is None:
        if eff_source is None or not (eff_source.lo <= f_idx <= eff_source.hi):
            return _outside_result(f_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)

    # 4. Project query place from anchor_frame_idx at `moment` into target `frame_idx`
    proj = _project_to_frame_half(
        frame_idx=f_idx,
        anchor_frame_idx=anchor_frame_idx,
        moment=moment,
        thing=thing_id,
        is_full_grid=is_full_grid,
        xyh_x=xyh_x,
        xyh_y=xyh_y,
        grid=g,
        fwd_motion=fwd_motion,
        bwd_motion=bwd_motion,
        anchor_xy_half=anchor_xy_half if is_full_grid else None,
        dev=dev,
    )
    if proj is None:
        return _outside_result(f_idx, orig_shape, chroma_shape, fetch_picture, W4, dev)
    px, py = proj

    # 5. Continuous full-res position, bounds, visibility, trust, and in-place flat_idx (zero extra 4K buffers)
    position_x4 = 2.0 * px
    position_y4 = 2.0 * py
    del px, py
    all_finite = bool(torch.isfinite(position_x4).all()) and bool(torch.isfinite(position_y4).all())
    need_safe_clamp = (not all_finite) or (
        float(position_x4.abs().amax()) >= 1e7 or float(position_y4.abs().amax()) >= 1e7
    )
    if need_safe_clamp:
        finite = torch.isfinite(position_x4) & torch.isfinite(position_y4)
        neg_one = torch.full_like(position_x4, -1.0)
        sx = torch.where(finite, position_x4.clamp(-1.0, float(W4) + 1.0), neg_one)
        sy = torch.where(finite, position_y4.clamp(-1.0, float(H4) + 1.0), neg_one)
        del neg_one
        ix = sx.floor().long()
        iy = sy.floor().long()
        ins = finite & (ix >= 0) & (ix < W4) & (iy >= 0) & (iy < H4)
        del finite
    else:
        sx = position_x4
        sy = position_y4
        ix = position_x4.floor().long()
        iy = position_y4.floor().long()
        ins = (ix >= 0) & (ix < W4) & (iy >= 0) & (iy < H4)

    ix.clamp_(0, W4 - 1)
    iy.clamp_(0, H4 - 1)

    # Index half-res cut masks directly via (iy >> 1, ix >> 1) — identical to ops.rd4(ops.u2(mask), ix, iy),
    # without allocating redundant full-res int64 copies.
    hy = torch.bitwise_right_shift(iy, 1)
    hx = torch.bitwise_right_shift(ix, 1)
    unknown: Optional[torch.Tensor] = None
    if thing_id == FRAME_FETCH_THING_BG:
        zone_hit = cut_t.zone.to(dev, dtype=torch.bool)[hy, hx]
        un_hit = cut_t.un.to(dev, dtype=torch.bool)[hy, hx]
        visible = ins & (~zone_hit)
        hidden = ins & zone_hit
        uncertain = visible & un_hit
        del zone_hit, un_hit
    else:
        fg_hit = cut_t.fg.to(dev, dtype=torch.bool)[hy, hx]
        if lbl_t is None:
            # Without per-thing labels, a foreground hit CANNOT be confirmed as this exact thing ID:
            # report UNKNOWN (3) with trust=0.0 instead of falsely claiming VISIBLE!
            visible = torch.zeros_like(ins)
            unknown = ins & fg_hit
            hidden = ins & (~fg_hit)
            uncertain = torch.zeros_like(ins)
            del fg_hit
        else:
            fg_hit = fg_hit & (lbl_t[hy, hx] == thing_id)
            unk_hit = cut_t.unk.to(dev, dtype=torch.bool)[hy, hx]
            unconf_hit = (
                cut_t.unconfirmed_fg.to(dev, dtype=torch.bool)[hy, hx]
                if cut_t.unconfirmed_fg is not None
                else torch.zeros_like(ins)
            )
            unknown = ins & fg_hit & unk_hit
            visible = ins & fg_hit & (~unk_hit)
            hidden = ins & (~fg_hit)
            uncertain = visible & unconf_hit
            del fg_hit, unk_hit, unconf_hit
    del hy, hx

    visibility = torch.full(ix.shape, int(FrameFetchVisibility.OUTSIDE), dtype=torch.uint8, device=dev)
    visibility.masked_fill_(hidden, int(FrameFetchVisibility.HIDDEN))
    if unknown is not None:
        visibility.masked_fill_(unknown, int(FrameFetchVisibility.UNKNOWN))
        del unknown
    visibility.masked_fill_(visible, int(FrameFetchVisibility.VISIBLE))
    trust = visible.to(dtype=torch.float32)
    trust.masked_fill_(uncertain, 0.5)
    del visible, hidden, uncertain

    # 6. Optional picture sampling (part-pixel Catmull-Rom OR exact whole-pixel + cubic chroma)
    luma: Optional[torch.Tensor] = None
    chroma: Optional[torch.Tensor] = None
    query_2d_shape = ix.shape
    if fetch_picture:
        if target_frame_yu is not None:
            Y_t = target_frame_yu[0].to(dev, dtype=torch.float32)
            UV_t = target_frame_yu[1].to(dev, dtype=torch.float32)
        else:
            fr_t = eff_source.frame(f_idx)
            Y_t = fr_t[0].to(dev, dtype=torch.float32)
            UV_t = fr_t[1].to(dev, dtype=torch.float32)

        if not part_pixel and not is_full_grid:
            chroma_raw = _sample_chroma_point_cubic(UV_t, ix, iy, H, W)
            chroma = torch.where(ins[None], chroma_raw, torch.zeros_like(chroma_raw))
            del chroma_raw

        # Build flat_idx in-place inside iy, freeing ix immediately
        iy.mul_(W4).add_(ix)
        flat_idx = iy
        del ix, iy

        if part_pixel:
            luma_raw = _sample_bicubic(Y_t[None], sx, sy)[0]
            luma = torch.where(ins, luma_raw, torch.zeros_like(luma_raw))
            del luma_raw
            if is_full_grid:
                p4x_c = sx[::2, ::2]
                p4y_c = sy[::2, ::2]
                ins_c = ins[::2, ::2]
            else:
                p4x_c = sx
                p4y_c = sy
                ins_c = ins
            pos_uv_x = (p4x_c - 0.5) * 0.5 + 0.5
            pos_uv_y = (p4y_c - 0.5) * 0.5 + 0.5
            chroma_raw = _sample_bicubic(UV_t, pos_uv_x, pos_uv_y)
            chroma = torch.where(ins_c[None], chroma_raw, torch.zeros_like(chroma_raw))
            del chroma_raw, pos_uv_x, pos_uv_y
        else:
            luma_raw = Y_t.reshape(-1)[flat_idx.reshape(-1)].reshape(query_2d_shape)
            luma = torch.where(ins, luma_raw, torch.zeros_like(luma_raw))
            del luma_raw
            if is_full_grid:
                lo = lambda q: q[..., ::2, ::2]
                dx = lo(flat_idx % W4 - g.X4)
                dy = lo(flat_idx // W4 - g.Y4)
                chroma_raw = ops.cub(UV_t, dx, dy, g)
                chroma = torch.where(lo(ins)[None], chroma_raw, torch.zeros_like(chroma_raw))
                del chroma_raw, dx, dy
    else:
        # Build flat_idx in-place inside iy, freeing ix immediately
        iy.mul_(W4).add_(ix)
        flat_idx = iy
        del ix, iy

    del ins
    if need_safe_clamp:
        del sx, sy

    # Restore exact requested `place` shape for non-2D queries
    if not is_full_grid and position_x4.shape != orig_shape:
        position_x4 = position_x4.reshape(orig_shape)
        position_y4 = position_y4.reshape(orig_shape)
        visibility = visibility.reshape(orig_shape)
        trust = trust.reshape(orig_shape)
        flat_idx = flat_idx.reshape(orig_shape)
        if luma is not None:
            luma = luma.reshape(orig_shape)
        if chroma is not None:
            chroma = chroma.reshape((2, *orig_shape))

    return FrameFetchResult(
        frame_idx=f_idx,
        position_x4=position_x4,
        position_y4=position_y4,
        luma=luma,
        chroma=chroma,
        visibility=visibility,
        trust=trust,
        flat_idx=flat_idx,
        width4=W4,
    )
