"""station2_motion_in.py: Station 2 — Motion in.

Fixed invariants:
  - Unified loader consuming the generic FrameSource protocol (works identically for all source kinds
    with zero clip names, place IDs, or hardcoded sizes).
  - Our matcher both ways, camera motion fit (NEW camera when available, stand-in wall.Pair fallback
    recorded explicitly in camera_status), and matcher trust maps.

Switches owned by Station 2 (and ONLY Station 2):
  - `motion_source`: "raw" | "repaired" (via soft\\repair\\frozen_M + plug.px)
  - `opt4_unsure_no_vote`: bool (unsure matcher cells have zero vote, via opt4_unsure.py)
  - `opt4_scale`: float (monotonic +-30% sensitivity scale)
  - `opt4_hold`: bool (separate Rule-2 fallback switch)
"""
from __future__ import annotations

from typing import Any, Dict, Optional, Tuple
import torch

from contracts import MotionInOutput, RepairedFrameMotion, TimeOutput
import ops


def _resolve_wall_for_frame(
    eff_source: Any,
    frame_i: int,
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
    pair_wall_cache: Dict[int, Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor], str]],
    hc: int,
    wc: int,
    device: torch.device,
) -> Tuple[Optional[torch.Tensor], Optional[torch.Tensor], str]:
    """Resolve camera/wall cell motion (wa_cell, wb_cell) for effective frame `frame_i`.

    Exact frozen_L12 own_plain.py:walls(V, i) priority:
      1. Stored NEW camera for pairs (i, i-1) when available.
      2. Stand-in wall.Pair(raw) camera fit when stored camera is absent.
      3. Explicitly recorded in status (never silent).
    """
    cam_fwd: Optional[torch.Tensor] = None
    cam_bwd: Optional[torch.Tensor] = None
    c_next = eff_source.camera_pair(frame_i, hc, wc, device)
    if c_next is not None and c_next[0] is not None:
        cam_fwd = c_next[0].to(device)
    c_prev = eff_source.camera_pair(frame_i - 1, hc, wc, device)
    if c_prev is not None and c_prev[1] is not None:
        cam_bwd = c_prev[1].to(device)
    if cam_fwd is not None or cam_bwd is not None:
        return cam_fwd, cam_bwd, "stored_cam"

    def _fit_pair(p_idx: int) -> Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor]]:
        if p_idx not in pair_wall_cache:
            raw_fg = raw_pairs.get(p_idx)
            if raw_fg is None:
                raw_fg = eff_source.raw_motion(p_idx, opt4_unsure_no_vote=False)
                if raw_fg is not None:
                    raw_fg = (raw_fg[0].to(device), raw_fg[1].to(device))
            if raw_fg is not None:
                ok, f_w, g_w = ops.fit_wall_pair(raw_fg)
                pair_wall_cache[p_idx] = (ok, f_w, g_w, "wall_pair_fit" if ok else "fit_failed")
            else:
                pair_wall_cache[p_idx] = (False, None, None, "no_raw")
        ok, f_w, g_w, _ = pair_wall_cache[p_idx]
        return ok, f_w, g_w

    ok_n, fn_w, _ = _fit_pair(frame_i)
    ok_p, _, gp_w = _fit_pair(frame_i - 1)
    wa = fn_w if ok_n else None
    wb = gp_w if ok_p else None
    status = "wall_pair_fit" if (wa is not None or wb is not None) else "none"
    return wa, wb, status


