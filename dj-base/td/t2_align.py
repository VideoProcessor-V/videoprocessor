"""t2_align.py: Station T2 — Align neighbour frames strictly through SHARED `fetch_frame_place`.

Contract:
  - Uses `stations.frame_fetch.fetch_frame_place(..., anchor_frame_idx=cur_idx, moment=0.0, ...)`
    for EVERY donor and EVERY thing layer (ZERO private bicubic/coordinate re-implementation).
  - Chains motions of the SAME thing (`thing_id = 0` background, `thing_id > 0` foreground things)
    so covered / hidden places are marked `FrameFetchVisibility.HIDDEN` and excluded.
  - Motion source switch: `"exact"` (known analytic), `"ours"` (dj-base matcher/repaired),
    or `"raw_nvidia"` (`.nvf` raw NVIDIA optical flow).
  - Aligns strictly the pre-separated CLEAN picture from `source.grain_split(donor_idx)`
    (HARD RULE: raises `MissingSharedProductError` if clean picture is missing; NEVER separates grain).
"""
from __future__ import annotations

from typing import Any, Dict, List, Optional, Tuple
import torch
import torch.nn.functional as Fn

from contracts import (
    FRAME_FETCH_THING_BG,
    FrameCutState,
    FrameFetchVisibility,
)
import ops
from stations.frame_fetch import fetch_frame_place

from td.contracts_td import (
    AlignedDonorView,
    MissingSharedProductError,
    T1FramesOutput,
    T2AlignOutput,
    TdFrameSource,
)
from td.inputs_td import (
    assert_entry37_chroma_detail_allowed,
    assert_not_single_frame_grain_split,
)

# Canonical 16x16 cell edge from TdV2Config.h::kCanonicalBlockPx
CELL_PX: int = 16


def _to_half_res_flow(flow: torch.Tensor, H: int, W: int, device: torch.device) -> torch.Tensor:
    """Normalize a 2- or 3-channel flow tensor (half-px units) to shape `(2, H, W)` on `device`."""
    f2 = flow[:2].to(device=device, dtype=torch.float32)
    if f2.shape[-2:] == (H, W):
        return f2
    return Fn.interpolate(f2[None], size=(H, W), mode="bilinear", align_corners=False)[0]


def _make_default_open_cut(H: int, W: int, device: torch.device, frame_idx: int) -> FrameCutState:
    """Fallback fully-visible background FrameCutState when a source provides no foreground cuts."""
    z_bool = torch.zeros((H, W), dtype=torch.bool, device=device)
    z_bool4 = torch.zeros((2 * H, 2 * W), dtype=torch.bool, device=device)
    z_flow = torch.zeros((2, H, W), dtype=torch.float32, device=device)
    return FrameCutState(
        frame_idx=int(frame_idx),
        owner_map=None,
        fg=z_bool,
        fg4_pre_pull=z_bool4,
        zone=z_bool.clone(),
        un=z_bool.clone(),
        bar=z_bool.clone(),
        barp=0.0,
        wa=z_flow,
        wb=z_flow.clone(),
        sc=1.0,
        unk=z_bool.clone(),
        mats=(),
        low="",
    )


