"""station7_limits_checks.py: Station 7 — Picture limits and checks.

Fixed invariants:
  - Enforces picture borders and black bars (nothing taken from a bar, nothing drawn into a bar).
  - Self-checks operate strictly read-only as diagnostic marks (0.0 ULP picture change).

Switches owned by Station 7 (and ONLY Station 7):
  - `opt2_black_bar`: bool (scene-wide stationary bar detection, clamping, and still-bar lock via opt2_bar.py)
  - `opt2_scale`: float (monotonic +-30% sensitivity scale for opt2_black_bar)
  - `opt1_check_marks`: bool (four read-only diagnostic checks a/b/c/d via opt1_checks.py)
  - `opt1_scale`: float (monotonic +-30% sensitivity scale for opt1_check_marks)
  - `fallback`: bool (PLANNED — last-resort post-decision unsure fallback, OFF by default; never in BEST or rule comparisons)
"""
from __future__ import annotations

from typing import Any, Dict, Optional, Tuple
import torch

from contracts import (
    BackgroundOutput,
    DrawingOutput,
    FinalOutput,
    FrameCutState,
    MotionInOutput,
    ThingMotionOutput,
    ThingsOrderOutput,
    TimeOutput,
)
import ops

# Derived upstream contract constants (zero invented magic numbers):
# - Exact midpoint of binary {0, 1} block-matcher trust map (own / own_film / opt4_unsure).
MATCHER_TRUST_MID: float = 0.5
# - Upstream front/behind pairwise order decision margin (own_plain.D0["lev"] = 0.3).
ORDER_DECIDED_LEV: float = float(ops.OWN_PLAIN_D0["lev"])

UNIFIED_DOUBT_PARTS: Tuple[str, ...] = (
    "unseen",
    "bg_un",
    "fg_unk",
    "matcher_trust_low",
    "odd_frame_disagree",
    "undecided_order",
    "repaired_unknown",
    "opt4_unconf",
    "hook_unsure",
    "opt3_water_unsure",
)

OTHER_DOUBT_PARTS: Tuple[str, ...] = (
    "bg_un",
    "fg_unk",
    "opt4_unconf",
    "hook_unsure",
    "opt3_water_unsure",
)


def compute_matcher_trust_low_mask4(
    eff_source: Any,
    pair_k: int,
    trust_pairs: Optional[Dict[int, Tuple[torch.Tensor, torch.Tensor]]],
    fr: torch.Tensor,
    idx: torch.Tensor,
    H4: int,
    W4: int,
    valid_mask4: torch.Tensor,
    device: torch.device,
) -> torch.Tensor:
    """Return 4K bool mask where drawn source pixels came from a matcher cell with trust < 0.5.

    Shared identically across ALL presets (F, L12, BEST, etc.) using the exact same source
    frame slot mapping `{0: k (tf), 1: k+1 (tg), 2: k-1 (tf), 3: k+2 (tg)}`.
    """
    out = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    if not bool(valid_mask4.any()):
        return out

    idx_flat = idx.clamp(0, H4 * W4 - 1).reshape(-1)
    tp = trust_pairs if trust_pairs is not None else {}

    def _get_pair_trust(p_idx: int) -> Optional[Tuple[torch.Tensor, torch.Tensor]]:
        if p_idx in tp:
            return tp[p_idx]
        if eff_source is not None and hasattr(eff_source, "matcher_trust"):
            return eff_source.matcher_trust(p_idx)
        return None

    # Slot -> (pair_idx, side_idx: 0=forward on p_idx, 1=backward on p_idx+1)
    slot_specs = (
        (0, pair_k, 0),
        (1, pair_k, 1),
        (2, pair_k - 1, 0),
        (3, pair_k + 1, 1),
    )
    pair_cache: Dict[int, Optional[Tuple[torch.Tensor, torch.Tensor]]] = {}
    for slot, p_idx, side in slot_specs:
        slot_mask = valid_mask4 & (fr == slot)
        if not bool(slot_mask.any()):
            continue
        if p_idx not in pair_cache:
            pair_cache[p_idx] = _get_pair_trust(p_idx)
        tr_pair = pair_cache[p_idx]
        if tr_pair is None or tr_pair[side] is None:
            continue
        tr_cell = tr_pair[side].to(device).float()
        low_cell = tr_cell < MATCHER_TRUST_MID
        if not bool(low_cell.any()):
            continue
        low4 = ops.u2(ops.u4(low_cell))[:H4, :W4]
        if low4.shape != (H4, W4):
            low4 = torch.nn.functional.interpolate(
                low_cell[None, None].float(), size=(H4, W4), mode="nearest"
            )[0, 0] > 0.5
        out |= slot_mask & low4.reshape(-1)[idx_flat].reshape(H4, W4)
    return out