def _build_finished_cpu_owner_dict(
    eff_source: Any,
    frame_i: int,
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
    walls: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]],
    H: int,
    W: int,
) -> Dict[str, Any]:
    """Return finished CPU owner-map dict matching maps/v5 (stored map or full order+again+finish)."""
    stored_om = eff_source.stored_owner_map(frame_i, opt4_active=False)
    if stored_om is not None:
        om_cpu = {k: (v.float().cpu() if torch.is_tensor(v) else v) for k, v in stored_om.items()}
        if getattr(eff_source, "mirrored", False):
            om_cpu["va"], om_cpu["vb"] = om_cpu["vb"], om_cpu["va"]
            om_cpu["wa"], om_cpu["wb"] = om_cpu.get("wb"), om_cpu.get("wa")
            om_cpu["ej"], om_cpu["ek"] = om_cpu["ek"], om_cpu["ej"]
        return om_cpu

    cpu_dev = torch.device("cpu")
    cpu_grid = ops.get_grid(H, W, cpu_dev)
    frame_cache: Dict[int, ops.OwnerData] = {}

    def _get_raw_cpu(p_idx: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        rp = raw_pairs.get(p_idx)
        if rp is None and eff_source.lo <= p_idx and p_idx + 1 <= eff_source.hi:
            rp = eff_source.raw_motion(p_idx, opt4_unsure_no_vote=False)
        return None if rp is None else (rp[0].cpu(), rp[1].cpu())

    def _frame_cpu(idx: int) -> Optional[ops.OwnerData]:
        if idx < eff_source.lo or idx > eff_source.hi:
            return None
        if idx not in frame_cache:
            f_i = eff_source.frame(idx)
            f_n = eff_source.frame(idx + 1) if idx + 1 <= eff_source.hi else None
            f_p = eff_source.frame(idx - 1) if idx - 1 >= eff_source.lo else None
            if idx in walls:
                w_pair = walls[idx]
            else:
                wa_t, wb_t, _ = _resolve_wall_for_frame(
                    eff_source, idx, raw_pairs, {}, cpu_grid.HC, cpu_grid.WC, cpu_dev
                )
                w_pair = (wa_t, wb_t)
            w_c = (
                None
                if w_pair is None
                else (
                    None if w_pair[0] is None else w_pair[0].cpu(),
                    None if w_pair[1] is None else w_pair[1].cpu(),
                )
            )
            frame_cache[idx] = ops.build_owner_frame(
                idx,
                f_i[2].cpu(),
                f_i[0].cpu(),
                None if f_n is None else f_n[2].cpu(),
                None if f_n is None else f_n[0].cpu(),
                None if f_p is None else f_p[2].cpu(),
                None if f_p is None else f_p[0].cpu(),
                _get_raw_cpu(idx),
                _get_raw_cpu(idx - 1),
                w_c,
                cpu_grid,
            )
        return frame_cache[idx]

    do_o = ops.OWN_PLAIN_D0
    P_om = _frame_cpu(frame_i)
    assert P_om is not None, f"Cannot build CPU owner map for frame {frame_i}"
    nb = lambda idx: (_frame_cpu(idx), _frame_cpu(idx + 1), _frame_cpu(idx - 1))
    ops.owner_order(*nb(frame_i), cpu_grid)
    for _ in range(do_o["again"]):
        ops.owner_again(P_om, _frame_cpu(frame_i + 1), _frame_cpu(frame_i - 1), cpu_grid)
        ops.owner_order(*nb(frame_i), cpu_grid)
    if do_o["carry"]:
        for idx_nb in (frame_i - 1, frame_i + 1):
            q = _frame_cpu(idx_nb)
            if q is not None and not hasattr(q, "na"):
                ops.owner_order(*nb(idx_nb), cpu_grid)
        ops.owner_finish(P_om, cpu_grid, ((_frame_cpu(frame_i + 1), 1), (_frame_cpu(frame_i - 1), -1)))

    return dict(
        va=P_om.va.float(),
        vb=P_om.vb.float(),
        trust=P_om.trust.float(),
        wa=P_om.wa,
        wb=P_om.wb,
        ej=P_om.ej.float(),
        ek=P_om.ek.float(),
        s=float(P_om.s),
    )


def _load_or_compute_repaired_for_frame(
    eff_source: Any,
    frame_i: int,
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]],
    walls: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]],
    grid: ops.Grid,
    device: torch.device,
) -> Tuple[Optional[RepairedFrameMotion], str]:
    """Load precomputed frozen_M repaired motion (via plug.px) or compute missing side(s) via rep_M."""
    import ext_modules

    plug_mod = ext_modules.load_frozen_m_plug()
    H, W = grid.H, grid.W
    nx = raw_pairs.get(frame_i)
    pv = raw_pairs.get(frame_i - 1)
    nx_cpu = None if nx is None else (nx[0].cpu(), nx[1].cpu())
    pv_cpu = None if pv is None else (pv[0].cpu(), pv[1].cpu())

    def _unpack_unknown_masks(
        mark_t: torch.Tensor,
        tl_t: torch.Tensor,
        T_dev: torch.Tensor,
    ) -> Tuple[torch.Tensor, torch.Tensor]:
        """Return (un_scene, un_mark_all) half-res bool masks from repaired (mark, TL, T)."""
        un_scene_m = ops.u4((mark_t[0] == 0).to(device)) & (T_dev == 0)
        un_all_m = un_scene_m.clone()
        n_layers = min(int(mark_t.shape[0]), int(tl_t.shape[0]))
        for l_idx in range(n_layers):
            mk_l = mark_t[l_idx].to(device).long()
            tl_l = tl_t[l_idx].to(device).long()
            un_all_m |= ops.u4((mk_l == 0) & (tl_l >= 0)) & (T_dev == ops.u4(tl_l))
        return un_scene_m, un_all_m

    def _compute_rep_side(
        rep_mod: Any,
        om_cpu: Dict[str, Any],
        T_cpu: torch.Tensor,
        side: str,
        T_dev: torch.Tensor,
    ) -> Tuple[Optional[Tuple[torch.Tensor, torch.Tensor]], Optional[torch.Tensor], Optional[torch.Tensor]]:
        I_c = eff_source.frame(frame_i)[2].cpu()
        J_c = eff_source.frame(frame_i + 1)[2].cpu() if frame_i + 1 <= eff_source.hi else None
        K_c = eff_source.frame(frame_i - 1)[2].cpu() if frame_i - 1 >= eff_source.lo else None
        if side == "a" and nx_cpu is not None and J_c is not None:
            Sa = rep_mod.repair(
                nx_cpu[0],
                nx_cpu[1],
                pv_cpu[1] if pv_cpu is not None else None,
                I_c,
                J_c,
                K_c,
                om_cpu,
                "a",
                {},
                T_cpu,
            )
            un_sc, un_all = _unpack_unknown_masks(Sa.mark, Sa.TL, T_dev)
            return (
                plug_mod.px(Sa.v.to(device).float(), Sa.TL.to(device).long(), T_dev),
                un_sc,
                un_all,
            )
        if side == "b" and pv_cpu is not None and K_c is not None:
            Sb = rep_mod.repair(
                pv_cpu[1],
                pv_cpu[0],
                nx_cpu[0] if nx_cpu is not None else None,
                I_c,
                K_c,
                J_c,
                om_cpu,
                "b",
                {},
                T_cpu,
            )
            un_sc, un_all = _unpack_unknown_masks(Sb.mark, Sb.TL, T_dev)
            return (
                plug_mod.px(Sb.v.to(device).float(), Sb.TL.to(device).long(), T_dev),
                un_sc,
                un_all,
            )
        return None, None, None

    # 1. Try precomputed frozen_M disk tensors (fast path, exact parity with soft\repair\frozen_M\L12)
    T_stored = eff_source.stored_thing_labels(frame_i)
    if T_stored is not None:
        T_cpu = T_stored.cpu().long()
        T = T_cpu.to(device)
        if getattr(eff_source, "mirrored", False):
            z_a = eff_source.stored_repaired_motion(frame_i)
            z_b = eff_source.stored_repaired_motion(frame_i - 1)
            key_a, key_b = "b", "a"
        else:
            z_a = eff_source.stored_repaired_motion(frame_i)
            z_b = eff_source.stored_repaired_motion(frame_i - 1)
            key_a, key_b = "a", "b"

        if z_a is not None or z_b is not None:
            def _unpack(z: Optional[Dict[str, Any]], side_key: str):
                if z is None:
                    return None
                v = z[f"{side_key}_v"].to(device).float()
                tl = z[f"{side_key}_thing"].to(device).long()
                return plug_mod.px(v, tl, T)

            res_a = _unpack(z_a, key_a)
            res_b = _unpack(z_b, key_b)
            un = torch.zeros(H, W, dtype=torch.bool, device=device)
            un_mark = torch.zeros(H, W, dtype=torch.bool, device=device)
            for z, sk in ((z_a, key_a), (z_b, key_b)):
                if z is not None:
                    un_sc_z, un_all_z = _unpack_unknown_masks(z[f"{sk}_mark"], z[f"{sk}_thing"], T)
                    un |= un_sc_z
                    un_mark |= un_all_z

            status_parts = ["disk_frozen_M"]
            # Never silently leave one side None when raw motion exists: compute missing side via rep_M loudly!
            need_a = (res_a is None) and (nx_cpu is not None) and (frame_i + 1 <= eff_source.hi)
            need_b = (res_b is None) and (pv_cpu is not None) and (frame_i - 1 >= eff_source.lo)
            if need_a or need_b:
                rep_mod = ext_modules.load_frozen_m_rep(H, W)
                om_cpu = _build_finished_cpu_owner_dict(eff_source, frame_i, raw_pairs, walls, H, W)
                if need_a:
                    res_a, un_a, un_ma = _compute_rep_side(rep_mod, om_cpu, T_cpu, "a", T)
                    if un_a is not None:
                        un |= un_a
                    if un_ma is not None:
                        un_mark |= un_ma
                    status_parts.append("computed_rep_M_side_a")
                if need_b:
                    res_b, un_b, un_mb = _compute_rep_side(rep_mod, om_cpu, T_cpu, "b", T)
                    if un_b is not None:
                        un |= un_b
                    if un_mb is not None:
                        un_mark |= un_mb
                    status_parts.append("computed_rep_M_side_b")
            if res_a is None:
                status_parts.append("no_raw_side_a")
            if res_b is None:
                status_parts.append("no_raw_side_b")

            # Diagnostic-only (0.0 ULP effect on tensors): surface disk thing-ID cross-wiring loudly
            # whenever matched foreground coverage falls below 0.90 (valid pairs match at 1.000).
            fg_t_mask = T > 0
            fg_t_cnt = int(fg_t_mask.sum().item())
            if fg_t_cnt > 0:
                for s_lbl, z_orig, res_side in (("a", z_a, res_a), ("b", z_b, res_b)):
                    if z_orig is not None and res_side is not None:
                        fg_cov = float((res_side[1] & fg_t_mask).sum().item()) / float(fg_t_cnt)
                        if fg_cov < 0.9:
                            status_parts.append(f"fg_id_mismatch_{s_lbl}={fg_cov:.3f}")

            src_tag = "+".join(status_parts)
            return (
                RepairedFrameMotion(
                    a=res_a,
                    b=res_b,
                    thing_map=T,
                    un_scene=un,
                    source=src_tag,
                    un_mark=un_mark,
                ),
                src_tag,
            )

    # 2. On-the-fly fallback using frozen_M/rep_M.py on CPU (for pairs/places/synthetic without disk .pt)
    if nx_cpu is None and pv_cpu is None:
        return None, "unavailable_no_raw"

    rep_mod = ext_modules.load_frozen_m_rep(H, W)
    om_cpu = _build_finished_cpu_owner_dict(eff_source, frame_i, raw_pairs, walls, H, W)
    own_arg = [
        (nx_cpu[0], ops.field_seen(nx_cpu[0], nx_cpu[1])) if nx_cpu is not None else (None, None),
        (pv_cpu[1], ops.field_seen(pv_cpu[1], pv_cpu[0])) if pv_cpu is not None else (None, None),
    ]
    T_cpu = rep_mod.things(om_cpu, rep_mod.P0, own_arg).long()
    T = T_cpu.to(device)

    un = torch.zeros(H, W, dtype=torch.bool, device=device)
    un_mark = torch.zeros(H, W, dtype=torch.bool, device=device)
    res_a, un_a, un_ma = _compute_rep_side(rep_mod, om_cpu, T_cpu, "a", T)
    if un_a is not None:
        un |= un_a
    if un_ma is not None:
        un_mark |= un_ma
    res_b, un_b, un_mb = _compute_rep_side(rep_mod, om_cpu, T_cpu, "b", T)
    if un_b is not None:
        un |= un_b
    if un_mb is not None:
        un_mark |= un_mb

    st_tag = "computed_rep_M"
    if res_a is None:
        st_tag += "+no_raw_side_a"
    if res_b is None:
        st_tag += "+no_raw_side_b"

    return (
        RepairedFrameMotion(
            a=res_a,
            b=res_b,
            thing_map=T,
            un_scene=un,
            source=st_tag,
            un_mark=un_mark,
        ),
        st_tag,
    )