def _compute_chained_fb_error_cells(
    cur_idx: int,
    donor_idx: int,
    pos_x4: torch.Tensor,
    pos_y4: torch.Tensor,
    visible_mask: torch.Tensor,
    fwd_map: Dict[int, torch.Tensor],
    bwd_map: Dict[int, torch.Tensor],
    grid: ops.Grid,
    cells_h: int,
    cells_w: int,
) -> torch.Tensor:
    """Project landing positions in `donor_idx` back to `cur_idx` along the reverse chain to measure
    per-16x16-cell forward/backward error in 4K source pixels (-1.0 where unavailable)."""
    dev = pos_x4.device
    H4, W4 = pos_x4.shape[-2:]
    px = pos_x4 * 0.5
    py = pos_y4 * 0.5

    # Walk from donor_idx back to cur_idx along the reverse motion fields
    ok_chain = True
    if donor_idx > cur_idx:
        for f in range(donor_idx, cur_idx, -1):
            m = bwd_map.get(f)
            if m is None:
                ok_chain = False
                break
            v = ops.bil(m.to(dev), px, py)
            px = px + v[0]
            py = py + v[1]
    elif donor_idx < cur_idx:
        for f in range(donor_idx, cur_idx):
            m = fwd_map.get(f)
            if m is None:
                ok_chain = False
                break
            v = ops.bil(m.to(dev), px, py)
            px = px + v[0]
            py = py + v[1]

    if not ok_chain:
        return torch.full((cells_h, cells_w), -1.0, dtype=torch.float32, device=dev)

    back_x4 = 2.0 * px
    back_y4 = 2.0 * py
    ref_x4 = grid.X4[:H4, :W4].to(dev, dtype=torch.float32) + 0.5
    ref_y4 = grid.Y4[:H4, :W4].to(dev, dtype=torch.float32) + 0.5
    err_px = torch.hypot(back_x4 - ref_x4, back_y4 - ref_y4)
    finite_vis = visible_mask & torch.isfinite(err_px)
    err_clean = torch.where(finite_vis, err_px, torch.zeros_like(err_px))

    # Pool onto 16x16 cells anchored at (0, 0)
    pad_h = cells_h * CELL_PX - H4
    pad_w = cells_w * CELL_PX - W4
    if pad_h > 0 or pad_w > 0:
        err_clean = Fn.pad(err_clean[None, None], (0, pad_w, 0, pad_h), value=0.0)[0, 0]
        cnt_t = Fn.pad(finite_vis.float()[None, None], (0, pad_w, 0, pad_h), value=0.0)[0, 0]
    else:
        cnt_t = finite_vis.float()
    err_sum = Fn.avg_pool2d(err_clean[None, None], CELL_PX, stride=CELL_PX)[0, 0] * (CELL_PX * CELL_PX)
    cnt_sum = Fn.avg_pool2d(cnt_t[None, None], CELL_PX, stride=CELL_PX)[0, 0] * (CELL_PX * CELL_PX)
    return torch.where(cnt_sum > 0.0, err_sum / cnt_sum.clamp(min=1.0), torch.full_like(err_sum, -1.0))