def compute_owner_undecided_order_half(
    cut_obj: FrameCutState,
    grid: ops.Grid,
    device: torch.device,
) -> torch.Tensor:
    """Return half-res bool mask of pixels whose front/behind order is undecided (|order| < LEV=0.3).

    Checks:
      1. Thing-vs-scene order confidence `|P.q| < 0.3` on foreground pixels (`cut.fg`).
      2. Pairwise order `|owner_rel(P, q, va, va_nb)| < 0.3` at motion boundaries where two
         distinct motions meet in `P.va` and both are represented in `P.a`.
    """
    H, W = grid.H, grid.W
    undecided = torch.zeros((H, W), dtype=torch.bool, device=device)
    P = cut_obj.owner_map
    if P is None:
        return undecided

    # 1. Conflicted thing-vs-scene order on foreground
    if getattr(P, "q", None) is not None:
        q_h = ops.u4(P.q.to(device).float())[:H, :W]
        undecided |= cut_obj.fg.to(device).bool() & (q_h.abs() < ORDER_DECIDED_LEV)

    # 2. Pairwise undecided order where two distinct motions meet across a 1-px boundary
    if getattr(P, "va", None) is not None and getattr(P, "D", None) is not None and getattr(P, "a", None) is not None:
        va = P.va.to(device).float()
        boundary = torch.zeros((H, W), dtype=torch.bool, device=device)
        nb_va = torch.zeros_like(va)
        for j, i in ops.N8:
            sh_v = ops.shift(va, j, i)
            diff_m = (~ops.like(sh_v, va)) & (~boundary)
            if bool(diff_m.any()):
                nb_va = torch.where(diff_m[None], sh_v, nb_va)
                boundary |= diff_m
        if bool(boundary.any()):
            q_idx = torch.nonzero(boundary.reshape(-1), as_tuple=False)[:, 0]
            v1 = va.reshape(2, -1)[:, q_idx]
            v2 = nb_va.reshape(2, -1)[:, q_idx]
            rel_vals = ops.owner_rel(P, q_idx, v1, v2, grid)
            undec_b = torch.isfinite(rel_vals) & (rel_vals.abs() < ORDER_DECIDED_LEV)
            if bool(undec_b.any()):
                flat_u = undecided.reshape(-1)
                flat_u[q_idx[undec_b]] = True
    return undecided


def compute_unified_fallback_doubt(
    *,
    H4: int,
    W4: int,
    bar4_eff: torch.Tensor,
    device: torch.device,
    unseen4: Optional[torch.Tensor] = None,
    bg_un4: Optional[torch.Tensor] = None,
    fg_unk4: Optional[torch.Tensor] = None,
    matcher_trust_low4: Optional[torch.Tensor] = None,
    odd_frame_disagree4: Optional[torch.Tensor] = None,
    undecided_order4: Optional[torch.Tensor] = None,
    repaired_unknown4: Optional[torch.Tensor] = None,
    opt4_unconf4: Optional[torch.Tensor] = None,
    hook_unsure4: Optional[torch.Tensor] = None,
    water_unsure4: Optional[torch.Tensor] = None,
) -> Tuple[torch.Tensor, float, Dict[str, float], Dict[str, torch.Tensor]]:
    """ONE unified `would_need_fallback_pct` definition shared across ALL presets (F, L12, BEST, options).

    Excludes black bars (`bar4_eff`) strictly from BOTH numerator and denominator for the union AND every part.
    Returns `(unsure_mask4, pct_total, breakdown_dict, parts4_dict)`.
    """
    active4 = ~bar4_eff.to(device).bool()
    zero4 = torch.zeros((H4, W4), dtype=torch.bool, device=device)

    def _norm(m: Optional[torch.Tensor]) -> torch.Tensor:
        if m is None:
            return zero4
        return m.to(device).bool() & active4

    parts4: Dict[str, torch.Tensor] = {
        "unseen": _norm(unseen4),
        "bg_un": _norm(bg_un4),
        "fg_unk": _norm(fg_unk4),
        "matcher_trust_low": _norm(matcher_trust_low4),
        "odd_frame_disagree": _norm(odd_frame_disagree4),
        "undecided_order": _norm(undecided_order4),
        "repaired_unknown": _norm(repaired_unknown4),
        "opt4_unconf": _norm(opt4_unconf4),
        "hook_unsure": _norm(hook_unsure4),
        "opt3_water_unsure": _norm(water_unsure4),
    }

    unsure_mask4 = zero4.clone()
    for m in parts4.values():
        unsure_mask4 |= m
    unsure_mask4 &= active4

    denom = max(float(active4.float().sum()), 1.0)
    rate = lambda m: round(100.0 * float(m.float().sum()) / denom, 4)
    pct_total = rate(unsure_mask4)
    breakdown: Dict[str, float] = {f"{name}_pct": rate(parts4[name]) for name in UNIFIED_DOUBT_PARTS}
    return unsure_mask4, pct_total, breakdown, parts4