def run_station2_motion_in(
    eff_source: Any,
    time_out: TimeOutput,
    switches: Dict[str, Any],
    device: torch.device,
) -> MotionInOutput:
    """Station 2: load raw matcher fields, trust, camera/wall motion, and optional repaired fields."""
    motion_source = str(switches.get("motion_source", "raw"))
    opt4_active = bool(switches.get("opt4_unsure_no_vote", False))
    opt4_scale = float(switches.get("opt4_scale", 1.0))
    opt4_hold = bool(switches.get("opt4_hold", False))

    k = time_out.pair_k
    Y_ref, _, I_ref = eff_source.frame(k)
    H, W = I_ref.shape[-2:]
    grid = ops.get_grid(H, W, device)

    # Stencil + outer pre-cut pairs needed across [k-3 .. k+3] so every frame Station 3 may cut
    # ([k-2 .. k+3] clipped to [eff_source.lo, eff_source.hi]) has both forward and backward pairs.
    pair_indices = [p for p in range(k - 3, k + 4) if eff_source.lo <= p and p + 1 <= eff_source.hi]
    raw_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}
    trust_pairs: Dict[int, Tuple[torch.Tensor, torch.Tensor]] = {}

    for p_idx in pair_indices:
        r = eff_source.raw_motion(p_idx, opt4_unsure_no_vote=opt4_active)
        if r is not None:
            raw_pairs[p_idx] = (r[0].to(device), r[1].to(device))
        tr = eff_source.matcher_trust(p_idx)
        if tr is not None:
            trust_pairs[p_idx] = (tr[0].to(device), tr[1].to(device))

    # Camera / wall motion for EVERY frame Station 3 may cut: stencil [k-1..k+2] PLUS outer _get_pre frames (k-2, k+3).
    wall_frame_indices = tuple(
        sorted(set(time_out.stencil_indices) | {fi for fi in range(k - 2, k + 4) if eff_source.lo <= fi <= eff_source.hi})
    )
    walls: Dict[int, Tuple[Optional[torch.Tensor], Optional[torch.Tensor]]] = {}
    camera_status: Dict[int, str] = {}
    pair_wall_cache: Dict[int, Tuple[bool, Optional[torch.Tensor], Optional[torch.Tensor], str]] = {}
    for fi in wall_frame_indices:
        wa, wb, st = _resolve_wall_for_frame(
            eff_source, fi, raw_pairs, pair_wall_cache, grid.HC, grid.WC, device
        )
        walls[fi] = (wa, wb)
        camera_status[fi] = st

    repaired_map: Optional[Dict[int, RepairedFrameMotion]] = None
    repaired_status = "raw_only"
    if motion_source == "repaired":
        repaired_map = {}
        statuses = []
        # Populate repaired motion across all stencil frames (matching frozen_M/L12 Cut.__init__ + round-0 rest())
        for fi in time_out.stencil_indices:
            if eff_source.lo <= fi <= eff_source.hi:
                rm, rst = _load_or_compute_repaired_for_frame(eff_source, fi, raw_pairs, walls, grid, device)
                if rm is not None:
                    repaired_map[fi] = rm
                statuses.append(f"{fi}:{rst}")
        repaired_status = ",".join(statuses) if statuses else "repaired_empty"

    return MotionInOutput(
        motion_source=motion_source,
        opt4_active=opt4_active,
        opt4_scale=opt4_scale,
        opt4_hold=opt4_hold,
        raw_pairs=raw_pairs,
        trust_pairs=trust_pairs,
        walls=walls,
        camera_status=camera_status,
        repaired=repaired_map,
        repaired_status=repaired_status,
    )