def _chain_uncertainty_cells(
    source: TdFrameSource,
    cur_idx: int,
    donor_idx: int,
    motion_source: str,
    cells_h: int,
    cells_w: int,
    device: torch.device,
    *,
    fwd_map: Optional[Dict[int, torch.Tensor]] = None,
    bwd_map: Optional[Dict[int, torch.Tensor]] = None,
    h_half: Optional[int] = None,
    w_half: Optional[int] = None,
    h4: Optional[int] = None,
    w4: Optional[int] = None,
    thing: int = FRAME_FETCH_THING_BG,
) -> torch.Tensor:
    """Accumulate per-16x16-cell uncertainty (4K source px) along steps from cur_idx to donor_idx
    in LAGRANGIAN coordinates (advecting cell center along chained displacement to sample each
    next hop's uncertainty grid, matching `engine_bridge.py`).

    - For `motion_source == "exact"`: analytic ground-truth motion has 0.0 uncertainty unless overridden.
    - When `source.motion_uncertainty(...)` supplies per-hop uncertainties, combines in quadrature
      (`sqrt(sum sigma_step^2)`) across chained hops.
    - H12: ANY `< 0` or non-finite per-hop uncertainty propagates as `-1.0` (unknown sentinel) —
      NEVER clamped to `0.0`!
    - When absent for non-exact motion, returns -1.0 (unmeasured) cleanly matching `TdV2::DonorEvidence`.
    """
    steps: List[Tuple[int, int]] = []
    if donor_idx > cur_idx:
        steps = [(p, 0) for p in range(cur_idx, donor_idx)]  # forward hop p -> p+1
    elif donor_idx < cur_idx:
        steps = [(p, 1) for p in range(cur_idx - 1, donor_idx - 1, -1)]  # backward hop p+1 -> p

    if not steps:
        return torch.zeros((cells_h, cells_w), dtype=torch.float32, device=device)

    eff_h4 = int(h4) if h4 is not None else (int(h_half) * 2 if h_half is not None else cells_h * CELL_PX)
    eff_w4 = int(w4) if w4 is not None else (int(w_half) * 2 if w_half is not None else cells_w * CELL_PX)

    # Initial Lagrangian cell-center positions in 16-px cell index space
    cy_g, cx_g = torch.meshgrid(
        torch.arange(cells_h, dtype=torch.float32, device=device),
        torch.arange(cells_w, dtype=torch.float32, device=device),
        indexing="ij",
    )
    pos_x4 = cx_g * float(CELL_PX) + 0.5 * float(CELL_PX)
    pos_y4 = cy_g * float(CELL_PX) + 0.5 * float(CELL_PX)

    # Base cell-grid normalized sampling coordinates
    acc_sq = torch.zeros((cells_h, cells_w), dtype=torch.float32, device=device)
    any_unknown = torch.zeros((cells_h, cells_w), dtype=torch.bool, device=device)
    have_any = False
    missing_any = False
    use_lagrangian = True

    def _get_flow_for_hop(pair_k: int, side: int) -> Optional[torch.Tensor]:
        if side == 0 and fwd_map is not None and pair_k in fwd_map:
            return fwd_map[pair_k].to(device=device, dtype=torch.float32)
        if side == 1 and bwd_map is not None and (pair_k + 1) in bwd_map:
            return bwd_map[pair_k + 1].to(device=device, dtype=torch.float32)
        mp_fn = getattr(source, "motion_pair", None)
        if callable(mp_fn):
            try:
                mp = mp_fn(pair_k, motion_source, thing=thing)
            except MissingSharedProductError:
                mp = None
            if mp is not None:
                return mp[side].to(device=device, dtype=torch.float32)
        return None

    for hop_i, (pair_k, side) in enumerate(steps):
        u_pair = source.motion_uncertainty(pair_k, motion_source)
        if u_pair is None:
            missing_any = True
            continue
        u = u_pair[side].to(device=device, dtype=torch.float32)
        if u.shape != (cells_h, cells_w):
            # Nearest/bilinear resize only if shape differs; mark unknown if any source value <0 or non-finite
            u_fin = torch.isfinite(u) & (u >= 0.0)
            u_safe = torch.where(u_fin, u, torch.zeros_like(u))
            u_rs = Fn.interpolate(u_safe[None, None], size=(cells_h, cells_w), mode="bilinear", align_corners=False)[0, 0]
            unk_rs = Fn.interpolate((~u_fin).float()[None, None], size=(cells_h, cells_w), mode="nearest")[0, 0] > 0.5
            u = torch.where(unk_rs, torch.full_like(u_rs, -1.0), u_rs)

        if hop_i == 0 or not use_lagrangian:
            u_samp = u
        else:
            # BH5-5: Guard OOB / non-finite advected coordinates BEFORE clamping so any cell
            # pushed out of bounds on ANY intermediate hop propagates -1.0 (unknown sentinel).
            fin_pos = torch.isfinite(pos_x4) & torch.isfinite(pos_y4)
            in_bounds = (
                fin_pos
                & (pos_x4 >= 0.0)
                & (pos_x4 < float(eff_w4))
                & (pos_y4 >= 0.0)
                & (pos_y4 < float(eff_h4))
            )
            any_unknown = any_unknown | (~in_bounds)
            safe_x4 = torch.where(fin_pos, pos_x4, torch.zeros_like(pos_x4))
            safe_y4 = torch.where(fin_pos, pos_y4, torch.zeros_like(pos_y4))
            # Sample next hop uncertainty at advected cell coordinate (nearest cell to preserve exact -1.0 sentinel)
            ix = torch.floor(safe_x4 / float(CELL_PX)).long().clamp(0, cells_w - 1)
            iy = torch.floor(safe_y4 / float(CELL_PX)).long().clamp(0, cells_h - 1)
            u_samp = torch.where(in_bounds, u[iy, ix], torch.full_like(pos_x4, -1.0))

        hop_unk = (~torch.isfinite(u_samp)) | (u_samp < 0.0)
        any_unknown = any_unknown | hop_unk
        valid_u = torch.where(hop_unk, torch.zeros_like(u_samp), u_samp)
        acc_sq = acc_sq + valid_u * valid_u
        have_any = True

        # Advect cell center along this hop's motion field (Lagrangian chaining)
        if hop_i + 1 < len(steps):
            fl = _get_flow_for_hop(pair_k, side)
            if fl is None:
                use_lagrangian = False
            else:
                fh_l, fw_l = int(fl.shape[-2]), int(fl.shape[-1])
                px_h = (pos_x4 * 0.5).clamp(0.0, float(max(0, fw_l - 1)))
                py_h = (pos_y4 * 0.5).clamp(0.0, float(max(0, fh_l - 1)))
                vx_h = ops.bil(fl, px_h, py_h)
                if torch.isfinite(vx_h[0]).all() and torch.isfinite(vx_h[1]).all():
                    pos_x4 = pos_x4 + 2.0 * vx_h[0]
                    pos_y4 = pos_y4 + 2.0 * vx_h[1]
                else:
                    fin_v = torch.isfinite(vx_h[0]) & torch.isfinite(vx_h[1])
                    any_unknown = any_unknown | (~fin_v)
                    pos_x4 = torch.where(fin_v, pos_x4 + 2.0 * vx_h[0], pos_x4)
                    pos_y4 = torch.where(fin_v, pos_y4 + 2.0 * vx_h[1], pos_y4)

    if have_any and not missing_any:
        out = torch.sqrt(acc_sq)
        return torch.where(any_unknown, torch.full_like(out, -1.0), out)
    if have_any and missing_any:
        return torch.full((cells_h, cells_w), -1.0, dtype=torch.float32, device=device)
    if motion_source == "exact":
        return torch.zeros((cells_h, cells_w), dtype=torch.float32, device=device)
    return torch.full((cells_h, cells_w), -1.0, dtype=torch.float32, device=device)