def _collect_hook_masks4(
    hook_diags: Dict[str, Any],
    H4: int,
    W4: int,
    device: torch.device,
) -> Tuple[torch.Tensor, torch.Tensor]:
    """Extract (hook_unsure4, hook_undecided_order4) from Station 3 / Station 4 hook diagnostics."""
    hook_unsure = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    hook_order = torch.zeros((H4, W4), dtype=torch.bool, device=device)

    def _to_4k(t: Any, *, strict: bool = False) -> Optional[torch.Tensor]:
        if not torch.is_tensor(t):
            return None
        b = t.to(device).bool()
        if b.shape == (H4, W4):
            return b
        if b.shape == ((H4 + 1) // 2, (W4 + 1) // 2) or b.shape == (H4 // 2, W4 // 2):
            up = ops.u2(b)
            if up.shape[0] < H4 or up.shape[1] < W4:
                up = torch.nn.functional.pad(up, (0, max(0, W4 - up.shape[1]), 0, max(0, H4 - up.shape[0])))
            return up[:H4, :W4]
        if strict:
            raise ValueError(f"Unexpected hook diagnostic mask shape {tuple(b.shape)} for target {(H4, W4)}")
        return None

    for hval in hook_diags.values():
        if isinstance(hval, dict):
            for k_u in ("unsure_mask4", "mark_opt6b", "mark_opt6_borrow"):
                m4 = _to_4k(hval.get(k_u), strict=True)
                if m4 is not None:
                    hook_unsure |= m4
            for k_o in ("undecided_order_mask4", "mark_opt6_fold"):
                m4 = _to_4k(hval.get(k_o), strict=True)
                if m4 is not None:
                    hook_order |= m4
        else:
            m4 = _to_4k(hval, strict=False)
            if m4 is not None:
                hook_unsure |= m4
    return hook_unsure, hook_order


def _compute_post_decision_unsure_mask(
    eff_source: Any,
    time_out: TimeOutput,
    motion_in: Optional[MotionInOutput],
    things_out: ThingsOrderOutput,
    thing_motion: ThingMotionOutput,
    bg_out: BackgroundOutput,
    draw_out: DrawingOutput,
    fr: torch.Tensor,
    idx: torch.Tensor,
    bar4_eff: torch.Tensor,
    grid: ops.Grid,
    device: torch.device,
) -> Tuple[torch.Tensor, float, Dict[str, float], Dict[str, torch.Tensor]]:
    """Compute honest post-decision unsure patch mask and active share (%) that WOULD need fallback.

    Strictly read-only (0.0 ULP effect on O, C, fr, idx). Uses ONE unified definition across ALL
    presets (`compute_unified_fallback_doubt`), unioning EVERY kind of doubt:
      1. Exposed unseen background holes (~bg_out.seen & ~pasted_fg4).
      2. Covered-everywhere unsure background (C.un) actually referenced in the drawn background.
      3. Foreground pixels with no finite match on either neighbour (C.unk & C.fg) actually pasted.
      4. Block matcher trust < 0.5 at the drawn source pixel `(fr, idx)` (from `FrameSource.matcher_trust`).
      5. Odd-frame disagreement votes (`bg_out.odd_frame_mask` from Station 5 `bg_frame_agreement`).
      6. Undecided front/behind order (`|P.q| < 0.3` / `|P.D| < 0.3` + Station 3/4 `6f` undecided marks).
      7. Repaired motion `"unknown"` marks (`rep.un_mark` / `rep.un_scene`) when `motion_source == "repaired"`.
      8. Option 4 unconfirmed foreground patches (`draw_out.opt4_unconf_mask4`).
      9. Station 3/4 hook unresolved piece marks (`6b`/`6n`).
     10. Option 3 water-replaced unsure pixels (`draw_out.water_unsure4`).
    Excludes black bars from both numerator and denominator.
    """
    H4, W4 = fr.shape[-2:]
    k = time_out.pair_k
    pasted_fg4 = (
        draw_out.pasted_fg4.to(device).bool()
        if draw_out.pasted_fg4 is not None
        else torch.zeros((H4, W4), dtype=torch.bool, device=device)
    )
    water_replaced4 = (
        draw_out.water_replaced4.to(device).bool()
        if draw_out.water_replaced4 is not None
        else torch.zeros((H4, W4), dtype=torch.bool, device=device)
    )
    water_unsure4 = (
        draw_out.water_unsure4.to(device).bool()
        if draw_out.water_unsure4 is not None
        else torch.zeros((H4, W4), dtype=torch.bool, device=device)
    )
    valid_idx4 = (idx >= 0) & (idx < H4 * W4)
    l12_owned4 = (~water_replaced4) & valid_idx4
    idx_flat = idx.clamp(0, H4 * W4 - 1).reshape(-1)

    bg_unseen = (~bg_out.seen.to(device).bool()) & (~pasted_fg4) & (~water_replaced4)

    bg_un_used = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    P_cut = things_out.cuts_final[k]
    Q_cut = things_out.cuts_final[k + 1]
    K_cut = things_out.cuts_round0.get(k - 1)
    N_cut = things_out.cuts_round0.get(k + 2)
    for n_src, cut_obj in ((0, P_cut), (1, Q_cut), (2, K_cut), (3, N_cut)):
        if cut_obj is not None and bool(cut_obj.un.any()):
            un4_flat = ops.u2(cut_obj.un.to(device).bool()).reshape(-1)
            bg_un_used |= l12_owned4 & (~pasted_fg4) & (fr == n_src) & un4_flat[idx_flat].reshape(H4, W4)

    fg_unk_used = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    for n_src, cut_obj in ((0, P_cut), (1, Q_cut)):
        unk_fg = cut_obj.unk.to(device).bool() & cut_obj.fg.to(device).bool()
        if bool(unk_fg.any()):
            unk4_flat = ops.u2(unk_fg).reshape(-1)
            fg_unk_used |= l12_owned4 & pasted_fg4 & (fr == n_src) & unk4_flat[idx_flat].reshape(H4, W4)

    # Matcher trust < 0.5 (skip hold_film-replaced pixels which do not use motion)
    trust_valid4 = valid_idx4 & (~(water_replaced4 & (things_out.water_mode == "hold_film")))
    trust_pairs = motion_in.trust_pairs if motion_in is not None else None
    matcher_trust_low = compute_matcher_trust_low_mask4(
        eff_source, k, trust_pairs, fr, idx, H4, W4, trust_valid4, device
    )

    # Odd-frame disagreement votes from Station 5 bg_frame_agreement
    if bg_out.odd_frame_mask is not None and bool(bg_out.odd_frame_mask.any()):
        odd_frame_disagree = ops.u2(bg_out.odd_frame_mask.to(device).bool()) & (~pasted_fg4) & (~water_replaced4)
    else:
        odd_frame_disagree = torch.zeros((H4, W4), dtype=torch.bool, device=device)

    # Undecided order (owner map |q|<0.3 / |D|<0.3 + Station 3/4 hook fold-order undecided marks)
    undecided_order = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    for n_src, cut_obj in ((0, P_cut), (1, Q_cut)):
        u_ord_h = compute_owner_undecided_order_half(cut_obj, grid, device)
        if bool(u_ord_h.any()):
            u_ord4_flat = ops.u2(u_ord_h).reshape(-1)
            undecided_order |= l12_owned4 & (fr == n_src) & u_ord4_flat[idx_flat].reshape(H4, W4)

    # Repaired motion "unknown" marks whenever motion_source == "repaired"
    repaired_unknown = torch.zeros((H4, W4), dtype=torch.bool, device=device)
    if (
        motion_in is not None
        and motion_in.motion_source == "repaired"
        and motion_in.repaired is not None
    ):
        for n_src, f_idx in ((0, k), (1, k + 1), (2, k - 1), (3, k + 2)):
            rep = motion_in.repaired.get(f_idx)
            if rep is None:
                continue
            un_m = rep.un_mark if rep.un_mark is not None else rep.un_scene
            if un_m is not None and bool(un_m.any()):
                un_r4_flat = ops.u2(un_m.to(device).bool()).reshape(-1)
                repaired_unknown |= l12_owned4 & (fr == n_src) & un_r4_flat[idx_flat].reshape(H4, W4)

    opt4_unconf = (
        draw_out.opt4_unconf_mask4.to(device).bool()
        if draw_out.opt4_unconf_mask4 is not None
        else torch.zeros((H4, W4), dtype=torch.bool, device=device)
    )

    h3_uns, h3_ord = _collect_hook_masks4(things_out.hook_diagnostics, H4, W4, device)
    h4_uns, h4_ord = _collect_hook_masks4(getattr(thing_motion, "hook_diagnostics", {}), H4, W4, device)
    hook_unsure = h3_uns | h4_uns
    for n_src, cut_obj in ((0, P_cut), (1, Q_cut)):
        hu = getattr(cut_obj, "hook_unsure", None)
        if torch.is_tensor(hu) and bool(hu.any()):
            hu_b = hu.to(device).bool()
            if hu_b.shape == (H4, W4):
                hook_unsure |= hu_b
            elif hu_b.shape == (H4 // 2, W4 // 2):
                hu4_flat = ops.u2(hu_b).reshape(-1)
                hook_unsure |= l12_owned4 & (fr == n_src) & hu4_flat[idx_flat].reshape(H4, W4)
    undecided_order |= h3_ord | h4_ord
    if draw_out.fold_undecided_order4 is not None and bool(draw_out.fold_undecided_order4.any()):
        undecided_order |= draw_out.fold_undecided_order4.to(device).bool()

    return compute_unified_fallback_doubt(
        H4=H4,
        W4=W4,
        bar4_eff=bar4_eff,
        device=device,
        unseen4=bg_unseen,
        bg_un4=bg_un_used,
        fg_unk4=fg_unk_used,
        matcher_trust_low4=matcher_trust_low,
        odd_frame_disagree4=odd_frame_disagree,
        undecided_order4=undecided_order,
        repaired_unknown4=repaired_unknown,
        opt4_unconf4=opt4_unconf,
        hook_unsure4=hook_unsure,
        water_unsure4=water_unsure4,
    )


def run_station7_limits_checks(
    eff_source: Any,
    time_out: TimeOutput,
    things_out: ThingsOrderOutput,
    thing_motion: ThingMotionOutput,
    bg_out: BackgroundOutput,
    draw_out: DrawingOutput,
    switches: Dict[str, Any],
    device: torch.device,
    motion_in: Optional[MotionInOutput] = None,
) -> FinalOutput:
    """Station 7: apply black-bar limits, compute post-decision unsure fallback share, and run opt1 marks."""
    if bool(switches.get("fallback", False)):
        raise NotImplementedError(
            "Switch 'fallback' is state='planned' (build after 6b and options 2..5) and cannot be enabled yet."
        )
    if str(switches.get("motion_source", "raw")) == "repaired" and (
        motion_in is None or motion_in.repaired is None
    ):
        raise ValueError(
            "Station 7 requires motion_in (with repaired fields) when motion_source=='repaired' "
            "so repaired unknown marks cannot be silently reported as 0.0%."
        )
    use_opt2 = bool(switches.get("opt2_black_bar", False))
    opt2_scale = float(switches.get("opt2_scale", 1.0))
    use_opt1 = bool(switches.get("opt1_check_marks", False))
    opt1_scale = float(switches.get("opt1_scale", 1.0))

    k = time_out.pair_k
    s = time_out.s_eff
    fr_ = lambda idx: tuple(t.to(device) for t in eff_source.frame(idx)) if eff_source.lo <= idx <= eff_source.hi else None
    A = fr_(k)
    B = fr_(k + 1)
    assert A is not None and B is not None
    F4 = [A, B, fr_(k - 1), fr_(k + 2)]

    H, W = A[2].shape[-2:]
    grid = ops.get_grid(H, W, device)

    P_cut = things_out.cuts_final[k]
    Q_cut = things_out.cuts_final[k + 1]
    P_tm = thing_motion.motions[k]
    Q_tm = thing_motion.motions[k + 1]

    O = draw_out.O
    C = draw_out.C
    fr = draw_out.fr
    idx = draw_out.idx

    bar_pct = P_cut.barp
    bar_box4: Optional[Tuple[int, int, int, int]] = None
    bar_h_eff = P_cut.bar
    bar4_eff = torch.zeros((2 * H, 2 * W), dtype=torch.bool, device=device)

    if use_opt2:
        import ext_modules

        opt2_mod = ext_modules.load_opt2()
        bar_h, bar4, bar_box4 = opt2_mod.detect_scene_bar(
            eff_source, (A[0], A[1]), {"opt2": 1, "opt2_scale": opt2_scale}
        )
        bar_pct = 100.0 * float(bar4.float().mean())
        bar_h_eff = bar_h
        bar4_eff = bar4

        if bool(bar4.any()):
            # Enforce "nothing taken from the bar": re-fetch any active pixel whose source index
            # touched bar4 (or chroma tap touching bar border) strictly clamped to bar_box4!
            x0, y0, x1, y1 = bar_box4
            W4, H4 = 2 * W, 2 * H
            valid_idx = (idx >= 0) & (idx < H4 * W4)
            idx_safe = idx.clamp(0, H4 * W4 - 1)
            ix_s = idx_safe % W4
            iy_s = torch.div(idx_safe, W4, rounding_mode="floor")
            from_bar4 = valid_idx & ((ix_s < x0) | (ix_s >= x1) | (iy_s < y0) | (iy_s >= y1))
            near_bar_edge = torch.zeros_like(bar4)
            if x0 > 0:
                near_bar_edge |= ix_s < x0 + 4
            if x1 < W4:
                near_bar_edge |= ix_s >= x1 - 4
            if y0 > 0:
                near_bar_edge |= iy_s < y0 + 4
            if y1 < H4:
                near_bar_edge |= iy_s >= y1 - 4
            near_border = valid_idx & near_bar_edge & (~bar4)
            if bool((from_bar4 & (~bar4)).any()) or bool(near_border.any()):
                O_cl, C_cl = opt2_mod.fetch_clamped(F4, fr, idx_safe, bar_box4, grid.X4, grid.Y4)
                fix_y = from_bar4 & (~bar4)
                O = torch.where(fix_y, O_cl, O)
                fix_c = (from_bar4 | near_border)[::2, ::2] & (~bar_h)
                C = torch.where(fix_c[None], C_cl, C)

            class _BarProxy:
                pass

            bp = _BarProxy()
            bp.bar = bar_h
            bp.bar4 = bar4
            bp.bar_box4 = bar_box4
            bp.barp = bar_pct
            O, C, fr = opt2_mod.lock_bar_output(A, bp, O, C, fr)
    elif P_cut.barp:
        # Exact frozen_L12 plain.py:195
        b4 = ops.u2(P_cut.bar)
        bar4_eff = b4
        O = torch.where(b4, A[0], O)
        C = torch.where(P_cut.bar[None], A[1], C)
        fr = torch.where(b4, 0, fr)

    unsure_mask4, would_need_fallback_pct, unsure_breakdown, unsure_parts4 = _compute_post_decision_unsure_mask(
        eff_source, time_out, motion_in, things_out, thing_motion, bg_out, draw_out, fr, idx, bar4_eff, grid, device
    )

    fg_a_h = P_cut.fg.to(device).bool()
    fg_b_h = Q_cut.fg.to(device).bool()
    motion_a_half = torch.where(fg_a_h[None], P_tm.ma.to(device), bg_out.ba_k.to(device))
    motion_b_half = torch.where(fg_b_h[None], Q_tm.mb.to(device), bg_out.bb_k1.to(device))

    checks_out: Dict[str, Any] = {}
    if use_opt1:
        import ext_modules

        opt1_mod = ext_modules.load_opt1()

        def _make_opt1_proxy(c_s: FrameCutState, tm_s: Optional[Any], fg4_s: torch.Tensor, ba_s: torch.Tensor, bb_s: torch.Tensor):
            class _C1:
                pass

            p1 = _C1()
            p1.I = eff_source.frame(c_s.frame_idx)[2].to(device)
            p1.Yf = (eff_source.frame(c_s.frame_idx)[0].to(device), eff_source.frame(c_s.frame_idx)[1].to(device))
            p1.nb = (
                eff_source.frame(c_s.frame_idx + 1)[2].to(device) if c_s.frame_idx + 1 <= eff_source.hi else None,
                eff_source.frame(c_s.frame_idx - 1)[2].to(device) if c_s.frame_idx - 1 >= eff_source.lo else None,
            )
            p1.fg = c_s.fg
            p1.fg4 = fg4_s
            p1.zone = c_s.zone
            p1.bar = bar_h_eff if c_s.frame_idx == k else c_s.bar
            p1.sc = c_s.sc
            p1.wa = c_s.wa
            p1.wb = c_s.wb
            p1.ba = ba_s
            p1.bb = bb_s
            p1.ma = tm_s.ma if tm_s is not None else c_s.mats[4]
            p1.mb = tm_s.mb if tm_s is not None else c_s.mats[5]
            p1.P = c_s.owner_map
            return p1

        P_p1 = _make_opt1_proxy(P_cut, P_tm, draw_out.fg4_P, bg_out.ba_k, bg_out.bb_k)
        Q_p1 = _make_opt1_proxy(Q_cut, Q_tm, draw_out.fg4_Q, bg_out.ba_k1, bg_out.bb_k1)

        def _cut_lookup(_v: Any, idx_f: int, _o: Any, _rnd: int = 0):
            c_r0 = things_out.cuts_round0.get(idx_f)
            if c_r0 is None:
                return None
            return _make_opt1_proxy(c_r0, None, c_r0.fg4_pre_pull, c_r0.wa, c_r0.wb)

        res1 = opt1_mod.run_opt1(
            eff_source,
            k,
            s,
            P_p1,
            Q_p1,
            O,
            C,
            fr,
            idx,
            {"opt1": 1, "opt1_scale": opt1_scale},
            _cut_lookup,
        )
        checks_out = {
            "opt1_stats": res1["opt1_stats"],
            "opt1_outlines_count": len(res1.get("opt1_outlines", [])),
            "mark_a": res1["mark_a"],
            "mark_b": res1["mark_b"],
            "mark_c": res1["mark_c"],
            "mark_d": res1["mark_d"],
            "mark_opt1": res1["mark_opt1"],
        }

    motion_source = motion_in.motion_source if motion_in is not None else str(switches.get("motion_source", "raw"))
    repaired_status = motion_in.repaired_status if motion_in is not None else "motion_in_unavailable"
    camera_status = dict(motion_in.camera_status) if motion_in is not None else {}

    return FinalOutput(
        O=O,
        C=C,
        fr=fr,
        idx=idx,
        passthrough=False,
        bar_pct=bar_pct,
        bar_box4=bar_box4,
        would_need_fallback_pct=would_need_fallback_pct,
        unsure_mask4=unsure_mask4,
        unsure_breakdown=unsure_breakdown,
        unsure_parts4=unsure_parts4,
        bar4_eff=bar4_eff,
        motion_a_half=motion_a_half,
        motion_b_half=motion_b_half,
        motion_direct_shown=False,
        mirrored=bool(time_out.mirrored),
        checks=checks_out,
        diagnostics={
            "bg_seen_pct": bg_out.diagnostics.get("bg_seen_pct", 0.0),
            "share_cam_pct": round(100.0 * float((~P_cut.fg).float().mean()), 3),
            "off_pct": round(P_cut.off_pct, 3),
            "on_pct": round(P_cut.on_pct, 3),
            "hung_pct": round(P_cut.hung_pct, 3),
            "unsure_pct": round(P_cut.unsure_pct, 3),
            "would_need_fallback_pct": would_need_fallback_pct,
            "unsure_breakdown": unsure_breakdown,
            "low": P_cut.low,
            "bar_pct": round(bar_pct, 3),
            "opt2_black_bar": use_opt2,
            "opt1_check_marks": use_opt1,
            "fallback": False,
            "motion_source": motion_source,
            "repaired_status": repaired_status,
            "camera_status": camera_status,
            "motion": {
                "motion_source": motion_source,
                "repaired_status": repaired_status,
                "camera_status": camera_status,
            },
            "draw": draw_out.diagnostics,
            "thing_motion": thing_motion.diagnostics,
            "bg": bg_out.diagnostics,
        },
    )