def run_station_t2_align(
    source: TdFrameSource,
    t1_out: T1FramesOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> T2AlignOutput:
    """Station T2: align every selected donor to `cur_idx` at `moment = 0.0` via shared `fetch_frame_place`."""
    cur_idx = int(t1_out.cur_idx)
    motion_source = str(switches.get("motion_source", "ours"))
    part_pixel = bool(switches.get("part_pixel", True))
    same_thing_only = bool(switches.get("same_thing_only", True))
    chroma_detail = bool(switches.get("chroma_detail", False))
    if chroma_detail:
        # H5: Close legacy chroma_detail=True raw / known_paired bypass completely.
        assert_entry37_chroma_detail_allowed(source, cur_idx)

    cur_split = source.grain_split(cur_idx)
    if cur_split is None or cur_split.clean_y is None:
        raise MissingSharedProductError(
            f"Station T2 requires pre-separated clean picture from shared separator for current frame {cur_idx}."
        )
    assert_not_single_frame_grain_split(cur_split, frame_idx=cur_idx)

    H4, W4 = cur_split.clean_y.shape[-2:]
    H, W = (H4 + 1) // 2, (W4 + 1) // 2
    grid = ops.get_grid(H, W, device)
    cells_h = (H4 + CELL_PX - 1) // CELL_PX
    cells_w = (W4 + CELL_PX - 1) // CELL_PX

    # Determine distinct things in the current frame (0 = background, >0 = foreground things)
    cur_things_h = source.thing_labels(cur_idx)
    if same_thing_only and cur_things_h is not None:
        cur_things_h = cur_things_h.to(device=device, dtype=torch.long)
        unique_things = [int(v) for v in torch.unique(cur_things_h).tolist() if int(v) >= 0]
        if FRAME_FETCH_THING_BG not in unique_things:
            unique_things.insert(0, FRAME_FETCH_THING_BG)
        cur_things4 = ops.u2(cur_things_h)[:H4, :W4]
    else:
        unique_things = [FRAME_FETCH_THING_BG]
        cur_things_h = None
        cur_things4 = None

    # Pre-collect cut states & thing labels across the active span of selected donors
    span_frames = sorted({cur_idx} | set(t1_out.selected_donors))
    cuts_map: Dict[int, FrameCutState] = {}
    labels_map: Optional[Dict[int, torch.Tensor]] = {} if (same_thing_only and cur_things_h is not None) else None
    for fi in span_frames:
        cs = source.cut_state(fi)
        cuts_map[fi] = cs if cs is not None else _make_default_open_cut(H, W, device, fi)
        if labels_map is not None:
            tl = source.thing_labels(fi)
            if tl is not None:
                labels_map[fi] = tl.to(device=device, dtype=torch.long)

    # Collect per-thing motion chains across every needed step between min(span_frames) and max(span_frames)
    min_f = min(span_frames)
    max_f = max(span_frames)
    fwd_by_thing: Dict[int, Dict[int, torch.Tensor]] = {tid: {} for tid in unique_things}
    bwd_by_thing: Dict[int, Dict[int, torch.Tensor]] = {tid: {} for tid in unique_things}
    thing_motion_fallbacks: List[Tuple[int, int]] = []
    thing_missing_hops: List[Tuple[int, int]] = []
    for tid in unique_things:
        for p in range(min_f, max_f):
            mp = source.motion_pair(p, motion_source, thing=tid)
            if mp is None and tid != FRAME_FETCH_THING_BG:
                # Fall back to general/background field ONLY if source does not split per-thing motion pairs;
                # record every single fallback visibly in diagnostics (Rule 4 / Should-Fix #2).
                mp = source.motion_pair(p, motion_source, thing=FRAME_FETCH_THING_BG)
                if mp is not None:
                    thing_motion_fallbacks.append((int(p), int(tid)))
                else:
                    thing_missing_hops.append((int(p), int(tid)))
            elif mp is None and tid == FRAME_FETCH_THING_BG:
                thing_missing_hops.append((int(p), int(tid)))
            if mp is not None:
                fwd_by_thing[tid][p] = _to_half_res_flow(mp[0], H, W, device)
                bwd_by_thing[tid][p + 1] = _to_half_res_flow(mp[1], H, W, device)

    actual_fn = getattr(source, "motion_source_actual", None)
    motion_source_actual = str(actual_fn(motion_source)) if callable(actual_fn) else motion_source

    aligned_views: List[AlignedDonorView] = []
    dropped_donors: Dict[int, str] = {}
    total_fetch_calls = 0
    chroma_clean_fallback_count = 0

    anchor_xy_half = (grid.Xh, grid.Yh)

    for donor_idx in t1_out.selected_donors:
        donor_split = source.grain_split(donor_idx)
        if donor_split is not None:
            assert_not_single_frame_grain_split(donor_split, frame_idx=donor_idx)
        if donor_split is None or donor_split.clean_y is None:
            dropped_donors[donor_idx] = "missing_shared_clean_picture"
            continue

        donor_clean_y = donor_split.clean_y.to(device=device, dtype=torch.float32)
        if donor_split.clean_uv is not None:
            donor_clean_uv = donor_split.clean_uv.to(device=device, dtype=torch.float32)
            has_presep_donor_uv = True
        else:
            if chroma_detail:
                raise MissingSharedProductError(
                    f"Station T2 requires pre-separated clean_uv for donor frame {donor_idx} when chroma_detail=True; "
                    "blending raw unseparated film_uv is forbidden (Entry #23 / Rule 4)."
                )
            # Placeholder only for fetch_frame_place's (Y, UV) signature; chroma_clean is marked None so T4
            # never blends raw unseparated film_uv.
            donor_clean_uv = donor_split.film_uv.to(device=device, dtype=torch.float32)
            has_presep_donor_uv = False
            chroma_clean_fallback_count += 1

        # Verify required motion chain exists for background (minimum requirement)
        chain_ok = True
        if donor_idx > cur_idx:
            chain_ok = all(p in fwd_by_thing[FRAME_FETCH_THING_BG] for p in range(cur_idx, donor_idx))
        elif donor_idx < cur_idx:
            chain_ok = all(p in bwd_by_thing[FRAME_FETCH_THING_BG] for p in range(cur_idx, donor_idx, -1))
        if not chain_ok:
            dropped_donors[donor_idx] = f"missing_{motion_source}_motion_chain"
            continue

        # Base fetch for background (thing=0) strictly through SHARED fetch_frame_place at moment=0.0
        bg_res = fetch_frame_place(
            donor_idx,
            anchor_frame_idx=cur_idx,
            moment=0.0,
            thing=FRAME_FETCH_THING_BG,
            place=None,
            eff_source=None,
            cuts=cuts_map,
            fwd_motion=fwd_by_thing[FRAME_FETCH_THING_BG],
            bwd_motion=bwd_by_thing[FRAME_FETCH_THING_BG],
            thing_labels=None,
            grid=grid,
            device=device,
            part_pixel=part_pixel,
            fetch_picture=True,
            anchor_xy_half=anchor_xy_half,
            target_frame_yu=(donor_clean_y, donor_clean_uv),
            target_cut=cuts_map[donor_idx],
        )
        per_thing_calls = 1
        total_fetch_calls += 1

        assert bg_res.luma is not None and bg_res.chroma is not None
        out_luma = bg_res.luma[:H4, :W4].clone()
        out_chroma = bg_res.chroma[:, :H, :W].clone()
        out_vis = bg_res.visibility[:H4, :W4].clone()
        out_trust = bg_res.trust[:H4, :W4].clone()
        out_px4 = bg_res.position_x4[:H4, :W4].clone()
        out_py4 = bg_res.position_y4[:H4, :W4].clone()

        # Align each foreground thing (>0) along its own motion chain & composite strictly on cur_things == tid
        if same_thing_only and cur_things4 is not None and cur_things_h is not None:
            # Pixels belonging to foreground in cur_idx must NOT borrow background fetch results
            fg_any4 = cur_things4 != FRAME_FETCH_THING_BG
            out_vis = torch.where(
                fg_any4,
                torch.full_like(out_vis, int(FrameFetchVisibility.HIDDEN)),
                out_vis,
            )
            out_trust = torch.where(fg_any4, torch.zeros_like(out_trust), out_trust)

            for tid in unique_things:
                if tid == FRAME_FETCH_THING_BG:
                    continue
                t_res = fetch_frame_place(
                    donor_idx,
                    anchor_frame_idx=cur_idx,
                    moment=0.0,
                    thing=tid,
                    place=None,
                    eff_source=None,
                    cuts=cuts_map,
                    fwd_motion=fwd_by_thing[tid],
                    bwd_motion=bwd_by_thing[tid],
                    thing_labels=labels_map,
                    grid=grid,
                    device=device,
                    part_pixel=part_pixel,
                    fetch_picture=True,
                    anchor_xy_half=anchor_xy_half,
                    target_frame_yu=(donor_clean_y, donor_clean_uv),
                    target_cut=cuts_map[donor_idx],
                )
                per_thing_calls += 1
                total_fetch_calls += 1
                assert t_res.luma is not None and t_res.chroma is not None

                m4 = cur_things4 == tid
                mh = cur_things_h == tid
                out_luma = torch.where(m4, t_res.luma[:H4, :W4], out_luma)
                out_chroma = torch.where(mh[None], t_res.chroma[:, :H, :W], out_chroma)
                out_vis = torch.where(m4, t_res.visibility[:H4, :W4], out_vis)
                out_trust = torch.where(m4, t_res.trust[:H4, :W4], out_trust)
                out_px4 = torch.where(m4, t_res.position_x4[:H4, :W4], out_px4)
                out_py4 = torch.where(m4, t_res.position_y4[:H4, :W4], out_py4)

        visible_mask = out_vis == int(FrameFetchVisibility.VISIBLE)
        # MUST-FIX #1: When same_thing_only is active with thing labels, evaluate background FB error
        # strictly on background pixels (`cur_things4 == FRAME_FETCH_THING_BG`) so foreground pixels
        # are NEVER evaluated with background motion before taking the per-cell max across things!
        bg_vis_mask = (
            visible_mask & (cur_things4 == FRAME_FETCH_THING_BG)
            if (same_thing_only and cur_things4 is not None)
            else visible_mask
        )
        fb_err_cells = _compute_chained_fb_error_cells(
            cur_idx=cur_idx,
            donor_idx=donor_idx,
            pos_x4=out_px4,
            pos_y4=out_py4,
            visible_mask=bg_vis_mask,
            fwd_map=fwd_by_thing[FRAME_FETCH_THING_BG],
            bwd_map=bwd_by_thing[FRAME_FETCH_THING_BG],
            grid=grid,
            cells_h=cells_h,
            cells_w=cells_w,
        )
        # If per-thing foregrounds exist, compute their exact chained FB error inside their own pixels
        if same_thing_only and cur_things4 is not None:
            for tid in unique_things:
                if tid == FRAME_FETCH_THING_BG:
                    continue
                m4 = (cur_things4 == tid) & visible_mask
                if not bool(m4.any()):
                    continue
                fb_t = _compute_chained_fb_error_cells(
                    cur_idx=cur_idx,
                    donor_idx=donor_idx,
                    pos_x4=out_px4,
                    pos_y4=out_py4,
                    visible_mask=m4,
                    fwd_map=fwd_by_thing[tid],
                    bwd_map=bwd_by_thing[tid],
                    grid=grid,
                    cells_h=cells_h,
                    cells_w=cells_w,
                )
                # Combine cell FB error conservatively across things occupying the same 16x16 cell
                has_t = fb_t >= 0.0
                fb_err_cells = torch.where(
                    has_t,
                    torch.where(fb_err_cells >= 0.0, torch.maximum(fb_err_cells, fb_t), fb_t),
                    fb_err_cells,
                )

        # BH5-3: Per-thing multi-hop uncertainty chaining when same_thing_only + cur_things4 are active
        if same_thing_only and cur_things4 is not None:
            pad_h_u = cells_h * CELL_PX - H4
            pad_w_u = cells_w * CELL_PX - W4
            has_any_u = torch.zeros((cells_h, cells_w), dtype=torch.bool, device=device)
            acc_unk_u = torch.zeros((cells_h, cells_w), dtype=torch.bool, device=device)
            acc_unc_u = torch.zeros((cells_h, cells_w), dtype=torch.float32, device=device)
            for tid in unique_things:
                mask_t = (cur_things4 == tid).float()
                if pad_h_u > 0 or pad_w_u > 0:
                    mask_t = Fn.pad(mask_t[None, None], (0, pad_w_u, 0, pad_h_u), value=0.0)[0, 0]
                present_t = Fn.max_pool2d(mask_t[None, None], CELL_PX, stride=CELL_PX)[0, 0] > 0.5
                if not bool(present_t.any()):
                    continue
                unc_t = _chain_uncertainty_cells(
                    source=source,
                    cur_idx=cur_idx,
                    donor_idx=donor_idx,
                    motion_source=motion_source,
                    cells_h=cells_h,
                    cells_w=cells_w,
                    device=device,
                    fwd_map=fwd_by_thing[tid],
                    bwd_map=bwd_by_thing[tid],
                    h_half=H,
                    w_half=W,
                    h4=H4,
                    w4=W4,
                    thing=tid,
                )
                t_unk = (~torch.isfinite(unc_t)) | (unc_t < 0.0)
                t_val = torch.where(t_unk, torch.zeros_like(unc_t), unc_t)
                acc_unk_u = torch.where(present_t, acc_unk_u | t_unk, acc_unk_u)
                acc_unc_u = torch.where(
                    present_t,
                    torch.where(has_any_u, torch.maximum(acc_unc_u, t_val), t_val),
                    acc_unc_u,
                )
                has_any_u = has_any_u | present_t
            empty_fill = 0.0 if motion_source == "exact" else -1.0
            unc_cells = torch.where(
                ~has_any_u,
                torch.full_like(acc_unc_u, empty_fill),
                torch.where(acc_unk_u, torch.full_like(acc_unc_u, -1.0), acc_unc_u),
            )
        else:
            unc_cells = _chain_uncertainty_cells(
                source=source,
                cur_idx=cur_idx,
                donor_idx=donor_idx,
                motion_source=motion_source,
                cells_h=cells_h,
                cells_w=cells_w,
                device=device,
                fwd_map=fwd_by_thing[FRAME_FETCH_THING_BG],
                bwd_map=bwd_by_thing[FRAME_FETCH_THING_BG],
                h_half=H,
                w_half=W,
                h4=H4,
                w4=W4,
                thing=FRAME_FETCH_THING_BG,
            )

        aligned_views.append(
            AlignedDonorView(
                donor_idx=int(donor_idx),
                span=int(cur_idx - donor_idx),
                luma_clean=out_luma,
                chroma_clean=out_chroma if has_presep_donor_uv else None,
                visibility=out_vis,
                trust=out_trust,
                position_x4=out_px4,
                position_y4=out_py4,
                visible_mask=visible_mask,
                uncertainty_px=unc_cells,
                fb_error_px=fb_err_cells,
                motion_source_used=motion_source,
                per_thing_fetch_calls=per_thing_calls,
                motion_source_actual=motion_source_actual,
                donor_kind=str(t1_out.donor_kinds.get(int(donor_idx), "neighbour")),
            )
        )

    return T2AlignOutput(
        cur_idx=cur_idx,
        motion_source=motion_source,
        part_pixel=part_pixel,
        same_thing_only=same_thing_only,
        donors=tuple(aligned_views),
        dropped_donors=dropped_donors,
        total_fetch_calls=total_fetch_calls,
        motion_source_actual=motion_source_actual,
        diagnostics={
            "moment": 0.0,
            "unique_things": unique_things,
            "chroma_clean_fallback_donors": chroma_clean_fallback_count,
            "thing_motion_fallback_count": len(thing_motion_fallbacks),
            "thing_motion_fallbacks": thing_motion_fallbacks,
            "thing_missing_hop_count": len(thing_missing_hops),
            "thing_missing_hops": thing_missing_hops,
            "motion_source_requested": motion_source,
            "motion_source_actual": motion_source_actual,
        },
    )
